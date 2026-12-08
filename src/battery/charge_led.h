/*
 * charge_led：充电指示灯（LED1，P1.02，低电平点亮）。
 *
 * 行为：
 *   - IP5306 报告“充电中”或“已充满”（USB 仍插着）→ 亮；
 *   - 未充电 / 状态未知 → 灭。
 *
 * 状态来源是 battery 模块发布的 battery_state_event；插拔 USB 时
 * battery 模块会立即补一次采样，因此指示灯不需要等到 60 s 周期。
 */

#ifndef BATTERY_CHARGE_LED_H_
#define BATTERY_CHARGE_LED_H_

/* 配置 LED1 为输出并默认熄灭；失败只降级，不影响充电/键盘功能 */
int charge_led_init(void);

#endif /* BATTERY_CHARGE_LED_H_ */
