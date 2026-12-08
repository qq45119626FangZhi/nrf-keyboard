/*
 * hid_led_event：主机下发的键盘 LED 状态（NumLock / CapsLock / ...）。
 *
 * 数据来源是键盘 HID 接口的 SET_REPORT（output report）。
 * 本期只用于：
 *   1. RTT 打印 USB 下发的 LED 字节，作为验收依据；
 *   2. 临时借用 LED2（P0.17）显示 NumLock。
 * 后续 RGB / WS2812 模块直接订阅该事件即可，不需要改 USB 层。
 */

#ifndef HID_HID_LED_EVENT_H_
#define HID_HID_LED_EVENT_H_

#include <stdint.h>

#include <zephyr/sys/util.h>
#include <app_event_manager.h>

/* 与 HID 规范 LED usage 0x01..0x05 一一对应（output report 的 bit0..bit4） */
#define HID_LED_NUM_LOCK	BIT(0)
#define HID_LED_CAPS_LOCK	BIT(1)
#define HID_LED_SCROLL_LOCK	BIT(2)
#define HID_LED_COMPOSE		BIT(3)
#define HID_LED_KANA		BIT(4)

struct hid_led_event {
	struct app_event_header header;

	/* 主机下发的原始 LED 字节：bit0 NumLock、bit1 CapsLock、... */
	uint8_t leds;
};

APP_EVENT_TYPE_DECLARE(hid_led_event);

/*
 * 发布一次 LED 状态事件。
 *
 * 只应在值真正变化时调用，避免主机重复 SET_REPORT 刷屏。
 * 返回 0 表示已提交；-ENOMEM 表示事件池耗尽。
 */
int hid_led_event_publish(uint8_t leds);

#endif /* HID_HID_LED_EVENT_H_ */
