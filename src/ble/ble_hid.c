/*
 * ble_hid 实现（HID over GATT）。
 *
 * 职责边界：
 *   - 只负责 BLE 传输：HIDS 报告、广播、连接、配对、LED/协议模式回传；
 *   - 按键状态与报告格式来自 keyboard_core / send_scheduler；
 *   - 通过 sink 注入，和 USB 完全对称，核心不感知传输层。
 *
 * 报告（与 USB 的映射完全一致）：
 *   Report ID 1  键盘输入 17 B（modifiers + 128 位 usage 位图）
 *   Report ID 2  Consumer 输入 2 B（小端 usage：音量 / 静音）
 *   Report ID 3  LED 输出 1 B
 *   Boot 协议    键盘 8 B（HIDS 的 Boot Keyboard 特征，无 Report ID）
 *
 * 低功耗：订阅 CAF 的 power_down_event / wake_up_event。挂起时停广播、已连接
 * 则把连接参数切到慢档；唤醒后恢复快参数并重开 30 s 广播窗口（见 BLE_HID.md §13）。
 *
 * 线程与缓冲：
 *   - bt_hids_inp_rep_send() 非线程安全，所有发送都在系统工作队列；
 *   - bt_gatt_notify_cb() 在通知真正发出前一直引用传入的缓冲区，
 *     所以每个报告各用一块常驻缓冲，且在途期间不重写（每类最多 1 帧在途）。
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/services/bas.h>
#include <zephyr/bluetooth/uuid.h>

#include <bluetooth/services/hids.h>

#include <app_event_manager.h>
#include <caf/events/power_event.h>

#define MODULE ble_hid
#include <caf/events/module_state_event.h>

#include "ble/ble_hid.h"
#include "battery/battery_event.h"
#include "core/hid_encode.h"
#include "core/send_scheduler.h"
#include "hid/hid_host_command_event.h"
#include "hid/hid_led_event.h"
#include "keymap/keyevent.h"
#include "keymap/knobevent.h"
#include "mode/mode.h"
#include "mode/mode_event.h"

LOG_MODULE_REGISTER(MODULE, LOG_LEVEL_INF);

/* Report ID 与 HIDS 索引 */
#define REPORT_ID_KB		1
#define REPORT_ID_CC		2
#define REPORT_ID_LED		3

#define INPUT_IDX_KB		0
#define INPUT_IDX_CC		1
#define OUTPUT_IDX_LED		0

#define KB_REPORT_LEN		HID_KEYBOARD_REPORT_SIZE
#define BOOT_REPORT_LEN		HID_KEYBOARD_BOOT_REPORT_SIZE
#define CC_REPORT_LEN		HID_CONSUMER_REPORT_SIZE
#define LED_REPORT_LEN		1

/* 快速广播持续时间；超时停播，按键/旋钮重新唤醒（D13，2026-10-26 改为 60 s） */
#define ADV_TIMEOUT_MS		60000

/* 离开 BLE 档时，发完空报告再断开的兜底时间 */
#define DISCONNECT_FALLBACK_MS	50

/* 快参数：15–30 ms，latency 0，supervision 4 s（见 BLE_HID.md D16） */
#define CONN_INTERVAL_MIN	12
#define CONN_INTERVAL_MAX	24
#define CONN_LATENCY		0
#define CONN_TIMEOUT		400

/*
 * 慢参数（CAF 挂起期间用）：30–50 ms，latency 4，supervision 5 s（D21）。
 *
 * 有报告待发时控制器不会跳过连接事件，所以按键延迟仍不超过一个连接间隔；
 * latency 4 只在完全空闲时减少唤醒次数。主机可以拒绝，失败只告警。
 */
#define CONN_LOW_INTERVAL_MIN	24
#define CONN_LOW_INTERVAL_MAX	40
#define CONN_LOW_LATENCY	4
#define CONN_LOW_TIMEOUT	500

/* 参数更新遇到 -EBUSY 时的一次重试间隔 */
#define PM_RETRY_MS		200

#define HID_BCD			0x0111

BT_HIDS_DEF(hids_obj, LED_REPORT_LEN, KB_REPORT_LEN, CC_REPORT_LEN);

enum ble_flag {
	BLE_FLAG_ACTIVE = 0,		/* 拨档在 BLE 档 */
	BLE_FLAG_READY,			/* 栈与 HIDS 初始化成功 */
	BLE_FLAG_SUSPENDED,		/* CAF 已挂起：停播 + 慢连接参数 */
	BLE_FLAG_KB_SUBSCRIBED,		/* Report 键盘 CCC */
	BLE_FLAG_BOOT_KB_SUBSCRIBED,	/* Boot 键盘 CCC */
	BLE_FLAG_CC_SUBSCRIBED,		/* Consumer CCC */
	BLE_FLAG_CC_HINT_LOGGED,	/* 本轮连接已提示过“未订阅音量” */
	BLE_FLAG_KB_INFLIGHT,
	BLE_FLAG_KB_DIRTY,
	BLE_FLAG_CC_INFLIGHT,
	BLE_FLAG_ADV_ACTIVE,
};

static ATOMIC_DEFINE(ble_flags, 1);

/* 连接与协议模式由 ble_lock 保护；缓存与在途缓冲只在为真时使用 */
static K_MUTEX_DEFINE(ble_lock);
static struct bt_conn *ble_conn;
static uint8_t ble_proto = BT_HIDS_PM_REPORT;

static struct hid_keyboard_state ble_kb_state;
static uint8_t ble_kb_buf[KB_REPORT_LEN];
static uint8_t ble_cc_buf[CC_REPORT_LEN];

/* 连接参数更新遇到 -EBUSY 时保留一次重试机会（0 = 已用完） */
static atomic_t pm_retry_budget;

/* LED 去重（只在 BT RX 线程访问） */
static uint8_t ble_led_last;
static bool ble_led_valid;

static uint8_t ble_battery_last = UINT8_MAX;

static void sync_work_handler(struct k_work *work);
static void adv_start_work_handler(struct k_work *work);
static void adv_stop_work_handler(struct k_work *work);
static void adv_timeout_work_handler(struct k_work *work);
static void disconnect_work_handler(struct k_work *work);
static void disconnect_timeout_work_handler(struct k_work *work);
static void pm_work_handler(struct k_work *work);

static K_WORK_DEFINE(sync_work, sync_work_handler);
static K_WORK_DEFINE(adv_start_work, adv_start_work_handler);
static K_WORK_DEFINE(adv_stop_work, adv_stop_work_handler);
static K_WORK_DELAYABLE_DEFINE(adv_timeout_work, adv_timeout_work_handler);
static K_WORK_DEFINE(disconnect_work, disconnect_work_handler);
static K_WORK_DELAYABLE_DEFINE(disconnect_timeout_work, disconnect_timeout_work_handler);
static K_WORK_DELAYABLE_DEFINE(pm_work, pm_work_handler);

/* ===== 报告描述符 ===== */

static const uint8_t report_map[] = {
	/* ---------- 键盘：输入 ID 1，LED 输出 ID 3 ---------- */
	0x05, 0x01,		/* Usage Page (Generic Desktop) */
	0x09, 0x06,		/* Usage (Keyboard) */
	0xA1, 0x01,		/* Collection (Application) */

	0x85, REPORT_ID_KB,	/*   Report ID (1) */
	0x05, 0x07,		/*   Usage Page (Keyboard/Keypad) */
	0x19, 0xE0,		/*   Usage Minimum (Left Control) */
	0x29, 0xE7,		/*   Usage Maximum (Right GUI) */
	0x15, 0x00,		/*   Logical Minimum (0) */
	0x25, 0x01,		/*   Logical Maximum (1) */
	0x75, 0x01,		/*   Report Size (1) */
	0x95, 0x08,		/*   Report Count (8) */
	0x81, 0x02,		/*   Input (Data,Var,Abs) -> 修饰键 */

	0x05, 0x07,		/*   Usage Page (Keyboard/Keypad) */
	0x19, 0x00,		/*   Usage Minimum (0) */
	0x29, 0x7F,		/*   Usage Maximum (127) */
	0x15, 0x00,		/*   Logical Minimum (0) */
	0x25, 0x01,		/*   Logical Maximum (1) */
	0x75, 0x01,		/*   Report Size (1) */
	0x95, 0x80,		/*   Report Count (128) */
	0x81, 0x02,		/*   Input (Data,Var,Abs) -> 128 位位图 */

	0x85, REPORT_ID_LED,	/*   Report ID (3) */
	0x05, 0x08,		/*   Usage Page (LEDs) */
	0x19, 0x01,		/*   Usage Minimum (Num Lock) */
	0x29, 0x05,		/*   Usage Maximum (Kana) */
	0x15, 0x00,		/*   Logical Minimum (0) */
	0x25, 0x01,		/*   Logical Maximum (1) */
	0x75, 0x01,		/*   Report Size (1) */
	0x95, 0x05,		/*   Report Count (5) */
	0x91, 0x02,		/*   Output (Data,Var,Abs) -> LED */
	0x75, 0x03,		/*   Report Size (3) */
	0x95, 0x01,		/*   Report Count (1) */
	0x91, 0x01,		/*   Output (Const) -> 填充 */
	0xC0,			/* End Collection */

	/* ---------- Consumer：输入 ID 2 ---------- */
	0x05, 0x0C,		/* Usage Page (Consumer) */
	0x09, 0x01,		/* Usage (Consumer Control) */
	0xA1, 0x01,		/* Collection (Application) */
	0x85, REPORT_ID_CC,	/*   Report ID (2) */
	0x15, 0x00,		/*   Logical Minimum (0) */
	0x26, 0xFF, 0x03,	/*   Logical Maximum (0x3FF) */
	0x19, 0x00,		/*   Usage Minimum (0) */
	0x2A, 0xFF, 0x03,	/*   Usage Maximum (0x3FF) */
	0x75, 0x10,		/*   Report Size (16) */
	0x95, 0x01,		/*   Report Count (1) */
	0x81, 0x00,		/*   Input (Data,Array,Abs) */
	0xC0,			/* End Collection */
};

/* ===== 广播数据 ===== */

/*
 * 广播包直接带设备名（不只是 Scan Response）：
 * 有的主机/扫描界面不做主动扫描，只放 Scan Response 里的名字会搜不到。
 *
 * 长度预算（legacy 广播上限 31 B）：
 *   Flags 3 + Appearance 4 + UUID16(HIDS) 4 + 名称 18（"fangzhi-keyboard" 16 B）= 29 B
 * BAS 的 UUID 不放广播包（连接后照样做服务发现），给名称和以后扩展留余量。
 */
static const struct bt_data adv_data[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_GAP_APPEARANCE,
		      (CONFIG_BT_DEVICE_APPEARANCE >> 0) & 0xFF,
		      (CONFIG_BT_DEVICE_APPEARANCE >> 8) & 0xFF),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL,
		      BT_UUID_16_ENCODE(BT_UUID_HIDS_VAL)),
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME,
		sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

/* legacy 广播包上限 31 B：Flags 3 + Appearance 4 + UUID16 4 + 名称 AD (1 + sizeof) */
BUILD_ASSERT(3 + 4 + 4 + 1 + sizeof(CONFIG_BT_DEVICE_NAME) <= 31,
	     "广播包超过 31 B：缩短设备名或减少 adv_data 条目");

static const struct bt_data scan_rsp_data[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME,
		sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

/* 正常（IDLE）参数：响应优先 */
static const struct bt_le_conn_param ble_fast_param =
	BT_LE_CONN_PARAM_INIT(CONN_INTERVAL_MIN, CONN_INTERVAL_MAX,
			      CONN_LATENCY, CONN_TIMEOUT);

/* CAF 挂起期间的省电参数：空闲时允许跳过连接事件 */
static const struct bt_le_conn_param ble_low_param =
	BT_LE_CONN_PARAM_INIT(CONN_LOW_INTERVAL_MIN, CONN_LOW_INTERVAL_MAX,
			      CONN_LOW_LATENCY, CONN_LOW_TIMEOUT);

/* ===== LED / 主机命令 ===== */

static void led_update(const uint8_t *data, uint8_t size)
{
	uint8_t leds;

	if (data == NULL || size < 1) {
		return;
	}

	leds = data[0];

	if (ble_led_valid && leds == ble_led_last) {
		return;
	}

	ble_led_last = leds;
	ble_led_valid = true;

	/*
	 * 与 USB 一致：一条给指示灯，一条给业务层。
	 * 只在值变化时发布，重复写不刷事件池。
	 */
	(void)hid_led_event_publish(leds);
	(void)hid_host_command_event_publish(HID_HOST_COMMAND_SET_LED, leds);
}

static void led_report_written(struct bt_hids_rep *rep, struct bt_conn *conn, bool write)
{
	ARG_UNUSED(conn);

	if (!write || rep == NULL) {
		return;
	}

	led_update(rep->data, rep->size);
}

static void boot_led_report_written(struct bt_hids_rep *rep, struct bt_conn *conn, bool write)
{
	ARG_UNUSED(conn);

	if (!write || rep == NULL) {
		return;
	}

	led_update(rep->data, rep->size);
}

static void protocol_mode_changed(enum bt_hids_pm_evt evt, struct bt_conn *conn)
{
	bool boot = (evt == BT_HIDS_PM_EVT_BOOT_MODE_ENTERED);

	ARG_UNUSED(conn);

	k_mutex_lock(&ble_lock, K_FOREVER);
	ble_proto = boot ? BT_HIDS_PM_BOOT : BT_HIDS_PM_REPORT;
	k_mutex_unlock(&ble_lock);

	/* 让下一次同步按新格式重发缓存状态 */
	atomic_set_bit(ble_flags, BLE_FLAG_KB_DIRTY);
	(void)k_work_submit(&sync_work);

	LOG_INF("[BLE] 主机协议 -> %s", boot ? "Boot(8B)" : "Report(17B)");

	(void)hid_host_command_event_publish(HID_HOST_COMMAND_SET_PROTOCOL,
					     (uint8_t)(boot ? 0 : 1));
}

/* ===== CCC 状态 ===== */

static void kb_notify_changed(uint8_t report_id, enum bt_hids_notify_evt evt)
{
	bool enabled;
	bool changed;

	if (report_id != REPORT_ID_KB) {
		return;
	}

	enabled = (evt == BT_HIDS_CCCD_EVT_NOTIFY_ENABLED);
	changed = (atomic_test_bit(ble_flags, BLE_FLAG_KB_SUBSCRIBED) != enabled);

	atomic_set_bit_to(ble_flags, BLE_FLAG_KB_SUBSCRIBED, enabled);

	if (changed) {
		LOG_INF("[BLE] 主机%s键盘报告订阅 (17 B)", enabled ? "开启" : "取消");
	}

	if (enabled) {
		(void)k_work_submit(&sync_work);
	}
}

static void boot_kb_notify_changed(enum bt_hids_notify_evt evt)
{
	bool enabled = (evt == BT_HIDS_CCCD_EVT_NOTIFY_ENABLED);
	bool changed =
		(atomic_test_bit(ble_flags, BLE_FLAG_BOOT_KB_SUBSCRIBED) != enabled);

	atomic_set_bit_to(ble_flags, BLE_FLAG_BOOT_KB_SUBSCRIBED, enabled);

	if (changed) {
		LOG_INF("[BLE] 主机%s Boot 键盘订阅 (8 B)", enabled ? "开启" : "取消");
	}

	if (enabled) {
		(void)k_work_submit(&sync_work);
	}
}

static void cc_notify_changed(uint8_t report_id, enum bt_hids_notify_evt evt)
{
	bool enabled;
	bool changed;

	if (report_id != REPORT_ID_CC) {
		return;
	}

	enabled = (evt == BT_HIDS_CCCD_EVT_NOTIFY_ENABLED);
	changed = (atomic_test_bit(ble_flags, BLE_FLAG_CC_SUBSCRIBED) != enabled);

	atomic_set_bit_to(ble_flags, BLE_FLAG_CC_SUBSCRIBED, enabled);

	if (changed) {
		LOG_INF("[BLE] 主机%s音量/静音报告订阅 (2 B)",
			enabled ? "开启" : "取消");
	}

	/* 本轮连接重新给一次“未订阅”提示的机会 */
	if (enabled) {
		atomic_clear_bit(ble_flags, BLE_FLAG_CC_HINT_LOGGED);
	}
}

/* ===== 发送 ===== */

/*
 * 调用者持有 ble_lock：链路层面能否收键盘报告。
 *
 * 与 ACTIVE 无关：离开 BLE 档时 ACTIVE 已经清零，但仍需要在断开前
 * 补发一帧全 0（见 disconnect_work_handler），所以单独拆出来。
 */
static bool kb_link_ready_locked(void)
{
	if (ble_conn == NULL) {
		return false;
	}

	if (ble_proto == BT_HIDS_PM_BOOT) {
		return atomic_test_bit(ble_flags, BLE_FLAG_BOOT_KB_SUBSCRIBED);
	}

	return atomic_test_bit(ble_flags, BLE_FLAG_KB_SUBSCRIBED);
}

/* 调用者持有 ble_lock：当前拨档在 BLE 且链路可发 */
static bool kb_can_send_locked(void)
{
	return atomic_test_bit(ble_flags, BLE_FLAG_ACTIVE) && kb_link_ready_locked();
}

static void kb_tx_done(struct bt_conn *conn, void *user_data)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(user_data);

	atomic_clear_bit(ble_flags, BLE_FLAG_KB_INFLIGHT);

	if (atomic_test_and_clear_bit(ble_flags, BLE_FLAG_KB_DIRTY)) {
		(void)k_work_submit(&sync_work);
	}
}

static void cc_tx_done(struct bt_conn *conn, void *user_data)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(user_data);

	atomic_clear_bit(ble_flags, BLE_FLAG_CC_INFLIGHT);
}

static int bt_err_to_sink(int err, const char *what)
{
	if (err == 0) {
		return 0;
	}

	if (err == -ENOMEM || err == -EAGAIN) {
		return -EAGAIN;
	}

	if (err == -EACCES || err == -ENOTCONN) {
		/* CCC 未开 / 连接已断：缓存会在订阅或重连后同步，无需重试 */
		return -ENODEV;
	}

	LOG_WRN("[BLE] %s 发送失败: %d", what, err);

	return err;
}

/* 调用者持有 ble_lock，且已确认可发送 */
static int kb_send_locked(void)
{
	int len;
	int err;

	/*
	 * 先占用在途标志再写缓冲：缓冲区在通知完成前一直被协议栈引用，
	 * 不能在途期间被下一帧覆盖。
	 */
	if (atomic_test_and_set_bit(ble_flags, BLE_FLAG_KB_INFLIGHT)) {
		atomic_set_bit(ble_flags, BLE_FLAG_KB_DIRTY);
		return 0;
	}

	if (ble_proto == BT_HIDS_PM_BOOT) {
		len = hid_encode_boot_report(&ble_kb_state, ble_kb_buf);
		err = bt_hids_boot_kb_inp_rep_send(&hids_obj, ble_conn,
						   ble_kb_buf, (uint16_t)len,
						   kb_tx_done);
	} else {
		len = hid_encode_report(&ble_kb_state, ble_kb_buf);
		err = bt_hids_inp_rep_send(&hids_obj, ble_conn, INPUT_IDX_KB,
					   ble_kb_buf, (uint8_t)len, kb_tx_done);
	}

	if (err != 0) {
		atomic_clear_bit(ble_flags, BLE_FLAG_KB_INFLIGHT);
	}

	return bt_err_to_sink(err, "键盘");
}

static int ble_sink_keyboard(const struct hid_keyboard_state *state)
{
	int err;

	if (state == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&ble_lock, K_FOREVER);

	/* 无论能否发出去，都缓存最新状态，供订阅/重连/切协议后同步 */
	ble_kb_state = *state;

	if (kb_can_send_locked()) {
		err = kb_send_locked();
	} else {
		err = -ENODEV;
	}

	k_mutex_unlock(&ble_lock);

	return err;
}

static int ble_sink_consumer(const uint8_t usage[HID_CONSUMER_REPORT_SIZE])
{
	int err;

	if (usage == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&ble_lock, K_FOREVER);

	if (!atomic_test_bit(ble_flags, BLE_FLAG_ACTIVE) ||
	    ble_conn == NULL ||
	    ble_proto != BT_HIDS_PM_REPORT) {
		err = -ENODEV;
		goto out;
	}

	if (!atomic_test_bit(ble_flags, BLE_FLAG_CC_SUBSCRIBED)) {
		/* 已连接但主机没开 CCC：音量/静音不会生效，每次连接提示一次 */
		if (!atomic_test_and_set_bit(ble_flags,
					     BLE_FLAG_CC_HINT_LOGGED)) {
			LOG_WRN("[BLE] 主机未订阅音量/静音报告，"
				"旋钮音量与静音不会生效");
		}

		err = -ENODEV;
		goto out;
	}

	/* Consumer 是边沿语义：在途时让调度层保留这一步，不能合并 */
	if (atomic_test_and_set_bit(ble_flags, BLE_FLAG_CC_INFLIGHT)) {
		err = -EAGAIN;
		goto out;
	}

	memcpy(ble_cc_buf, usage, sizeof(ble_cc_buf));

	err = bt_hids_inp_rep_send(&hids_obj, ble_conn, INPUT_IDX_CC,
				   ble_cc_buf, CC_REPORT_LEN, cc_tx_done);
	if (err != 0) {
		atomic_clear_bit(ble_flags, BLE_FLAG_CC_INFLIGHT);
	}

	err = bt_err_to_sink(err, "Consumer");

out:
	k_mutex_unlock(&ble_lock);

	return err;
}

static const struct hid_report_sink ble_sink = {
	.keyboard = ble_sink_keyboard,
	.consumer = ble_sink_consumer,
	/*
	 * BLE 报告集与 USB 一致：只有键盘 + Consumer（D20）。
	 * 2.4G 档仍走默认 RTT sink 的滚轮通道。
	 */
	.mouse = NULL,
};

const struct hid_report_sink *ble_hid_sink_get(void)
{
	return &ble_sink;
}

bool ble_hid_is_ready(void)
{
	return atomic_test_bit(ble_flags, BLE_FLAG_READY);
}

/* ===== 同步：把缓存状态按当前协议补发一帧 ===== */

static void sync_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&ble_lock, K_FOREVER);

	if (kb_can_send_locked()) {
		(void)kb_send_locked();
	}

	k_mutex_unlock(&ble_lock);
}

/* ===== 广播 ===== */

static bool is_connected(void)
{
	bool connected;

	k_mutex_lock(&ble_lock, K_FOREVER);
	connected = (ble_conn != NULL);
	k_mutex_unlock(&ble_lock);

	return connected;
}

bool ble_hid_is_connected(void)
{
	return is_connected();
}

static void adv_start_work_handler(struct k_work *work)
{
	int err;
	const struct bt_le_adv_param *param =
		BT_LE_ADV_PARAM(BT_LE_ADV_OPT_CONN,
				BT_GAP_ADV_FAST_INT_MIN_2,
				BT_GAP_ADV_FAST_INT_MAX_2,
				NULL);

	ARG_UNUSED(work);

	if (!ble_hid_is_ready() ||
	    !atomic_test_bit(ble_flags, BLE_FLAG_ACTIVE) ||
	    is_connected()) {
		return;
	}

	/* 已经在广播：只延长可发现时间 */
	if (atomic_test_bit(ble_flags, BLE_FLAG_ADV_ACTIVE)) {
		(void)k_work_reschedule(&adv_timeout_work, K_MSEC(ADV_TIMEOUT_MS));
		return;
	}

	atomic_set_bit(ble_flags, BLE_FLAG_ADV_ACTIVE);

	err = bt_le_adv_start(param, adv_data, ARRAY_SIZE(adv_data),
			      scan_rsp_data, ARRAY_SIZE(scan_rsp_data));
	if (err != 0 && err != -EALREADY) {
		atomic_clear_bit(ble_flags, BLE_FLAG_ADV_ACTIVE);
		LOG_WRN("[BLE] 广播启动失败: %d", err);
		return;
	}

	(void)k_work_reschedule(&adv_timeout_work, K_MSEC(ADV_TIMEOUT_MS));
	LOG_INF("[BLE] 广播中（%u s 无操作后停播，名称 \"%s\"）",
		ADV_TIMEOUT_MS / 1000, CONFIG_BT_DEVICE_NAME);
}

static void adv_stop_work_handler(struct k_work *work)
{
	int err;

	ARG_UNUSED(work);

	k_work_cancel_delayable(&adv_timeout_work);

	if (!atomic_test_and_clear_bit(ble_flags, BLE_FLAG_ADV_ACTIVE)) {
		return;
	}

	err = bt_le_adv_stop();
	if (err != 0 && err != -EALREADY) {
		LOG_WRN("[BLE] 广播停止失败: %d", err);
	}
}

static void adv_timeout_work_handler(struct k_work *work)
{
	int err;

	ARG_UNUSED(work);

	if (is_connected()) {
		return;
	}

	if (!atomic_test_and_clear_bit(ble_flags, BLE_FLAG_ADV_ACTIVE)) {
		return;
	}

	err = bt_le_adv_stop();
	if (err != 0 && err != -EALREADY) {
		LOG_WRN("[BLE] 广播停止失败: %d", err);
	}

	LOG_INF("[BLE] 广播超时停播，按键/旋钮唤醒");
}

static void adv_kick(void)
{
	/*
	 * 按键/旋钮本身就是用户活动：无论在 IDLE 还是 CAF 挂起，都重新开放
	 * 60 s 可发现窗口（挂起不再提前停播，见 handle_power_down_event）。
	 */
	if (!atomic_test_bit(ble_flags, BLE_FLAG_ACTIVE) || is_connected()) {
		return;
	}

	if (atomic_test_bit(ble_flags, BLE_FLAG_ADV_ACTIVE)) {
		(void)k_work_reschedule(&adv_timeout_work, K_MSEC(ADV_TIMEOUT_MS));
	} else {
		(void)k_work_submit(&adv_start_work);
	}
}

/* ===== 连接回调 ===== */

static void connected(struct bt_conn *conn, uint8_t err)
{
	int ret;

	if (err != 0) {
		LOG_WRN("[BLE] 连接失败: 0x%02x", err);
		return;
	}

	k_mutex_lock(&ble_lock, K_FOREVER);
	if (ble_conn != NULL) {
		bt_conn_unref(ble_conn);
	}
	ble_conn = bt_conn_ref(conn);
	ble_proto = BT_HIDS_PM_REPORT;
	k_mutex_unlock(&ble_lock);

	atomic_clear_bit(ble_flags, BLE_FLAG_KB_SUBSCRIBED);
	atomic_clear_bit(ble_flags, BLE_FLAG_BOOT_KB_SUBSCRIBED);
	atomic_clear_bit(ble_flags, BLE_FLAG_CC_SUBSCRIBED);
	atomic_clear_bit(ble_flags, BLE_FLAG_CC_HINT_LOGGED);
	atomic_clear_bit(ble_flags, BLE_FLAG_KB_INFLIGHT);
	atomic_clear_bit(ble_flags, BLE_FLAG_KB_DIRTY);
	atomic_clear_bit(ble_flags, BLE_FLAG_CC_INFLIGHT);

	ret = bt_hids_connected(&hids_obj, conn);
	if (ret != 0) {
		LOG_ERR("[BLE] bt_hids_connected 失败: %d", ret);
	}

	(void)k_work_submit(&adv_stop_work);

	/*
	 * 不在这里 power_manager_restrict(ALIVE)：那会中止 30 s 空闲倒计时，
	 * 连接期间永远不会进入低功耗（2026-10-26 实板问题）。CAF 的挂起是逻辑
	 * 状态，BLE 栈不受影响，HID 通知照发；按键/旋钮活动会提交 wake_up_event。
	 */

	/* Just Works：主动请求 L2，避免不同主机对 GATT 权限处理不一致 */
	ret = bt_conn_set_security(conn, BT_SECURITY_L2);
	if (ret != 0 && ret != -EALREADY && ret != -EBUSY) {
		LOG_WRN("[BLE] 请求安全失败: %d", ret);
	}

	/* 刚连上先用快参数，保证配对与首次同步的响应 */
	ret = bt_conn_le_param_update(conn, &ble_fast_param);
	if (ret != 0 && ret != -EALREADY && ret != -EBUSY) {
		LOG_DBG("[BLE] 连接参数请求失败: %d", ret);
	}

	LOG_INF("[BLE] 主机已连接");
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	int ret;

	ret = bt_hids_disconnected(&hids_obj, conn);
	if (ret != 0) {
		LOG_WRN("[BLE] bt_hids_disconnected 失败: %d", ret);
	}

	k_mutex_lock(&ble_lock, K_FOREVER);
	if (ble_conn != NULL) {
		bt_conn_unref(ble_conn);
		ble_conn = NULL;
	}
	ble_proto = BT_HIDS_PM_REPORT;
	k_mutex_unlock(&ble_lock);

	atomic_clear_bit(ble_flags, BLE_FLAG_KB_SUBSCRIBED);
	atomic_clear_bit(ble_flags, BLE_FLAG_BOOT_KB_SUBSCRIBED);
	atomic_clear_bit(ble_flags, BLE_FLAG_CC_SUBSCRIBED);
	atomic_clear_bit(ble_flags, BLE_FLAG_CC_HINT_LOGGED);
	atomic_clear_bit(ble_flags, BLE_FLAG_KB_INFLIGHT);
	atomic_clear_bit(ble_flags, BLE_FLAG_KB_DIRTY);
	atomic_clear_bit(ble_flags, BLE_FLAG_CC_INFLIGHT);

	/* 主机已经不在了，指示灯回到灭 */
	if (ble_led_valid && ble_led_last != 0) {
		ble_led_last = 0;
		(void)hid_led_event_publish(0);
	}
	ble_led_valid = false;

	/*
	 * 仍在 BLE 档且未挂起：重新开放 30 s 广播窗口。
	 * 挂起期间断开（例如主机休眠/走远）不重播，等按键/旋钮唤醒后再开。
	 */
	if (atomic_test_bit(ble_flags, BLE_FLAG_ACTIVE) &&
	    !atomic_test_bit(ble_flags, BLE_FLAG_SUSPENDED)) {
		(void)k_work_submit(&adv_start_work);
	}

	LOG_INF("[BLE] 主机断开 (0x%02x)", reason);
}

static void security_changed(struct bt_conn *conn, bt_security_t level,
			     enum bt_security_err err)
{
	if (err != 0) {
		LOG_WRN("[BLE] 安全建立失败: %d，断开并重新开放配对", err);

		/* 断开后由 disconnected() 按 ACTIVE/挂起状态决定是否重开广播 */
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
		return;
	}

	LOG_INF("[BLE] 配对完成，安全等级 L%u", (unsigned int)level);
}

/* 主机接受/调整后的实际参数：确认慢档是否真的生效 */
static void le_param_updated(struct bt_conn *conn, uint16_t interval,
			     uint16_t latency, uint16_t timeout)
{
	ARG_UNUSED(conn);

	LOG_INF("[BLE] 连接参数生效：interval=%u (%u ms), latency=%u, timeout=%u (10 ms)",
		interval, ((uint32_t)interval * 5U) / 4U, latency, timeout);
}

BT_CONN_CB_DEFINE(ble_conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.security_changed = security_changed,
	.le_param_updated = le_param_updated,
};

/* ===== 离开 BLE 档时断开连接 ===== */

static void disconnect_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&ble_lock, K_FOREVER);

	/*
	 * 先发一帧全 0，主机侧不会停在“按键按下”状态。
	 * 此时 ACTIVE 已清零，所以这里只检查链路，不看拨档。
	 */
	memset(&ble_kb_state, 0, sizeof(ble_kb_state));
	if (kb_link_ready_locked()) {
		(void)kb_send_locked();
	}

	k_mutex_unlock(&ble_lock);

	/* 通知是异步的，给它一点时间；到点无论是否完成都断开 */
	(void)k_work_reschedule(&disconnect_timeout_work, K_MSEC(DISCONNECT_FALLBACK_MS));
}

static void disconnect_timeout_work_handler(struct k_work *work)
{
	struct bt_conn *conn = NULL;
	int err;

	ARG_UNUSED(work);

	/* 50 ms 内又拨回 BLE 档：不要误断刚恢复的链路 */
	if (atomic_test_bit(ble_flags, BLE_FLAG_ACTIVE)) {
		return;
	}

	k_mutex_lock(&ble_lock, K_FOREVER);
	if (ble_conn != NULL) {
		conn = bt_conn_ref(ble_conn);
	}
	k_mutex_unlock(&ble_lock);

	if (conn == NULL) {
		return;
	}

	err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	if (err != 0 && err != -ENOTCONN && err != -EALREADY) {
		LOG_WRN("[BLE] 断开失败: %d", err);
	}

	bt_conn_unref(conn);
}

/* ===== 低功耗：CAF 挂起 ↔ BLE 省电（D21） ===== */

static void pm_work_handler(struct k_work *work)
{
	const struct bt_le_conn_param *param;
	struct bt_conn *conn = NULL;
	bool suspended;
	int err;

	ARG_UNUSED(work);

	suspended = atomic_test_bit(ble_flags, BLE_FLAG_SUSPENDED);
	param = suspended ? &ble_low_param : &ble_fast_param;

	k_mutex_lock(&ble_lock, K_FOREVER);
	if (ble_conn != NULL) {
		conn = bt_conn_ref(ble_conn);
	}
	k_mutex_unlock(&ble_lock);

	if (conn == NULL) {
		return;
	}

	err = bt_conn_le_param_update(conn, param);

	if (err == -EBUSY || err == -EAGAIN) {
		/* 上一次参数协商还没结束：留一次重试机会 */
		if (atomic_cas(&pm_retry_budget, 1, 0)) {
			(void)k_work_reschedule(&pm_work, K_MSEC(PM_RETRY_MS));
			bt_conn_unref(conn);
			return;
		}

		LOG_WRN("[BLE] 连接参数更新忙，交由主机后续协商: %d", err);
	} else if (err != 0 && err != -EALREADY) {
		/* 主机可以拒绝慢参数：只告警，键盘与连接不受影响 */
		LOG_WRN("[BLE] 连接参数更新失败: %d（保持当前参数）", err);
	} else {
		LOG_INF("[BLE] 请求%s连接参数 (interval %u-%u, latency %u)",
			suspended ? "慢档" : "快档",
			param->interval_min, param->interval_max,
			param->latency);
	}

	bt_conn_unref(conn);
}

static void handle_power_down_event(const struct power_down_event *event)
{
	/* error = true 表示本次挂起失败，系统仍在运行 → 按“唤醒”处理 */
	bool suspend = !event->error;
	bool was = atomic_test_bit(ble_flags, BLE_FLAG_SUSPENDED);

	if (was == suspend) {
		return;
	}

	atomic_set_bit_to(ble_flags, BLE_FLAG_SUSPENDED, suspend);

	/* 非 BLE 档：只记状态，不做广播/参数动作（广播本来就没开） */
	if (!atomic_test_bit(ble_flags, BLE_FLAG_ACTIVE)) {
		return;
	}

	if (suspend) {
		/*
		 * 未连接：**不提前停播**，让 60 s 可发现窗口自然走完，
		 * 否则挂起（30 s）会把广播掐掉，主机永远搜不到。
		 * 已连接：切慢参数，链路不断。
		 */
		LOG_INF("[BLE] CAF 挂起：%s",
			is_connected() ? "已连接，连接参数切慢档"
				       : "继续广播到可发现窗口结束");
	} else {
		LOG_INF("[BLE] 挂起失败，连接参数恢复快档");
	}

	if (is_connected()) {
		atomic_set(&pm_retry_budget, 1);
		(void)k_work_reschedule(&pm_work, K_NO_WAIT);
	}
}

static void handle_wake_up_event(void)
{
	bool was = atomic_test_and_clear_bit(ble_flags, BLE_FLAG_SUSPENDED);

	if (!atomic_test_bit(ble_flags, BLE_FLAG_ACTIVE)) {
		return;
	}

	LOG_INF("[BLE] CAF 唤醒：%s", was ? "恢复快参数" : "当前未挂起");

	if (is_connected()) {
		/* 已连接：恢复低延迟，保证按键立刻可见 */
		atomic_set(&pm_retry_budget, 1);
		(void)k_work_reschedule(&pm_work, K_NO_WAIT);
	} else {
		/* 未连接：用户活动重开 30 s 可发现窗口 */
		(void)k_work_submit(&adv_start_work);
	}
}

/* ===== 事件 ===== */

static void handle_mode_event(const struct mode_event *event)
{
	bool want = (event->mode == SYSTEM_MODE_BLE);
	bool was = atomic_test_bit(ble_flags, BLE_FLAG_ACTIVE);

	if (want == was) {
		return;
	}

	if (!ble_hid_is_ready()) {
		/* 栈不可用：不认领 BLE 档，按键继续走默认 RTT sink */
		atomic_clear_bit(ble_flags, BLE_FLAG_ACTIVE);
		LOG_WRN("[BLE] 栈不可用，%s", want ? "BLE 档退回 RTT" : "退出 BLE 档");
		return;
	}

	atomic_set_bit_to(ble_flags, BLE_FLAG_ACTIVE, want);

	if (want) {
		send_scheduler_set_sink(ble_hid_sink_get());
		(void)k_work_submit(&adv_start_work);
		LOG_INF("[BLE] 模式 -> BLE，等待主机连接");
	} else {
		/*
		 * 先释放 sink，后续按键不再进入 BLE；
		 * 再断开连接（发空报告后关闭链路）。
		 */
		send_scheduler_release_sink(ble_hid_sink_get());
		(void)k_work_submit(&adv_stop_work);
		(void)k_work_submit(&disconnect_work);
		LOG_INF("[BLE] 模式 -> %s，关闭 BLE", mode_str(event->mode));
	}
}

static void handle_battery_event(const struct battery_level_event *event)
{
	if (event->percent == ble_battery_last) {
		return;
	}

	ble_battery_last = event->percent;

	int err = bt_bas_set_battery_level(event->percent);
	if (err != 0) {
		LOG_DBG("[BLE] 电量更新失败: %d", err);
	}
}

static bool app_event_handler(const struct app_event_header *aeh)
{
	if (!ble_hid_is_ready() && !is_mode_event(aeh)) {
		return false;
	}

	if (is_mode_event(aeh)) {
		handle_mode_event(cast_mode_event(aeh));
		return false;
	}

	if (is_key_event(aeh) || is_knob_event(aeh)) {
		/* 停播后用户一操作就重新开放 30 s 广播窗口 */
		adv_kick();
		return false;
	}

	if (is_battery_level_event(aeh)) {
		handle_battery_event(cast_battery_level_event(aeh));
		return false;
	}

	if (is_power_down_event(aeh)) {
		handle_power_down_event(cast_power_down_event(aeh));
		return false;
	}

	if (is_wake_up_event(aeh)) {
		handle_wake_up_event();
		return false;
	}

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, mode_event);
APP_EVENT_SUBSCRIBE(MODULE, key_event);
APP_EVENT_SUBSCRIBE(MODULE, knob_event);
APP_EVENT_SUBSCRIBE(MODULE, battery_level_event);
APP_EVENT_SUBSCRIBE(MODULE, power_down_event);
APP_EVENT_SUBSCRIBE(MODULE, wake_up_event);

/* ===== 初始化 ===== */

static int hids_init(void)
{
	struct bt_hids_init_param param = {0};
	struct bt_hids_inp_rep *inp;
	struct bt_hids_outp_feat_rep *outp;

	param.rep_map.data = report_map;
	param.rep_map.size = sizeof(report_map);
	param.info.bcd_hid = HID_BCD;
	param.info.b_country_code = 0x00;
	param.info.flags = (BT_HIDS_REMOTE_WAKE | BT_HIDS_NORMALLY_CONNECTABLE);

	inp = &param.inp_rep_group_init.reports[INPUT_IDX_KB];
	inp->size = KB_REPORT_LEN;
	inp->id = REPORT_ID_KB;
	inp->handler_ext = kb_notify_changed;

	inp = &param.inp_rep_group_init.reports[INPUT_IDX_CC];
	inp->size = CC_REPORT_LEN;
	inp->id = REPORT_ID_CC;
	inp->handler_ext = cc_notify_changed;

	/* 只有键盘 + Consumer：与 USB 报告集一致（D20） */
	param.inp_rep_group_init.cnt = 2;

	outp = &param.outp_rep_group_init.reports[OUTPUT_IDX_LED];
	outp->size = LED_REPORT_LEN;
	outp->id = REPORT_ID_LED;
	outp->handler = led_report_written;

	param.outp_rep_group_init.cnt = 1;

	param.is_kb = true;	/* 注册 Boot 键盘输入/输出特征 */
	param.is_mouse = false;	/* 不需要 Boot 鼠标 */
	param.pm_evt_handler = protocol_mode_changed;
	param.boot_kb_notif_handler = boot_kb_notify_changed;
	param.boot_kb_outp_rep_handler = boot_led_report_written;

	return bt_hids_init(&hids_obj, &param);
}

/* 打印主机将要看到的名称与地址，便于上板确认广播身份 */
static void log_identity(void)
{
	bt_addr_le_t addrs[CONFIG_BT_ID_MAX];
	size_t count = ARRAY_SIZE(addrs);
	char addr[BT_ADDR_LE_STR_LEN];

	bt_id_get(addrs, &count);
	if (count == 0) {
		return;
	}

	bt_addr_le_to_str(&addrs[0], addr, sizeof(addr));
	LOG_INF("[BLE] 蓝牙名 \"%s\"，地址 %s（主机蓝牙列表中按此名称搜索）",
		CONFIG_BT_DEVICE_NAME, addr);
}

int ble_hid_init(void)
{
	int err;

	if (ble_hid_is_ready()) {
		return 0;
	}

	err = hids_init();
	if (err != 0) {
		LOG_ERR("[BLE] HIDS 初始化失败: %d", err);
		return err;
	}

	err = bt_enable(NULL);
	if (err != 0) {
		LOG_ERR("[BLE] bt_enable 失败: %d", err);
		return err;
	}

	err = settings_load();
	if (err != 0) {
		/* 绑定不落盘，但键盘仍可使用 */
		LOG_WRN("[BLE] settings_load 失败: %d，绑定不会持久化", err);
	}

	log_identity();

	atomic_set_bit(ble_flags, BLE_FLAG_READY);

	/* 上电时 mode_get() 通常还是默认 USB；第一条 mode_event 会再确认 */
	if (mode_get() == SYSTEM_MODE_BLE) {
		atomic_set_bit(ble_flags, BLE_FLAG_ACTIVE);
		send_scheduler_set_sink(ble_hid_sink_get());
		(void)k_work_submit(&adv_start_work);
	}

	LOG_INF("[BLE] 初始化完成（HIDS 17B NKRO + Consumer 音量/静音，绑定存 NVS）");

	return 0;
}
