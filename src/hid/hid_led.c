/*
 * hid_led：订阅主机下发的 LED 状态。
 *
 * 本期职责（对应需求 AC3 与决策点 D8）：
 *   1. 把收到的 LED 字节打印到 RTT（`[USB] LED 0x01 NumLock=1`），作为验收依据；
 *   2. 临时借用 LED2（P0.17，低电平点亮）显示 NumLock，让状态“立即可见”。
 *
 * ⚠️ LED2 在《整体规划》§4.10 中分配给充电/低电指示。当前电池模块还没有
 *    驱动这颗灯，所以不冲突；将来做充电指示时，必须把 NumLock 改到 RGB
 *    （WS2812，DATA=P0.20）或者另想办法，否则两处会互相抢这颗灯。
 *    改法：删掉本文件的 numlock_led 操作，保留事件订阅与日志即可。
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

#include <app_event_manager.h>

#define MODULE hid_led
#include <caf/events/module_state_event.h>

#include "hid/hid_led.h"
#include "hid/hid_led_event.h"

LOG_MODULE_REGISTER(MODULE, LOG_LEVEL_INF);

/*
 * 板级在 zephyr,user 下声明 numlock-led-gpios。
 * 未声明时（GPIO_DT_SPEC_GET_OR 返回空描述符）只打印日志，不操作 GPIO。
 */
static const struct gpio_dt_spec numlock_led =
	GPIO_DT_SPEC_GET_OR(DT_PATH(zephyr_user), numlock_led_gpios, {0});

static bool led_ready;

/* USB 就绪提示：闪 2 次，每次 80 ms 亮 / 80 ms 灭 */
#define READY_BLINK_ON_MS	80
#define READY_BLINK_COUNT	2

/* 主机最近一次下发的 LED 字节；闪烁期间只记录，结束后再恢复 */
static uint8_t last_leds;

/* 闪烁状态：phase 偶数 = 亮，奇数 = 灭 */
static bool blink_active;
static uint8_t blink_phase;

static void blink_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(blink_work, blink_work_handler);

static void numlock_led_set(bool on)
{
	/* GPIO_ACTIVE_LOW 由描述符处理：逻辑 1 = 点亮 */
	int err = gpio_pin_set_dt(&numlock_led, on ? 1 : 0);

	if (err != 0) {
		LOG_WRN("NumLock LED set failed: %d", err);
	}
}

static void numlock_led_apply(uint8_t leds)
{
	last_leds = leds;

	if (blink_active) {
		/* 正在闪就绪提示：先记住主机状态，闪完由 blink_work 恢复 */
		return;
	}

	numlock_led_set((leds & HID_LED_NUM_LOCK) != 0);
}

static void blink_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!blink_active) {
		return;
	}

	if (blink_phase >= (READY_BLINK_COUNT * 2U)) {
		blink_active = false;
		numlock_led_set((last_leds & HID_LED_NUM_LOCK) != 0);
		return;
	}

	numlock_led_set((blink_phase % 2U) == 0U);
	blink_phase++;

	(void)k_work_reschedule(&blink_work, K_MSEC(READY_BLINK_ON_MS));
}

void hid_led_signal_ready(void)
{
	if (!led_ready || blink_active) {
		return;
	}

	blink_active = true;
	blink_phase = 0;

	(void)k_work_reschedule(&blink_work, K_NO_WAIT);
}

int hid_led_init(void)
{
	int err;

	if (numlock_led.port == NULL) {
		LOG_WRN("未声明 numlock-led-gpios，NumLock 只输出日志");
		return 0;
	}

	if (!gpio_is_ready_dt(&numlock_led)) {
		LOG_ERR("%s not ready", numlock_led.port->name);
		return -ENODEV;
	}

	err = gpio_pin_configure_dt(&numlock_led, GPIO_OUTPUT_INACTIVE);
	if (err != 0) {
		LOG_ERR("NumLock LED configure failed: %d", err);
		return err;
	}

	led_ready = true;

	return 0;
}

static bool app_event_handler(const struct app_event_header *aeh)
{
	if (is_hid_led_event(aeh)) {
		const struct hid_led_event *event = cast_hid_led_event(aeh);

		LOG_INF("[USB] LED 0x%02x NumLock=%d CapsLock=%d ScrollLock=%d",
			event->leds,
			(event->leds & HID_LED_NUM_LOCK) ? 1 : 0,
			(event->leds & HID_LED_CAPS_LOCK) ? 1 : 0,
			(event->leds & HID_LED_SCROLL_LOCK) ? 1 : 0);

		if (led_ready) {
			numlock_led_apply(event->leds);
		}
	}

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, hid_led_event);
