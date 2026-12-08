/*
 * knob：EC11 旋钮编码器输入 -> RTT 打印方向/卡点/角度。
 *
 * 正交解码由 Zephyr 的 gpio-qdec 输入驱动完成（A=P0.10、B=P1.06），
 * 每累计 4 个正交边沿（steps-per-period）上报一次 INPUT_REL_DIAL，
 * 即「一个卡点一个事件」。本模块只做卡点累计与角度换算。
 */

#ifndef KNOB_H_
#define KNOB_H_

#define KNOB_DETENTS_PER_REV 20
#define KNOB_STEPS_PER_REV 80
#define KNOB_DEG_PER_DETENT (360 / KNOB_DETENTS_PER_REV)

/*
 * 初始化旋钮输入链路。
 *
 * 输入回调通过 INPUT_CALLBACK_DEFINE 在链接期注册，本函数负责在
 * main() 中校验 qdec 设备是否就绪。
 */
int knob_init(void);

#endif /* KNOB_H_ */
