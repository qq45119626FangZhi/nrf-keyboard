/*
 * mode：三模拨档检测（USB / 2.4G / BLE）。
 *
 * 硬件：U1 三档拨动开关 -> R5(1k) + C9(100nF) -> P0.29 / AIN5。
 * 三档电平 0 V / 1.65 V / 3.3 V，阈值 825 mV / 2475 mV。
 *
 * 初始化后按 500 ms 周期采样，连续 3 次一致才确认翻转，
 * 模式变化时通过 CAF 总线发布 mode_event，并用 RTT 打印。
 */

#ifndef MODE_H_
#define MODE_H_

#include <stdbool.h>

#include "mode/mode_event.h"

/*
 * 初始化 SAADC 通道并发布一次初始模式。
 *
 * 返回 0 表示采样循环已启动；失败时调用方只记录警告即可。
 */
int mode_init(void);

/* 当前模式（未完成首次判定时返回 SYSTEM_MODE_USB） */
enum system_mode mode_get(void);

/* 是否已完成一次有效判定 */
bool mode_is_valid(void);

#endif /* MODE_H_ */
