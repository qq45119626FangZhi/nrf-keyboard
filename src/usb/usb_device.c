/*
 * usb_device：USB 复合设备（键盘 HID + Consumer HID + CDC ACM 占位）。
 *
 * 使能策略：
 *
 *   want_usb（拨档 == USB） && VBUSDETECT（插了线）
 *       -> usbd_enable()，主机完成配置后 HID 接口就绪、可以上报
 *   其余情况
 *       -> usbd_disable()，HID sink 返回 -ENODEV，调度层丢弃待发数据
 *
 * ⚠️ 使能前只能看 VBUSDETECT，**不能**等 USBREGSTATUS.OUTPUTRDY：
 *    OUTPUTRDY 表示 USB 3.3 V LDO 输出就绪，而 LDO 正是 usbd_enable() →
 *    nrf_usbd_common_enable() 打开的；使能前它恒为 0。以它为条件会让
 *    usbd_enable() 永远得不到调用（v1.1 实板问题）。
 *
 * 为什么不能无条件 usbd_enable()：nRF 的 udc_enable 会在 nrf_usbd_peripheral_enable()
 * 里忙等 EVENTCAUSE.READY，而该事件需要 VBUS 供电才会产生。没有插线时调用会
 * 在关中断的状态下永久卡死（用户从 BLE 档拨到 USB 档但没插线就是这种场景）。
 *
 * 所有 usbd_enable/disable 都在 usb_ctrl_work（系统工作队列）里串行执行，
 * CAF 事件线程和 USB 栈线程只改标志位。未使能期间每 1 s 复查一次 VBUS，
 * 覆盖“设备失能后才插线、且 DETECTED 事件未送达”的情况。
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbd_msg.h>

#include <hal/nrf_power.h>

#include <app_event_manager.h>

#define MODULE usb_device
#include <caf/events/module_state_event.h>

#include "core/send_scheduler.h"
#include "hid/hid_led.h"
#include "mode/mode.h"
#include "mode/mode_event.h"
#include "usb/usb_device.h"
#include "usb/usb_hid.h"

LOG_MODULE_REGISTER(MODULE, LOG_LEVEL_INF);

/*
 * VID/PID
 *
 * 0x2FE3 属于 Zephyr Project（"不得用于厂商自己的产品"），0x0001 也已被
 * cdc-acm 示例占用。开发/自用阶段可以直接使用；对外销售前必须换成自有
 * （或已获授权）的 VID/PID，否则会有驱动识别与合规风险。
 */
#define USB_DEV_VID	0x2FE3
#define USB_DEV_PID	0x0001

/*
 * 未使能时的 VBUS 复查间隔。
 *
 * nRF 在 peripheral 重新使能时不会重发 USBDETECTED 事件，插线事件可能丢失；
 * 用低频轮询兜底（只花一个 work 唤醒，不进低功耗处理路径）。
 */
#define USB_VBUS_RETRY_MS	1000

/* bMaxPower 单位 2 mA：50 = 100 mA。设备由电池供电，属于 self-powered */
#define USB_CONFIG_MAX_POWER	50

/* 使能后多久仍未就绪就告警（主机正常 1 s 内完成枚举） */
#define USB_READY_TIMEOUT_S	5

USBD_DEVICE_DEFINE(keyboard_usbd,
		   DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
		   USB_DEV_VID, USB_DEV_PID);

USBD_DESC_LANG_DEFINE(usb_lang);
USBD_DESC_MANUFACTURER_DEFINE(usb_mfr, "Fangzhi");
USBD_DESC_PRODUCT_DEFINE(usb_product, "Numpad Keyboard");
IF_ENABLED(CONFIG_HWINFO, (USBD_DESC_SERIAL_NUMBER_DEFINE(usb_sn)));

USBD_DESC_CONFIG_DEFINE(fs_cfg_desc, "FS Configuration");

USBD_CONFIGURATION_DEFINE(fs_config, USB_SCD_SELF_POWERED,
			  USB_CONFIG_MAX_POWER, &fs_cfg_desc);

static struct usbd_context *const usbd_ctx = &keyboard_usbd;

enum usb_flag {
	USB_FLAG_WANT_USB = 0,	/* 拨档在 USB 档 */
	USB_FLAG_KB_READY,	/* 键盘 HID 接口已就绪 */
	USB_FLAG_CS_READY,	/* Consumer HID 接口已就绪 */
	USB_FLAG_READY,		/* 派生：两个接口都就绪 = 枚举成功 */
};

static ATOMIC_DEFINE(usb_flags, 1);

/* usbd_init() 成功；失败后整个模块只保持“不可用”状态 */
static bool usb_ready;
/* 我们这一层记录的栈使能状态，避免重复调用 usbd_enable/disable */
static bool usb_enabled;

static K_MUTEX_DEFINE(usb_lock);

static void usb_ctrl_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(usb_ctrl_work, usb_ctrl_work_handler);

static void usb_ready_watch_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(usb_ready_watch_work, usb_ready_watch_handler);

/* ===== VBUS 状态 ===== */

/*
 * 检测到 VBUS：插了线，可以安全调用 usbd_enable()。
 *
 * 注意：这里只判断 VBUSDETECT。OUTPUTRDY 是 enable 之后才置位的，
 * 不能作为使能前提（见文件头注释）。
 */
static bool usb_vbus_detected(void)
{
	return nrf_power_usbregstatus_vbusdet_get(NRF_POWER);
}

/*
 * ===== 低功耗：不限制 CAF 空闲挂起 =====
 *
 * 不能用 power_manager_restrict(..., POWER_MANAGER_LEVEL_ALIVE) 阻止挂起：
 * 一旦调用，power manager 会直接中止 30 s 倒计时（power_down_counter_abort），
 * 只要 USB 已枚举 / BLE 已连接，“进入低功耗”就永远不会发生，
 * 按键也就没有“退出低功耗”可走（2026-10-26 实板问题）。
 *
 * 本工程 CONFIG_CAF_POWER_MANAGER_STAY_ON=y，挂起只是逻辑状态 + 各模块停掉
 * 自己的周期性工作（电池采样、拨档采样），USB 栈本身不受影响、枚举不会掉；
 * 按键/旋钮活动会提交 wake_up_event 回到 IDLE。因此这里无需限制。
 */

/* 两个 HID 接口是否都已就绪（不看拨档，由 usb_ready_update 综合） */
static bool usb_ifaces_ready(void)
{
	return atomic_test_bit(usb_flags, USB_FLAG_KB_READY) &&
	       atomic_test_bit(usb_flags, USB_FLAG_CS_READY);
}

/*
 * “枚举成功就绪”状态翻转时统一处理：电源限制、日志、LED 提示、看门狗。
 *
 * 只在翻转时动作，因此重复的 iface_ready(true) 不会重复提示。
 */
static void usb_ready_update(void)
{
	bool ready = usb_ifaces_ready() &&
		     atomic_test_bit(usb_flags, USB_FLAG_WANT_USB);

	if (ready == atomic_test_bit(usb_flags, USB_FLAG_READY)) {
		return;
	}

	atomic_set_bit_to(usb_flags, USB_FLAG_READY, ready);

	if (ready) {
		(void)k_work_cancel_delayable(&usb_ready_watch_work);

		LOG_INF("[USB] 枚举成功，键盘+音量通道就绪 "
			"(Report 17B / Consumer 2B, VID 0x%04X PID 0x%04X)",
			USB_DEV_VID, USB_DEV_PID);

		/* LED2 闪 2 次：不接 RTT 也能确认“枚举成功” */
		hid_led_signal_ready();
	} else {
		LOG_INF("[USB] 就绪解除，等待重新枚举");
	}
}

/* 选择 USB 档 5 s 后仍未就绪：区分“没插线”和“插了但主机没配置” */
static void usb_ready_watch_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!atomic_test_bit(usb_flags, USB_FLAG_WANT_USB) ||
	    usb_device_is_ready()) {
		return;
	}

	if (!usb_enabled) {
		LOG_WRN("[USB] 已选择 USB 档 %d s 仍未检测到 VBUS："
			"请检查数据线（需支持数据）与主机端口",
			USB_READY_TIMEOUT_S);
		return;
	}

	LOG_WRN("[USB] 已使能 %d s 仍未就绪：VBUS=%d OUTPUTRDY=%d，"
		"请检查线材、主机端口与拨档",
		USB_READY_TIMEOUT_S, usb_vbus_detected(),
		nrf_power_usbregstatus_outrdy_get(NRF_POWER));
}

void usb_device_note_iface_ready(enum usb_hid_iface iface, bool ready)
{
	bool kb = (iface == USB_HID_IFACE_KEYBOARD);

	atomic_set_bit_to(usb_flags,
			  kb ? USB_FLAG_KB_READY : USB_FLAG_CS_READY, ready);

	LOG_INF("[USB] %s接口%s", kb ? "键盘" : "Consumer", ready ? "就绪" : "关闭");

	usb_ready_update();
}

/* ===== 对外状态查询 ===== */

bool usb_device_is_active(void)
{
	return usb_ready &&
	       atomic_test_bit(usb_flags, USB_FLAG_WANT_USB) &&
	       usb_enabled &&
	       usb_vbus_detected();
}

bool usb_device_is_ready(void)
{
	return atomic_test_bit(usb_flags, USB_FLAG_READY);
}

/* ===== 使能 / 失能 ===== */

static void usb_ctrl_work_handler(struct k_work *work)
{
	bool want;
	bool active;
	int err;

	ARG_UNUSED(work);

	if (!usb_ready) {
		return;
	}

	want = atomic_test_bit(usb_flags, USB_FLAG_WANT_USB);
	active = want && usb_vbus_detected();

	k_mutex_lock(&usb_lock, K_FOREVER);

	if (active && !usb_enabled) {
		err = usbd_enable(usbd_ctx);
		if (err == 0 || err == -EALREADY) {
			usb_enabled = true;
			LOG_INF("[USB] 已使能，等待主机枚举");

			/* 主机 5 s 内没完成配置就告警，避免静默失败 */
			(void)k_work_reschedule(&usb_ready_watch_work,
						K_SECONDS(USB_READY_TIMEOUT_S));
		} else {
			LOG_ERR("[USB] usbd_enable 失败: %d", err);
		}
	} else if (!active && usb_enabled) {
		err = usbd_disable(usbd_ctx);
		if (err == 0 || err == -EALREADY) {
			usb_enabled = false;
			LOG_INF("[USB] 已失能（%s）", want ? "VBUS 不存在" : "非 USB 档");
		} else {
			LOG_ERR("[USB] usbd_disable 失败: %d", err);
		}

		(void)k_work_cancel_delayable(&usb_ready_watch_work);

		/* 主机已经不在了：清在途标志、熄灭 NumLock 指示 */
		usb_hid_reset();
		atomic_clear_bit(usb_flags, USB_FLAG_KB_READY);
		atomic_clear_bit(usb_flags, USB_FLAG_CS_READY);
		usb_ready_update();
	}

	k_mutex_unlock(&usb_lock);

	/*
	 * 未使能时每 1 s 复查一次 VBUS。
	 * nRF 在 peripheral 重新使能时不会重发 USBDETECTED 事件，若插线发生在
	 * 设备失能之后且事件丢失，没有这个轮询就永远不会使能。
	 */
	if (want && !usb_enabled) {
		(void)k_work_reschedule(&usb_ctrl_work, K_MSEC(USB_VBUS_RETRY_MS));
	}
}

/* ===== USB 栈消息（在 USB 栈线程里回调，不能阻塞） ===== */

static void usb_msg_cb(struct usbd_context *const ctx, const struct usbd_msg *const msg)
{
	ARG_UNUSED(ctx);

	switch (msg->type) {
	case USBD_MSG_VBUS_READY:
		LOG_INF("[USB] 检测到 VBUS");
		(void)k_work_reschedule(&usb_ctrl_work, K_NO_WAIT);
		break;

	case USBD_MSG_VBUS_REMOVED:
		LOG_INF("[USB] VBUS 移除");
		(void)k_work_reschedule(&usb_ctrl_work, K_NO_WAIT);
		break;

	case USBD_MSG_RESET:
		/* 总线复位：HID 层会收到 iface_ready(false)，这里只记一笔 */
		LOG_DBG("[USB] 总线复位");
		break;

	case USBD_MSG_CONFIGURATION:
		LOG_INF("[USB] 主机完成配置 (bConfigurationValue=%d)", msg->status);
		break;

	case USBD_MSG_SUSPEND:
		LOG_INF("[USB] 主机挂起总线");
		break;

	case USBD_MSG_RESUME:
		LOG_INF("[USB] 主机恢复总线");
		break;

	default:
		LOG_DBG("[USB] %s", usbd_msg_type_string(msg->type));
		break;
	}
}

/* ===== 模式事件 ===== */

/*
 * USB 档接自己的 sink，其余档恢复默认 RTT sink：
 * BLE/2.4G 的 HID 通道尚未实现，保持原有“按键打印到 RTT”的调试行为，
 * 也避免非 USB 档每按一个键就产生一条发送失败告警。
 */
static void usb_sink_attach(bool enabled)
{
	if (enabled) {
		send_scheduler_set_sink(usb_hid_sink_get());
	} else {
		/* 只释放自己持有的 sink，避免把刚接入的 BLE sink 清掉 */
		send_scheduler_release_sink(usb_hid_sink_get());
	}
}

static bool app_event_handler(const struct app_event_header *aeh)
{
	if (!is_mode_event(aeh)) {
		return false;
	}

	const struct mode_event *event = cast_mode_event(aeh);
	bool want = (event->mode == SYSTEM_MODE_USB);

	atomic_set_bit_to(usb_flags, USB_FLAG_WANT_USB, want);

	/* 离开 USB 档时立即撤销“就绪”，不等 usbd_disable 真正执行 */
	usb_ready_update();

	usb_sink_attach(want);

	if (want) {
		/* 5 s 后仍未使能/未就绪时给出针对性提示 */
		(void)k_work_reschedule(&usb_ready_watch_work,
					K_SECONDS(USB_READY_TIMEOUT_S));
	} else {
		(void)k_work_cancel_delayable(&usb_ready_watch_work);
	}

	(void)k_work_reschedule(&usb_ctrl_work, K_NO_WAIT);

	LOG_INF("[USB] 模式 -> %s，USB %s（VBUS=%d）", mode_str(event->mode),
		want ? "启用" : "关闭", usb_vbus_detected());

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, mode_event);

/* ===== 初始化 ===== */

int usb_device_init(void)
{
	int err;

	/* 1. HID 实例：必须早于 usbd_init() */
	err = usb_hid_register_all();
	if (err != 0) {
		LOG_ERR("[USB] HID 注册失败: %d", err);
		return err;
	}

	/* 2. 字符串 / 配置描述符 */
	err = usbd_add_descriptor(usbd_ctx, &usb_lang);
	if (err != 0) {
		LOG_ERR("[USB] 语言描述符失败: %d", err);
		return err;
	}

	err = usbd_add_descriptor(usbd_ctx, &usb_mfr);
	if (err != 0) {
		LOG_ERR("[USB] 厂商描述符失败: %d", err);
		return err;
	}

	err = usbd_add_descriptor(usbd_ctx, &usb_product);
	if (err != 0) {
		LOG_ERR("[USB] 产品描述符失败: %d", err);
		return err;
	}

	IF_ENABLED(CONFIG_HWINFO, (
		err = usbd_add_descriptor(usbd_ctx, &usb_sn);
	))
	if (err != 0) {
		LOG_ERR("[USB] 序列号描述符失败: %d", err);
		return err;
	}

	/* 3. 配置与类实例（两个 HID + CDC ACM） */
	err = usbd_add_configuration(usbd_ctx, USBD_SPEED_FS, &fs_config);
	if (err != 0) {
		LOG_ERR("[USB] 添加配置失败: %d", err);
		return err;
	}

	err = usbd_register_all_classes(usbd_ctx, USBD_SPEED_FS, 1, NULL);
	if (err != 0) {
		LOG_ERR("[USB] 注册类失败: %d", err);
		return err;
	}

	/*
	 * 有 CDC 这种多接口类时必须声明 IAD 三元组，
	 * 否则 Windows 不会把 CDC 的两个接口当一个功能。
	 */
	err = usbd_device_set_code_triple(usbd_ctx, USBD_SPEED_FS,
					  USB_BCC_MISCELLANEOUS, 0x02, 0x01);
	if (err != 0) {
		LOG_ERR("[USB] 设置设备类三元组失败: %d", err);
		return err;
	}

	/* 4. 消息回调：VBUS 拔插、配置、挂起/恢复 */
	err = usbd_msg_register_cb(usbd_ctx, usb_msg_cb);
	if (err != 0) {
		LOG_ERR("[USB] 注册消息回调失败: %d", err);
		return err;
	}

	/* 5. 初始化（不使能；使能统一由 usb_ctrl_work 决定） */
	err = usbd_init(usbd_ctx);
	if (err != 0) {
		LOG_ERR("[USB] usbd_init 失败: %d", err);
		return err;
	}

	usb_ready = true;

	/* 6. 整体成功后才按拨档接管调度层的 sink；失败时全程保留默认 RTT sink */
	bool want_now = (mode_get() == SYSTEM_MODE_USB);

	usb_sink_attach(want_now);

	/* 7. 按当前拨档决定是否使能（上电第一条 mode_event 稍后会再确认一次） */
	atomic_set_bit_to(usb_flags, USB_FLAG_WANT_USB, want_now);
	(void)k_work_reschedule(&usb_ctrl_work, K_NO_WAIT);

	if (want_now) {
		(void)k_work_reschedule(&usb_ready_watch_work,
					K_SECONDS(USB_READY_TIMEOUT_S));
	}

	LOG_INF("[USB] 初始化完成 (VID 0x%04X PID 0x%04X, VBUS=%d)",
		USB_DEV_VID, USB_DEV_PID, usb_vbus_detected());

	return 0;
}
