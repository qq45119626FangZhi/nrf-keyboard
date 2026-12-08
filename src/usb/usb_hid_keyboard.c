/*
 * 键盘 HID 实例。
 *
 * 同一个接口提供两种输入报告（协议由主机 SET_PROTOCOL 决定）：
 *   Boot Protocol   8 B：modifiers, reserved, usage[6]（按 usage 升序取前 6 个）
 *   Report Protocol 17 B：modifiers, 128 位 usage 位图
 * 输出报告（LED）只有 1 B，走控制管道（DT 未声明 out-report-size），
 * 因此不额外占用中断 OUT 端点。
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/usb/udc_buf.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/class/usbd_hid.h>

#include "usb/usb_device.h"
#include "usb/usb_hid.h"
#include "core/hid_encode.h"
#include "hid/hid_led_event.h"
#include "hid/hid_host_command_event.h"

LOG_MODULE_REGISTER(usb_hid_keyboard, LOG_LEVEL_INF);

#define KB_NODE	DT_NODELABEL(hid_kbd)

/* Report Protocol 与 Boot Protocol 共用的发送缓冲（UDC 要求对齐、传输期间不可改写） */
UDC_STATIC_BUF_DEFINE(kb_report_buf, DT_PROP(KB_NODE, in_report_size));

static const struct device *const kb_dev = DEVICE_DT_GET(KB_NODE);

/*
 * 键盘报告描述符：NKRO 位图 + 5 个 LED。
 * 不使用 Report ID：本接口只有一个输入报告和一个输出报告。
 */
static const uint8_t kb_report_desc[] = {
	0x05, 0x01,        /* Usage Page (Generic Desktop) */
	0x09, 0x06,        /* Usage (Keyboard) */
	0xA1, 0x01,        /* Collection (Application) */
	0x05, 0x07,        /*   Usage Page (Keyboard/Keypad) */
	0x19, 0xE0,        /*   Usage Minimum (Left Control) */
	0x29, 0xE7,        /*   Usage Maximum (Right GUI) */
	0x15, 0x00,        /*   Logical Minimum (0) */
	0x25, 0x01,        /*   Logical Maximum (1) */
	0x75, 0x01,        /*   Report Size (1) */
	0x95, 0x08,        /*   Report Count (8) */
	0x81, 0x02,        /*   Input (Data,Var,Abs)  -> 修饰键 1 B */
	0x05, 0x08,        /*   Usage Page (LEDs) */
	0x19, 0x01,        /*   Usage Minimum (Num Lock) */
	0x29, 0x05,        /*   Usage Maximum (Kana) */
	0x95, 0x05,        /*   Report Count (5) */
	0x91, 0x02,        /*   Output (Data,Var,Abs) -> LED 5 bit */
	0x95, 0x01,        /*   Report Count (1) */
	0x75, 0x03,        /*   Report Size (3) */
	0x91, 0x01,        /*   Output (Const)        -> 填充 3 bit */
	0x05, 0x07,        /*   Usage Page (Keyboard/Keypad) */
	0x19, 0x00,        /*   Usage Minimum (0) */
	0x29, 0x7F,        /*   Usage Maximum (127) */
	0x15, 0x00,        /*   Logical Minimum (0) */
	0x25, 0x01,        /*   Logical Maximum (1) */
	0x75, 0x01,        /*   Report Size (1) */
	0x95, 0x80,        /*   Report Count (128) */
	0x81, 0x02,        /*   Input (Data,Var,Abs) -> NKRO 位图 16 B */
	0xC0,              /* End Collection */
};

/* 最后一次已知的键盘状态：重新枚举 / 切协议后按新格式补发 */
static struct hid_keyboard_state kb_cache;

/* 1 = 有一帧已提交、还没收到 input_report_done */
static atomic_t kb_inflight;
/* 1 = 在途期间协议变了，等发完再补发 */
static atomic_t kb_resend;
/* 1 = 当前是 Boot Protocol */
static atomic_t kb_boot_mode;
/* 1 = 接口已就绪（主机完成 SET_CONFIGURATION） */
static atomic_t kb_ready;

/* 首帧诊断：只打印一次，用来区分“没发出去”和“发出去但主机没响应” */
static atomic_t kb_first_report;
static atomic_t kb_first_done;

/* 最近一次主机下发的 LED 字节 */
static uint8_t kb_last_leds;
static bool kb_led_valid;
/* NumLock 关闭提示只打印一次，避免主机反复 SET_REPORT 时刷屏 */
static bool kb_numlock_hint_done;

static void kb_sync_work_handler(struct k_work *work);
static K_WORK_DEFINE(kb_sync_work, kb_sync_work_handler);

int usb_hid_keyboard_send(const struct hid_keyboard_state *state)
{
	int len;
	int err;

	/*
	 * 无论这次能不能发出去，都记住最新状态：
	 * 重新枚举或切换协议时用它补发，避免主机停在旧状态上。
	 */
	kb_cache = *state;

	if (!usb_device_is_active()) {
		return -ENODEV;
	}

	if (!atomic_get(&kb_ready)) {
		/*
		 * 主机还没完成 SET_CONFIGURATION（或总线已复位）。
		 *
		 * 这里必须丢帧而不是 -EAGAIN：只插充电器时 VBUS 一直存在，
		 * 永远不会有 iface_ready(true)，用 -EAGAIN 会让调度层以 1 ms
		 * 周期永远重试。丢掉是安全的——真正需要的是“最新状态”，
		 * 接口就绪时 kb_sync_work 会用 kb_cache 补发一帧。
		 */
		return -ENODEV;
	}

	if (atomic_test_and_set_bit(&kb_inflight, 0)) {
		return -EAGAIN;		/* 上一帧还没发完 */
	}

	if (atomic_test_bit(&kb_boot_mode, 0)) {
		len = hid_encode_boot_report(state, kb_report_buf);
	} else {
		len = hid_encode_report(state, kb_report_buf);
	}

	err = hid_device_submit_report(kb_dev, (uint16_t)len, kb_report_buf);
	if (err != 0) {
		atomic_clear_bit(&kb_inflight, 0);

		/* 接口未使能 / IN 缓冲池耗尽：都当作“暂时不可用”，交给调度层重试 */
		if (err == -EACCES || err == -ENOMEM) {
			return -EAGAIN;
		}

		LOG_WRN("hid_device_submit_report failed: %d", err);

		return err;
	}

	if (!atomic_test_and_set_bit(&kb_first_report, 0)) {
		LOG_INF("[USB] 键盘首帧已上报 (%d B %s)", len,
			atomic_test_bit(&kb_boot_mode, 0) ? "Boot" : "Report");
	}

	return 0;
}

static void kb_sync_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)usb_hid_keyboard_send(&kb_cache);
}

static void kb_iface_ready(const struct device *dev, const bool ready)
{
	ARG_UNUSED(dev);

	/* 接口级日志与“枚举成功”汇总由 usb_device 统一打印 */
	if (ready) {
		atomic_clear_bit(&kb_inflight, 0);
		atomic_clear_bit(&kb_resend, 0);
		atomic_set(&kb_ready, 1);

		/*
		 * usbd_hid_enable() 每次都会把协议复位成 Report，
		 * 这里必须同步，否则重新枚举后可能仍按 Boot 8 B 上报。
		 */
		atomic_clear_bit(&kb_boot_mode, 0);

		/*
		 * 补发一帧当前状态：主机侧从“未知”变成“明确”。
		 * 放到工作队列执行，避免在 USB 栈线程里重入端点操作。
		 */
		k_work_submit(&kb_sync_work);
	} else {
		atomic_set(&kb_ready, 0);
		atomic_clear_bit(&kb_inflight, 0);
		atomic_clear_bit(&kb_resend, 0);
	}

	usb_device_note_iface_ready(USB_HID_IFACE_KEYBOARD, ready);
}

static int kb_get_report(const struct device *dev, const uint8_t type,
			 const uint8_t id, const uint16_t len, uint8_t *const buf)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(id);

	/* 只有 LED 输出报告可读；其余类型不支持（A1 要求必须实现该回调） */
	if (type != HID_REPORT_TYPE_OUTPUT || len < 1) {
		return -ENOTSUP;
	}

	buf[0] = kb_last_leds;

	return 1;
}

static int kb_set_report(const struct device *dev, const uint8_t type,
			 const uint8_t id, const uint16_t len,
			 const uint8_t *const buf)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(id);

	if (type != HID_REPORT_TYPE_OUTPUT || len == 0) {
		return -ENOTSUP;
	}

	/* 没有 report ID 时就是 buf[0]；写 len-1 兼容将来加 ID 的情况 */
	uint8_t leds = buf[len - 1];

	if (!kb_led_valid || leds != kb_last_leds) {
		kb_last_leds = leds;
		kb_led_valid = true;

		/*
		 * NumLock 关闭时，小键盘发的是 KP_1..KP_0，
		 * 主机把它们当方向/编辑键处理，记事本里就打不出字符。
		 * 这是“按键没反应”最常见的假故障，首次遇到时明确提示。
		 */
		if (!kb_numlock_hint_done && !(leds & HID_LED_NUM_LOCK)) {
			kb_numlock_hint_done = true;
			LOG_WRN("[USB] 主机 NumLock 关闭：小键盘数字键将作为方向/编辑键，"
				"请按 NUMCLOCK 键开启");
		}

		/* 真正的状态日志由 src/hid/hid_led.c 打印，这里只留调试信息 */
		LOG_DBG("[USB] LED 0x%02x", leds);

		/*
		 * 两条事件各司其职：
		 *   hid_led_event         —— 给灯效/指示灯（本期 LED2）；
		 *   hid_host_command_event —— 给键盘核心等业务层，语义是“主机命令”。
		 * 只在值变化时发布，重复的 SET_REPORT 不刷事件池。
		 */
		(void)hid_led_event_publish(leds);
		(void)hid_host_command_event_publish(HID_HOST_COMMAND_SET_LED, leds);
	}

	return 0;
}

static void kb_set_idle(const struct device *dev, const uint8_t id,
			const uint32_t duration)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(id);

	/* 记录但不按 idle 周期重发：键盘只在状态变化时上报 */
	LOG_DBG("[USB] SET_IDLE %u ms", duration);
}

static uint32_t kb_get_idle(const struct device *dev, const uint8_t id)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(id);

	return 0;
}

static void kb_set_protocol(const struct device *dev, const uint8_t proto)
{
	ARG_UNUSED(dev);

	bool boot = (proto == HID_PROTOCOL_BOOT);

	atomic_set_bit_to(&kb_boot_mode, 0, boot);

	LOG_INF("[USB] 协议 -> %s", boot ? "Boot(8B)" : "Report(17B)");

	/* 广播给业务层：核心只关心“主机要求 Boot 还是 Report”，格式仍由本层处理 */
	(void)hid_host_command_event_publish(HID_HOST_COMMAND_SET_PROTOCOL,
					     (uint8_t)(boot ? 0 : 1));

	/* 用缓存的状态按新格式补发；正在发送则等 input_report_done */
	if (atomic_test_bit(&kb_inflight, 0)) {
		atomic_set_bit(&kb_resend, 0);
	} else {
		k_work_submit(&kb_sync_work);
	}
}

static void kb_input_report_done(const struct device *dev, const uint8_t *const report)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(report);

	atomic_clear_bit(&kb_inflight, 0);

	if (!atomic_test_and_set_bit(&kb_first_done, 0)) {
		LOG_INF("[USB] 主机已接收键盘报告");
	}

	if (atomic_test_and_clear_bit(&kb_resend, 0)) {
		k_work_submit(&kb_sync_work);
	}
}

static const struct hid_device_ops kb_ops = {
	.iface_ready = kb_iface_ready,
	.get_report = kb_get_report,
	.set_report = kb_set_report,
	.set_idle = kb_set_idle,
	.get_idle = kb_get_idle,
	.set_protocol = kb_set_protocol,
	.input_report_done = kb_input_report_done,
};

int usb_hid_keyboard_register(void)
{
	int err;

	if (!device_is_ready(kb_dev)) {
		LOG_ERR("%s not ready", kb_dev->name);
		return -ENODEV;
	}

	err = hid_device_register(kb_dev, kb_report_desc, sizeof(kb_report_desc), &kb_ops);
	if (err != 0) {
		LOG_ERR("hid_device_register failed: %d", err);
		return err;
	}

	LOG_INF("[USB] 键盘 HID 已注册 (Report 17B / Boot 8B / LED 1B, MPS %d)",
		DT_PROP(KB_NODE, in_report_size));

	return 0;
}

void usb_hid_keyboard_reset(void)
{
	atomic_set(&kb_ready, 0);
	atomic_clear_bit(&kb_inflight, 0);
	atomic_clear_bit(&kb_resend, 0);

	/* 主机已经不在了，LED 状态随之作废 */
	if (kb_led_valid && kb_last_leds != 0) {
		kb_last_leds = 0;
		(void)hid_led_event_publish(0);
	}

	kb_led_valid = false;
}
