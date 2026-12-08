/*
 * send_scheduler：HID 报告发送调度层。
 *
 * 职责：
 *   1. 键盘报告按快照排队（深度 8），**快速点按不丢**，每 1 ms 最多发一帧；
 *   2. Consumer（音量 / 静音）走“按下 → 保持 → 松开 → 间隔”步进状态机，
 *      快速旋转时排队不丢步；
 *   3. 滚轮增量合并（每个周期最多 ±127），保留给 BLE / 2.4G；
 *   4. 传输层暂时不可用（未枚举 / 忙 / 非 USB 档）时保留数据并重试。
 *
 * 线程模型：调用者在 CAF 事件线程，实际发送在系统工作队列，
 * 共享状态由 sched_lock 保护。sink 的发送函数必须非阻塞。
 */

#ifndef CORE_SEND_SCHEDULER_H_
#define CORE_SEND_SCHEDULER_H_

#include <stdint.h>

#include "core/hid_report.h"

struct hid_report_sink {
	/*
	 * 返回 0 = 已提交；-EAGAIN = 暂时不可用（保留重试）；
	 * -ENODEV = 通道不可用（丢弃该条并清空本通道待发数据）；
	 * 其他负值 = 丢弃该条并打印警告。
	 */
	int (*keyboard)(const struct hid_keyboard_state *state);
	int (*consumer)(const uint8_t usage[HID_CONSUMER_REPORT_SIZE]);
	int (*mouse)(const struct hid_mouse_report *report);
};

/* sink == NULL 时使用默认的 RTT 打印 sink；应在事件开始前调用一次 */
void send_scheduler_init(const struct hid_report_sink *report_sink);

/* 运行期切换传输层（USB 接入时调用）；NULL 表示回到默认 RTT sink */
void send_scheduler_set_sink(const struct hid_report_sink *report_sink);

/*
 * 释放自己持有的 sink：仅当当前 sink == report_sink 时恢复默认 RTT sink。
 *
 * 多传输层（USB / BLE）同时监听 mode_event 时，监听顺序由链接顺序决定；
 * 若退出方无条件 set_sink(NULL)，会把刚接入的另一方清掉。退出时用本接口。
 */
void send_scheduler_release_sink(const struct hid_report_sink *report_sink);

/* 提交一份键盘状态快照（完整按下集合，重复状态会被去重） */
int send_scheduler_send_keyboard(const struct hid_keyboard_state *state);

/* 累加音量步进（带符号，正反转自然抵消） */
void send_scheduler_volume(int16_t steps);

/*
 * 触发 count 次独立的 Consumer 按键（静音等）。
 * 当前触发源：旋钮按压（R0C3）→ 静音切换（HID_CONSUMER_USAGE_MUTE）。
 */
void send_scheduler_consumer_pulse(uint16_t usage, uint16_t count);

/* 累加滚轮增量；由调度层合并后按周期发出 */
void send_scheduler_wheel(int16_t delta);

/* 丢弃待发数据并停止定时器（模式切换时用，避免旧通道残留） */
void send_scheduler_reset(void);

#endif /* CORE_SEND_SCHEDULER_H_ */
