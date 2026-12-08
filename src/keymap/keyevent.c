/*
 * keyevent 实现：定义 CAF 事件类型并发布。
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <app_event_manager.h>

#include "keymap/keyevent.h"

LOG_MODULE_REGISTER(keyevent, LOG_LEVEL_INF);

APP_EVENT_TYPE_DEFINE(key_event, NULL, NULL, APP_EVENT_FLAGS_CREATE());

int keyevent_publish(uint8_t row, uint8_t col, uint16_t keycode,
		     bool pressed, enum key_event_source source)
{
	struct key_event *event = new_key_event();

	if (event == NULL) {
		LOG_ERR("key_event allocation failed");
		return -ENOMEM;
	}

	event->row = row;
	event->col = col;
	event->keycode = keycode;
	event->pressed = pressed;
	event->source = source;

	APP_EVENT_SUBMIT(event);

	return 0;
}
