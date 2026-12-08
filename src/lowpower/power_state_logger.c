/*
 * power_state_logger：打印 CAF 电源状态切换。
 *
 * 进入低功耗（power_down_event）：enter low power
 * 退出低功耗（wake_up_event）    ：exit low power
 *
 * 用 LOG_RAW 与矩阵按键日志保持同一种裸输出风格。
 */

#include <zephyr/logging/log.h>

#include <app_event_manager.h>
#include <caf/events/power_event.h>

#define MODULE power_state_logger
#include <caf/events/module_state_event.h>

LOG_MODULE_REGISTER(MODULE, LOG_LEVEL_INF);

static bool app_event_handler(const struct app_event_header *aeh)
{
	if (is_power_down_event(aeh)) {
		LOG_RAW("enter low power\n");
		return false;
	}

	if (is_wake_up_event(aeh)) {
		LOG_RAW("exit low power\n");
		return false;
	}

	__ASSERT_NO_MSG(false);

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, power_down_event);
APP_EVENT_SUBSCRIBE(MODULE, wake_up_event);
