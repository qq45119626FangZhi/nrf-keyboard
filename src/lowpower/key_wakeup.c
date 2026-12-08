/*
 * key_wakeup：用户活动触发的 CAF 电源状态迁移。
 *
 * 订阅 power_down_event / wake_up_event 维护本地 suspended 状态；
 * 按键按下、旋钮旋转时二选一：
 *   - 已挂起：提交 wake_up_event，让 power manager 回到 IDLE
 *   - 未挂起：提交 keep_alive_event，重置 power manager 的空闲倒计时
 *
 * 旋钮旋转在 keymap/knob.c 里已提交过 keep_alive_event，这里只补“挂起时唤醒”：
 * keep_alive 只在 IDLE 状态清零计数，不能把已经挂起的系统叫醒。
 *
 * 事件一律不消费（return false），key_event / knob_event 继续广播给其他订阅者。
 * 本模块不上报 module_state_event：power manager 在 SUSPENDING 期间收到
 * 任何模块的 STANDBY 都会重新提交 power_down_event，同步上报会形成递归。
 */

#include <zephyr/types.h>

#include <app_event_manager.h>
#include <caf/events/keep_alive_event.h>
#include <caf/events/power_event.h>

#define MODULE key_wakeup
#include <caf/events/module_state_event.h>

#include "keymap/keyevent.h"
#include "keymap/knobevent.h"

static bool suspended;

static bool app_event_handler(const struct app_event_header *aeh)
{
	if (is_power_down_event(aeh)) {
		suspended = true;
		return false;
	}

	if (is_wake_up_event(aeh)) {
		suspended = false;
		return false;
	}

	if (is_key_event(aeh)) {
		const struct key_event *event = cast_key_event(aeh);

		if (event->pressed) {
			if (suspended) {
				/* 先清标志，不依赖本模块能否收到自己提交的事件 */
				suspended = false;
				APP_EVENT_SUBMIT(new_wake_up_event());
			} else {
				keep_alive();
			}
		}

		return false;
	}

	if (is_knob_event(aeh)) {
		/* 旋转也算用户活动：挂起时唤回 IDLE，未挂起时 keep_alive 已在
		 * knob.c 提交，这里不重复。
		 */
		if (suspended) {
			suspended = false;
			APP_EVENT_SUBMIT(new_wake_up_event());
		}

		return false;
	}

	__ASSERT_NO_MSG(false);

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, power_down_event);
APP_EVENT_SUBSCRIBE(MODULE, wake_up_event);
APP_EVENT_SUBSCRIBE(MODULE, key_event);
APP_EVENT_SUBSCRIBE(MODULE, knob_event);
