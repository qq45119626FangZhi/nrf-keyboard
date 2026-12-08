/*
 * mode_event：三模（USB / 2.4G / BLE）切换事件。
 *
 * 由 mode 模块在拨档位置变化时发布，初始模式在上电时发布一次。
 * 事件只在模式真正变化时产生，订阅者不必做去重。
 *
 * 订阅者建议：
 *   - HID 传输层：停止旧通道、释放全部按键、启动新通道；
 *   - RGB 指示：按模式切换颜色；
 *   - 键盘核心：切换瞬间丢弃队列中残留的按键事件（已确认策略）。
 */

#ifndef MODE_EVENT_H_
#define MODE_EVENT_H_

#include <stdint.h>

#include <app_event_manager.h>

enum system_mode {
	SYSTEM_MODE_USB = 0,	/* 拨档 < 825 mV */
	SYSTEM_MODE_2G4,	/* 825 mV ~ 2475 mV */
	SYSTEM_MODE_BLE,	/* >= 2475 mV */
	SYSTEM_MODE_COUNT,
};

struct mode_event {
	struct app_event_header header;

	enum system_mode mode;
	uint16_t millivolts;	/* 判定时的实测电压 */
};

APP_EVENT_TYPE_DECLARE(mode_event);

/* 日志/调试用；未知枚举值返回 "?" */
const char *mode_str(enum system_mode mode);

/*
 * 发布一次模式事件。mode.c 内部使用，其他模块也可以用它强制切换，
 * 但正常路径应通过拨档检测产生事件。
 */
void mode_event_publish(enum system_mode mode, uint16_t millivolts);

#endif /* MODE_EVENT_H_ */
