/*
 * led_hw：WS2812 灯带的硬件层。
 *
 * 只负责三件事：
 *   1. 5 V 供电轨（P0.13）的开/关时序；
 *   2. 把逻辑颜色（R/G/B 0~255）做全局亮度、Gamma、总电流限幅；
 *   3. 调 led_strip API 输出一帧。
 *
 * 灯效逻辑在 led_effect.c，本层不含任何事件/状态机。
 * 所有函数都必须在工作队列/线程上下文调用（内部有 ms 级延时）。
 */

#ifndef LEDS_LED_HW_H_
#define LEDS_LED_HW_H_

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/drivers/led_strip.h>

/* 初始化 GPIO 与灯带设备；默认保持 5 V 轨关闭 */
int led_hw_init(void);

/* 灯带设备 + 电源 GPIO 是否都初始化成功 */
bool led_hw_is_ready(void);

/* 最近一次初始化失败的错误码；0 = 未失败 */
int led_hw_init_error(void);

/* 灯珠数量（来自 DTS chain-length） */
size_t led_hw_count(void);

bool led_hw_is_powered(void);

/* 开 5 V 轨 + 上电延时 + 清屏；已开时无动作 */
int led_hw_power_on(void);

/* 全黑 → 锁存 → 断 5 V 轨 */
void led_hw_power_off(void);

/*
 * 输出一帧逻辑颜色。未上电/灯带不可用时返回 -EAGAIN。
 * 亮度、Gamma、电流限幅都在这里完成。
 */
int led_hw_show(const struct led_rgb *pixels, size_t count);

#endif /* LEDS_LED_HW_H_ */
