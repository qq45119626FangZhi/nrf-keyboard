/*
 * battery：电池电压/电量采集。
 *
 * 初始化后按周期通过 CAF 总线发布 battery_level_event / battery_state_event。
 */

#ifndef BATTERY_H_
#define BATTERY_H_

/*
 * 初始化 SAADC 通道、打开分压使能（P0.09 常开）并启动周期采样。
 *
 * 返回 0 表示电压采集已启动；失败时调用方只记录警告即可，
 * 不要因此中止其他功能的初始化。
 */
int battery_init(void);

#endif /* BATTERY_H_ */
