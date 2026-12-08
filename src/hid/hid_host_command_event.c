/*
 * hid_host_command_event 实现：定义 CAF 事件类型并发布。
 */

#include <zephyr/kernel.h>

#include <app_event_manager.h>

#include "hid/hid_host_command_event.h"

APP_EVENT_TYPE_DEFINE(hid_host_command_event, NULL, NULL, APP_EVENT_FLAGS_CREATE());

int hid_host_command_event_publish(enum hid_host_command command, uint8_t value)
{
	struct hid_host_command_event *event = new_hid_host_command_event();

	if (event == NULL) {
		return -ENOMEM;
	}

	event->command = command;
	event->value = value;

	APP_EVENT_SUBMIT(event);

	return 0;
}
