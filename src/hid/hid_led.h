/*
 * hid_led：把主机下发的键盘 LED 状态转成可见反馈。
 */

#ifndef HID_HID_LED_H_
#define HID_HID_LED_H_

/*
 * 初始化 NumLock 指示灯（LED2 / P0.17）。
 *
 * 必须在 app_event_manager_init() 之后、主机开始下发 LED 之前调用。
 * 板级未声明 numlock-led-gpios 时返回 0 并降级为“只打日志”。
 */
int hid_led_init(void);

/*
 * USB 枚举成功提示：LED2 闪 2 次（80 ms 亮 / 80 ms 灭）。
 *
 * 只在枚举完成时调用一次；闪烁期间主机下发的 LED 状态会被记住，
 * 闪完自动恢复，不会与 NumLock 指示冲突。
 * 板级未声明 LED 时静默返回。
 */
void hid_led_signal_ready(void);

#endif /* HID_HID_LED_H_ */
