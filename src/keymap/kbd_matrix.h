/*
 * kbd_matrix：矩阵按键输入 -> RTT 打印 + key_event。
 *
 * 扫描与消抖由 Zephyr 的 gpio-kbd-matrix / input-keymap 驱动完成；
 * 本模块只负责接收 keymap 设备的输入事件，打印 `[行,列]-键名 状态`，
 * 并把按下/松开统一发布为 CAF key_event。
 */

#ifndef KBD_MATRIX_H_
#define KBD_MATRIX_H_

/*
 * 初始化矩阵输入链路。
 *
 * 输入回调通过 INPUT_CALLBACK_DEFINE 在链接期注册，本函数负责在
 * main() 中校验 matrix / keymap 设备是否就绪。
 */
int kbd_matrix_init(void);

#endif /* KBD_MATRIX_H_ */
