/*
 * usb_device：USB 设备栈上下文、描述符、使能策略与电源限制。
 */

#ifndef USB_USB_DEVICE_H_
#define USB_USB_DEVICE_H_

#include <stdbool.h>

/*
 * 初始化 USB 复合设备（键盘 HID + Consumer HID + CDC ACM）。
 *
 * 必须在 keyboard_core_init() 之后、mode_init() 之前调用：
 * mode_init() 会立刻发布第一条 mode_event，USB 上下文必须先就绪。
 * 失败时调用方只记录警告，键盘核心/低功耗/电池照常工作。
 */
int usb_device_init(void);

/*
 * 报告通道是否可用：USB 档 + VBUS 存在 + 栈已使能。
 * sink 返回 -ENODEV 的依据。
 */
bool usb_device_is_active(void);

/*
 * 主机是否已完成枚举：键盘 + Consumer 两个 HID 接口都就绪。
 * 也是“可以开始向主机上报”的最终判据。
 */
bool usb_device_is_ready(void);

/* HID 接口编号：就绪判断需要两个接口都完成 SET_CONFIGURATION */
enum usb_hid_iface {
	USB_HID_IFACE_KEYBOARD = 0,
	USB_HID_IFACE_CONSUMER,
};

/*
 * 由各 HID 实例的 iface_ready 回调上报接口状态。
 *
 * 两个接口都就绪时打印一次“枚举成功”并闪 LED2 提示；
 * 任一接口关闭时打印“就绪解除”。
 */
void usb_device_note_iface_ready(enum usb_hid_iface iface, bool ready);

#endif /* USB_USB_DEVICE_H_ */
