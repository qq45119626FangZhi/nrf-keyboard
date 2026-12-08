/*
 * knobevent：旋钮卡点事件的 CAF 事件定义。
 *
 * gpio-qdec 在输入线程里产生 INPUT_REL_DIAL 事件，knob.c 把它转换成
 * CAF 事件；键盘核心、HID 调度层只订阅该事件，不直接依赖输入驱动。
 */

#ifndef KNOBEVENT_H_
#define KNOBEVENT_H_

#include <stdint.h>

#include <app_event_manager.h>

struct knob_event {
	struct app_event_header header;

	/* 卡点增量：+N 顺时针，-N 逆时针（快速旋转时 |N| 可以大于 1） */
	int16_t delta;
};

APP_EVENT_TYPE_DECLARE(knob_event);

/*
 * 分配并发布一条 knob_event；delta == 0 时直接返回。
 *
 * 返回 0 表示已提交；-ENOMEM 表示事件池耗尽。
 */
int knobevent_publish(int16_t delta);

#endif /* KNOBEVENT_H_ */
