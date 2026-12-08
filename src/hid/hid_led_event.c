/*
 * hid_led_event 实现：定义 CAF 事件类型并发布。
 */

#include <zephyr/kernel.h>

#include <app_event_manager.h>

#include "hid/hid_led_event.h"

APP_EVENT_TYPE_DEFINE(hid_led_event, NULL, NULL, APP_EVENT_FLAGS_CREATE());

int hid_led_event_publish(uint8_t leds)
{
	struct hid_led_event *event = new_hid_led_event();

	if (event == NULL) {
		return -ENOMEM;
	}

	event->leds = leds;

	APP_EVENT_SUBMIT(event);

	return 0;
}
