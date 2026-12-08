/*
 * keyevent：按键事件定义与发布。
 *
 * 所有按键（矩阵键、旋钮按压）统一发布为 CAF key_event，
 * 业务订阅者只需订阅该事件，不直接依赖输入驱动。
 */

#ifndef KEYEVENT_H_
#define KEYEVENT_H_

#include <stdbool.h>
#include <stdint.h>

#include <app_event_manager.h>

enum key_event_source {
	KEY_EVENT_SOURCE_MATRIX = 0,
	KEY_EVENT_SOURCE_KNOB,
};

struct key_event {
	struct app_event_header header;
	uint8_t row;
	uint8_t col;
	uint16_t keycode;
	bool pressed;
	enum key_event_source source;
};

APP_EVENT_TYPE_DECLARE(key_event);

/*
 * 分配并发布一条 key_event。
 *
 * 返回 0 表示已提交；-ENOMEM 表示事件池耗尽。
 */
int keyevent_publish(uint8_t row, uint8_t col, uint16_t keycode,
		     bool pressed, enum key_event_source source);

#endif /* KEYEVENT_H_ */
