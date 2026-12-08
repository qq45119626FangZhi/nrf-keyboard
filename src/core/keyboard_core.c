/*
 * keyboard_core 实现。
 *
 * 数据流：
 *   key_event  -> 128 位 usage 位图（完整按下集合）-> send_scheduler
 *   knob_event -> USB / BLE 档：Consumer 音量；2.4G 档：滚轮增量 -> send_scheduler
 *   mode_event -> 释放全部按键、丢弃切换瞬间的按键、清空待发数据
 *   hid_host_command_event -> 主机命令（SET_PROTOCOL / SET_LED），只记录
 *
 * 本模块不关心当前是 USB / 2.4G / BLE：传输层由 send_scheduler 的 sink
 * 决定，接入时只需注册 sink，这里的状态处理不用改。主机命令由传输层
 * 应答（报告格式、LED 寄存器），核心通过 hid_host_command_event 获知。
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>

#include <app_event_manager.h>

#define MODULE keyboard_core
#include <caf/events/module_state_event.h>
#include <caf/events/power_event.h>

#include "core/keyboard_core.h"
#include "core/hid_keymap.h"
#include "core/send_scheduler.h"
#include "keymap/keyevent.h"
#include "keymap/knobevent.h"
#include "leds/led_toggle_event.h"
#include "mode/mode.h"
#include "mode/mode_event.h"
#include "hid/hid_host_command_event.h"

LOG_MODULE_REGISTER(MODULE, LOG_LEVEL_INF);

/*
 * 模式切换后丢弃按键的窗口。
 *
 * 切换瞬间矩阵驱动队列里可能还有旧模式产生的按键事件（已确认策略：丢弃）。
 * 当前没有真正的传输层切换，100 ms 足够覆盖；将来接入传输层后应改为
 * “等新通道就绪”再放行。
 */
#define KEY_BLOCK_MS 100

/* 完整的按下集合（修饰键 + 128 位 usage 位图） */
static struct hid_keyboard_state state;
static int64_t block_until_ms;
static bool ready;

/* 当前档位：USB / BLE 档旋钮走 Consumer 音量，2.4G 档保留滚轮通道 */
static enum system_mode active_mode = SYSTEM_MODE_USB;

/* 输入通路首帧诊断：确认旋钮事件真的到了核心 */
static bool knob_first_logged;

/*
 * “-”、“*”、“/” 采用“抬起时补发点击 + 长按调灯”的语义：
 *   - 按下不上报，启动长按判定；
 *   - 长按期间主机收不到字符；
 *   - 短按在抬起时补发一次点击（按下 + 抬起两帧）。
 *
 * 长按动作：
 *   “-” → 整条暖白开关；
 *   “*” → 逐排配色（白/红/蓝/绿/紫）开关；
 *   “/” → 跑马灯开关（1→17→1 往返）。
 *
 * 注意：这三个键的短按字符在**抬起时**才发出（长按判定需要），
 * 这是 2026-10-27 起就有的既有语义，“/” 沿用同一套。
 */
#define DEFERRED_LONG_PRESS_MS 800

enum deferred_key_idx {
	DEFERRED_KEY_MINUS = 0,
	DEFERRED_KEY_STAR,
	DEFERRED_KEY_SLASH,
	DEFERRED_KEY_COUNT,
};

static struct k_work_delayable deferred_work[DEFERRED_KEY_COUNT];
static bool deferred_down[DEFERRED_KEY_COUNT];
static bool deferred_long[DEFERRED_KEY_COUNT];

/*
 * 长按判定期间是否处于低功耗。
 *
 * 低功耗下按键本身会先把系统唤醒，但“这次按键”的长按不允许点亮 RGB：
 * 在按下瞬间记下挂起状态，长按到点时据此决定是否发布灯效事件。
 * 唤醒后的下一次长按照常生效。
 */
static bool deferred_started_suspended[DEFERRED_KEY_COUNT];
static bool suspended;

static const uint16_t deferred_keycode[DEFERRED_KEY_COUNT] = {
	INPUT_KEY_KPMINUS,
	INPUT_KEY_KPASTERISK,
	INPUT_KEY_KPSLASH,
};

static const enum led_toggle_kind deferred_led_kind[DEFERRED_KEY_COUNT] = {
	LED_TOGGLE_WHITE,
	LED_TOGGLE_ROW_COLORS,
	LED_TOGGLE_MARQUEE,
};

static void send_report(void)
{
	(void)send_scheduler_send_keyboard(&state);
}

/*
 * 旋钮按压 = 静音切换。
 *
 * 主机（Windows / macOS）每收到一次 Consumer Mute（0x00E2）就在
 * “静音”和“上一次音量”之间切换，所以固件不需要记住音量：
 * 第一次按下静音，再按一次由主机自动恢复到静音前的音量。
 * 只响应按下沿，抬起不重复触发。
 */
static void handle_knob_press(bool pressed)
{
	if (!pressed) {
		return;
	}

	LOG_INF("[核心] 旋钮按下 -> 静音切换");

	(void)send_scheduler_consumer_pulse(HID_CONSUMER_USAGE_MUTE, 1);
}

/* 长按到时：切换灯效，并标记本次按键不向主机发字符 */
static void deferred_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	size_t idx = (size_t)(dwork - deferred_work);

	if (idx >= DEFERRED_KEY_COUNT || !deferred_down[idx]) {
		return;
	}

	deferred_long[idx] = true;

	if (deferred_started_suspended[idx]) {
		/* 这次按键的按下沿发生在低功耗：只唤醒，不点灯、不发字符 */
		LOG_INF("[核心] keycode=0x%04x 长按起于低功耗：只唤醒，不切换灯效",
			deferred_keycode[idx]);
		return;
	}

	LOG_INF("[核心] keycode=0x%04x 长按 >= %d ms：切换灯效，本次不发送字符",
		deferred_keycode[idx], DEFERRED_LONG_PRESS_MS);

	(void)led_toggle_event_publish(deferred_led_kind[idx]);
}

/* 返回按键在延迟表里的下标；不是 “-”/“*” 时返回 -1 */
static int deferred_key_index(uint16_t keycode)
{
	for (size_t i = 0; i < DEFERRED_KEY_COUNT; i++) {
		if (deferred_keycode[i] == keycode) {
			return (int)i;
		}
	}

	return -1;
}

/*
 * “-” / “*” / “/” 的延迟按键处理。
 *
 *   按下：不立即上报，启动 800 ms 长按判定；
 *   长按：发布灯效事件，抬起时不发字符（主机完全看不到这次按键）；
 *   短按：抬起时补发一次点击（按下 + 抬起两帧），主机只收到一个字符。
 *
 * 这样长按调灯不会在 Excel/计算器里留下减号/乘号，也不会触发系统按键重复。
 * 其他按键仍保持标准 HID 语义（按下即上报），不受影响。
 */
static void handle_deferred_key(size_t idx, bool pressed)
{
	uint8_t usage;

	if (pressed) {
		/* 矩阵已消抖，这里只是防御重复按下 */
		if (deferred_down[idx]) {
			return;
		}

		deferred_down[idx] = true;
		deferred_long[idx] = false;
		deferred_started_suspended[idx] = suspended;
		(void)k_work_reschedule(&deferred_work[idx],
					K_MSEC(DEFERRED_LONG_PRESS_MS));

		LOG_DBG("[核心] keycode=0x%04x 按下，%d ms 后判长按",
			deferred_keycode[idx], DEFERRED_LONG_PRESS_MS);
		return;
	}

	if (!deferred_down[idx]) {
		/* 例如按下落在切档窗口内被丢弃：抬起也不再补发 */
		LOG_DBG("[核心] keycode=0x%04x 抬起（无对应按下），忽略",
			deferred_keycode[idx]);
		return;
	}

	deferred_down[idx] = false;
	(void)k_work_cancel_delayable(&deferred_work[idx]);

	if (deferred_long[idx]) {
		deferred_long[idx] = false;
		LOG_INF("[核心] keycode=0x%04x 长按结束：不发送字符",
			deferred_keycode[idx]);
		return;
	}

	/* 短按：抬起时补发一次点击 */
	usage = hid_keymap_usage(deferred_keycode[idx]);
	if (usage == 0 || usage > HID_KEYBOARD_USAGE_MAX) {
		LOG_WRN("[核心] keycode=0x%04x 映射异常（usage=0x%02x），无法补发点击",
			deferred_keycode[idx], usage);
		return;
	}

	hid_keyboard_state_usage_set(&state, usage, true);
	send_report();
	hid_keyboard_state_usage_set(&state, usage, false);
	send_report();

	LOG_INF("[核心] keycode=0x%04x 短按：抬起补发一次点击（usage=0x%02x）",
		deferred_keycode[idx], usage);
}

static void handle_mode_event(const struct mode_event *event)
{
	/* 切档时取消 “-”/“*” 的未完成判定，避免抬起时误补发点击 */
	for (size_t i = 0; i < DEFERRED_KEY_COUNT; i++) {
		deferred_down[i] = false;
		deferred_long[i] = false;
		deferred_started_suspended[i] = false;
		(void)k_work_cancel_delayable(&deferred_work[i]);
	}

	/*
	 * 旧通道的按键状态、滚轮增量都不能带到新通道：
	 * 先清状态，再发一条全键释放的空报告。
	 */
	memset(&state, 0, sizeof(state));
	send_scheduler_reset();
	send_report();

	active_mode = event->mode;
	block_until_ms = k_uptime_get() + KEY_BLOCK_MS;

	LOG_INF("[核心] 模式 -> %s，释放全部按键，%d ms 内丢弃按键事件",
		mode_str(event->mode), KEY_BLOCK_MS);
}

static void handle_key_event(const struct key_event *event)
{
	uint8_t mask;
	uint8_t usage;
	bool pressed;
	bool changed;

	if (k_uptime_get() < block_until_ms) {
		/* 切档瞬间的按键属于旧通道：明确打出来，避免“按了没反应” */
		LOG_INF("[核心] 切档窗口内丢弃 keycode=0x%04x %s",
			event->keycode, event->pressed ? "按下" : "抬起");
		return;
	}

	/*
	 * 旋钮按压（R0C3）不是键盘键：走 Consumer 静音，
	 * 不进入 usage 位图，也不会向主机发 ESC。
	 */
	if (event->source == KEY_EVENT_SOURCE_KNOB) {
		handle_knob_press(event->pressed);
		return;
	}

	/*
	 * “-”/“*”/“/”：长按切换灯效且不发字符，短按抬起时补发一次点击。
	 * 必须在这里拦截，不能进入下面的常规 usage 位图路径。
	 */
	int deferred = deferred_key_index(event->keycode);

	if (deferred >= 0) {
		handle_deferred_key((size_t)deferred, event->pressed);
		return;
	}

	mask = hid_keymap_modifier(event->keycode);
	if (mask != 0) {
		uint8_t next = event->pressed ? (state.modifiers | mask)
					      : (state.modifiers & (uint8_t)~mask);

		changed = (next != state.modifiers);
		state.modifiers = next;

		if (changed) {
			LOG_INF("[核心] %s keycode=0x%04x -> 修饰键 mask=0x%02x，mod=0x%02x",
				event->pressed ? "按下" : "抬起",
				event->keycode, mask, state.modifiers);
		}
	} else {
		usage = hid_keymap_usage(event->keycode);
		if (usage == 0) {
			LOG_WRN("[核心] 未映射的键码 keycode=0x%04x",
				event->keycode);
			return;
		}

		if (usage > HID_KEYBOARD_USAGE_MAX) {
			LOG_WRN("usage 0x%02x 超出 NKRO 位图范围", usage);
			return;
		}

		pressed = hid_keyboard_state_usage_get(&state, usage);
		changed = (pressed != event->pressed);

		hid_keyboard_state_usage_set(&state, usage, event->pressed);

		if (changed) {
			LOG_INF("[核心] %s keycode=0x%04x -> usage=0x%02x",
				event->pressed ? "按下" : "抬起",
				event->keycode, usage);
		} else {
			/* 常见于抬起事件来得比按下早（按下被切档窗口丢掉） */
			LOG_DBG("[核心] keycode=0x%04x %s，状态未变化（usage=0x%02x）",
				event->keycode,
				event->pressed ? "按下" : "抬起", usage);
		}
	}

	/* 状态真的变了才发报告，重复按下/重复释放不刷传输层 */
	if (changed) {
		send_report();
	}
}

static void handle_knob_event(const struct knob_event *event)
{
	/* USB 与 BLE 档都走 Consumer 音量；2.4G 档保留滚轮通道（D15/D19） */
	bool volume = (active_mode == SYSTEM_MODE_USB ||
		       active_mode == SYSTEM_MODE_BLE);

	if (event->delta == 0) {
		return;
	}

	LOG_DBG("[核心] 旋钮 %+d", event->delta);

	if (!knob_first_logged) {
		knob_first_logged = true;
		LOG_INF("[核心] 旋钮首个事件 delta=%+d（%s）", event->delta,
			volume ? "USB/BLE 档 → 音量" : "2.4G 档 → 滚轮");
	}

	if (volume) {
		send_scheduler_volume(event->delta);
	} else {
		send_scheduler_wheel(event->delta);
	}
}

static void handle_host_command_event(const struct hid_host_command_event *event)
{
	switch (event->command) {
	case HID_HOST_COMMAND_SET_PROTOCOL:
		/*
		 * 报告格式（8 B Boot / 17 B Report）由传输层负责切换与补发，
		 * 核心只记录主机的协议要求，供将来的灯效/状态显示等使用。
		 */
		LOG_INF("[核心] 主机协议 -> %s",
			event->value == 0 ? "Boot(8B)" : "Report(17B)");
		break;

	case HID_HOST_COMMAND_SET_LED:
		/* LED 的显示由 hid_led 模块负责，这里只留调试信息 */
		LOG_DBG("[核心] 主机 LED 0x%02x", event->value);
		break;

	default:
		LOG_WRN("[核心] 未知主机命令 %d", (int)event->command);
		break;
	}
}

static bool app_event_handler(const struct app_event_header *aeh)
{
	/* 初始化完成前（上电早期）不处理事件 */
	if (!ready) {
		return false;
	}

	if (is_power_down_event(aeh)) {
		/* error = true 表示挂起失败，系统仍在运行 */
		suspended = !cast_power_down_event(aeh)->error;
		return false;
	}

	if (is_wake_up_event(aeh)) {
		suspended = false;
		return false;
	}

	if (is_mode_event(aeh)) {
		handle_mode_event(cast_mode_event(aeh));
		return false;
	}

	if (is_key_event(aeh)) {
		handle_key_event(cast_key_event(aeh));
		return false;
	}

	if (is_knob_event(aeh)) {
		handle_knob_event(cast_knob_event(aeh));
		return false;
	}

	if (is_hid_host_command_event(aeh)) {
		handle_host_command_event(cast_hid_host_command_event(aeh));
		return false;
	}

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, mode_event);
APP_EVENT_SUBSCRIBE(MODULE, key_event);
APP_EVENT_SUBSCRIBE(MODULE, knob_event);
APP_EVENT_SUBSCRIBE(MODULE, hid_host_command_event);
APP_EVENT_SUBSCRIBE(MODULE, power_down_event);
APP_EVENT_SUBSCRIBE(MODULE, wake_up_event);

int keyboard_core_init(void)
{
	/* NULL = 默认 sink：把 HID 报告打印到 RTT，便于上板核对映射 */
	send_scheduler_init(NULL);

	/* 与 mode_init() 上电默认一致；随后的第一条 mode_event 会覆盖它 */
	active_mode = mode_get();

	/* “-”/“*”/“/” 长按判定：系统工作队列上的 800 ms 延时工作 */
	for (size_t i = 0; i < DEFERRED_KEY_COUNT; i++) {
		k_work_init_delayable(&deferred_work[i], deferred_work_handler);
	}

	ready = true;

	LOG_INF("keyboard core started (NKRO 128 位位图, USB 档旋钮=音量)");

	return 0;
}
