/*
 * led_toggle_event：请求切换 RGB 背光（keyboard_core -> led_effect）。
 *
 * 为什么单独定义事件：
 *   “-”/“*”/“/” 的长按判定必须和 HID 上报放在同一个模块（keyboard_core）里，
 *   才能做到长按时完全不向主机发送字符；而灯效属于 led_effect 模块。
 *   两者之间通过 CAF 事件总线解耦，避免 LED 逻辑反向依赖按键链路。
 */

#ifndef LEDS_LED_TOGGLE_EVENT_H_
#define LEDS_LED_TOGGLE_EVENT_H_

#include <app_event_manager.h>

/* 长按触发的灯效模式 */
enum led_toggle_kind {
	LED_TOGGLE_WHITE = 0,	/* 整条暖白：“-” 长按 */
	LED_TOGGLE_ROW_COLORS,	/* 逐排配色：“*” 长按 */
	LED_TOGGLE_MARQUEE,	/* 跑马灯：“/” 长按 */
};

struct led_toggle_event {
	struct app_event_header header;

	enum led_toggle_kind kind;
};

APP_EVENT_TYPE_DECLARE(led_toggle_event);

/* 分配并发布一次切换请求；返回 0 成功，-ENOMEM 事件池耗尽 */
int led_toggle_event_publish(enum led_toggle_kind kind);

#endif /* LEDS_LED_TOGGLE_EVENT_H_ */
