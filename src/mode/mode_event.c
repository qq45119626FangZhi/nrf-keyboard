/*
 * mode_event 实现：定义模式切换事件类型。
 */

#include <zephyr/kernel.h>

#include <app_event_manager.h>

#include "mode/mode_event.h"

APP_EVENT_TYPE_DEFINE(mode_event, NULL, NULL, APP_EVENT_FLAGS_CREATE());

const char *mode_str(enum system_mode mode)
{
	switch (mode) {
	case SYSTEM_MODE_USB:
		return "USB";
	case SYSTEM_MODE_2G4:
		return "2.4G";
	case SYSTEM_MODE_BLE:
		return "BLE";
	default:
		return "?";
	}
}

void mode_event_publish(enum system_mode mode, uint16_t millivolts)
{
	struct mode_event *event = new_mode_event();

	if (event == NULL) {
		return;
	}

	event->mode = mode;
	event->millivolts = millivolts;

	APP_EVENT_SUBMIT(event);
}
