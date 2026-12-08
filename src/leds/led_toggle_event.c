/*
 * led_toggle_event 实现：定义切换事件类型并发布。
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <app_event_manager.h>

#include "leds/led_toggle_event.h"

LOG_MODULE_REGISTER(led_toggle_event, LOG_LEVEL_INF);

APP_EVENT_TYPE_DEFINE(led_toggle_event, NULL, NULL, APP_EVENT_FLAGS_CREATE());

int led_toggle_event_publish(enum led_toggle_kind kind)
{
	struct led_toggle_event *event = new_led_toggle_event();

	if (event == NULL) {
		LOG_ERR("led_toggle_event allocation failed");
		return -ENOMEM;
	}

	event->kind = kind;

	APP_EVENT_SUBMIT(event);

	return 0;
}
