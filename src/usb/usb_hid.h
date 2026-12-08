/*
 * usb_hid：两个 HID 实例（键盘 + Consumer）的注册与发送。
 *
 * 内部接口，只给 src/usb 使用；其他模块通过 send_scheduler 的事件/接口
 * 间接使用，不直接依赖 USB。
 */

#ifndef USB_USB_HID_H_
#define USB_USB_HID_H_

#include "core/send_scheduler.h"

/*
 * 注册键盘与 Consumer 两个 HID 实例。
 *
 * 必须早于 usbd_init()：usbd_hid_init() 会检查对应实例是否已注册。
 * 返回 0 表示成功。
 *
 * 本函数不切换调度层的 sink：usbd_init() 失败时要保持默认的 RTT sink，
 * 由 usb_device_init() 在整体成功后再调用
 * send_scheduler_set_sink(usb_hid_sink_get())。
 */
int usb_hid_register_all(void);

/*
 * 链路消失（拔线 / 失能 / 总线复位）时调用：
 * 清就绪与在途标志，并熄灭 NumLock 指示。
 * 不会清除键盘状态缓存，重新枚举后由它补发一帧同步报告。
 */
void usb_hid_reset(void);

/* USB 使用的 sink：keyboard + consumer（本期不提供鼠标滚轮） */
const struct hid_report_sink *usb_hid_sink_get(void);

/* 各实例的注册与发送（usb_hid_register_all 内部使用） */
int usb_hid_keyboard_register(void);
int usb_hid_consumer_register(void);
int usb_hid_keyboard_send(const struct hid_keyboard_state *state);
int usb_hid_consumer_send(const uint8_t usage[HID_CONSUMER_REPORT_SIZE]);
void usb_hid_keyboard_reset(void);
void usb_hid_consumer_reset(void);

#endif /* USB_USB_HID_H_ */
