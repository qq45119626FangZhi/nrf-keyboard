/*
 * battery_event：电池电压/电量与充电状态事件。
 *
 * 事件划分与 nRF Desktop 的 battery_event.h 保持一致：
 *   battery_level_event  —— 电压 + 电量百分比，周期发布
 *   battery_state_event  —— 充电状态，状态源为 IP5306（不可用时为 UNKNOWN）
 *
 * 除 battery.c 外没有其他模块发布这些事件，订阅者按需监听即可。
 */

#ifndef BATTERY_EVENT_H_
#define BATTERY_EVENT_H_

#include <stdint.h>

#include <app_event_manager.h>

enum battery_state {
	BATTERY_STATE_UNKNOWN = 0,
	BATTERY_STATE_IDLE,	/* 放电中 */
	BATTERY_STATE_CHARGING,
	BATTERY_STATE_FULL,
	BATTERY_STATE_ERROR,
};

struct battery_level_event {
	struct app_event_header header;

	uint16_t millivolts;	/* 电池电压（滤波后，已折算分压比） */
	uint8_t percent;	/* 0~100 */
};

struct battery_state_event {
	struct app_event_header header;

	enum battery_state state;
};

APP_EVENT_TYPE_DECLARE(battery_level_event);
APP_EVENT_TYPE_DECLARE(battery_state_event);

/* 日志用；未知枚举值返回 "UNKNOWN" */
const char *battery_state_str(enum battery_state state);

#endif /* BATTERY_EVENT_H_ */
