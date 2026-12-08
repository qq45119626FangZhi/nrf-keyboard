/*
 * display_ui：屏幕上显示什么、什么时候亮/灭。
 *
 * 横屏 320x172（ST7789V），两行贴顶，y>=40 全部留白：
 *   y=3 ：2026-10-27 TUE    [▭ 100 ▭] ⚡ ᛒ
 *         └ 年月日+星期 ┘   └电量┘   └蓝牙（仅连接时）
 *         电量/蓝牙并排靠右；电量不显示 %，数字画在方框里；
 *         满电绿色、低于 20% 红色、其余白色；蓝牙连接时绿色
 *   y=21：14:30:05              —— 时分秒，与第 1 行间隔 4 px、左对齐
 *   y=40~172：预留区域，以后放模式 / 其它图标
 *   左右各留 12 px 安全边（玻璃边缘被边框压住）。
 *
 * 时间来自 clock（BLE CTS 校时 + NVS），电量来自 battery_level_event /
 * battery_state_event。1 Hz 轮询，但只把变化的行发给面板（band 级比对）：
 * 秒跳约 15 ms，整屏变化才 110 ms。走独立工作队列，不占系统工作队列和
 * CAF 事件线程。
 *
 * 息屏策略与 RGB 灯一致：收到 power_down_event（CAF 空闲 30 s）后
 * DISPOFF + SLPIN + 关背光；wake_up_event（按键/旋钮）后重新上电并重绘。
 */

#ifndef DISPLAY_DISPLAY_UI_H_
#define DISPLAY_DISPLAY_UI_H_

#include <stdbool.h>

/* 初始化 ST7789V 并开始刷新；失败只降级（无屏幕），不影响其它功能 */
int display_ui_init(void);

bool display_ui_is_ready(void);

#endif /* DISPLAY_DISPLAY_UI_H_ */
