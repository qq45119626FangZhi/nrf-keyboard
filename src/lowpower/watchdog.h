/*
 * 硬件看门狗（nRF52840 WDT）。
 *
 * 启动后周期性喂狗；任何让系统工作队列停摆的卡死（死锁、总线等待、
 * 栈溢出后挂起等）都会在超时后整机复位，实现自恢复。
 */

#ifndef LOWPOWER_WATCHDOG_H_
#define LOWPOWER_WATCHDOG_H_

/*
 * 启动看门狗。必须在所有子系统初始化完成之后调用：
 * 初始化过程（settings_load / BLE 建链 / 外设探测）本身可能较慢，
 * 过早启动会把正常的长初始化误判为卡死。
 *
 * 失败时只降级（返回错误码），键盘功能不受影响。
 */
int watchdog_init(void);

#endif /* LOWPOWER_WATCHDOG_H_ */
