/*
 * knobevent 实现：定义 CAF 事件类型并发布。
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <app_event_manager.h>

#include "keymap/knobevent.h"

LOG_MODULE_REGISTER(knobevent, LOG_LEVEL_INF);

APP_EVENT_TYPE_DEFINE(knob_event, NULL, NULL, APP_EVENT_FLAGS_CREATE());

int knobevent_publish(int16_t delta)
{
	struct knob_event *event;

	if (delta == 0) {
		return 0;
	}

	event = new_knob_event();
	if (event == NULL) {
		LOG_ERR("knob_event allocation failed");
		return -ENOMEM;
	}

	event->delta = delta;

	APP_EVENT_SUBMIT(event);

	return 0;
}
