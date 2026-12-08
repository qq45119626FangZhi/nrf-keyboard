/*
 * battery_event 实现：定义两个 CAF 事件类型。
 */

#include <zephyr/kernel.h>

#include <app_event_manager.h>

#include "battery/battery_event.h"

APP_EVENT_TYPE_DEFINE(battery_level_event, NULL, NULL, APP_EVENT_FLAGS_CREATE());
APP_EVENT_TYPE_DEFINE(battery_state_event, NULL, NULL, APP_EVENT_FLAGS_CREATE());

const char *battery_state_str(enum battery_state state)
{
	switch (state) {
	case BATTERY_STATE_IDLE:
		return "IDLE";
	case BATTERY_STATE_CHARGING:
		return "CHARGING";
	case BATTERY_STATE_FULL:
		return "FULL";
	case BATTERY_STATE_ERROR:
		return "ERROR";
	case BATTERY_STATE_UNKNOWN:
	default:
		return "UNKNOWN";
	}
}
