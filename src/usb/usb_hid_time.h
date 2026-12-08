/*
 * usb_hid_time：主机通过 USB HID 自定义输出报告下发时间。
 *
 * 为什么需要它：USB HID 规范里没有任何时间字段，设备也无法主动向主机
 * 发起请求，所以"读电脑时间"只能由主机写过来。本模块提供一个厂商自定义
 * 集合（Usage Page 0xFF00，Report ID 0x10），PC 端小程序写 8 字节，
 * 固件转成 clock_set_fields()，与 BLE CTS 走同一条时间通路。
 *
 * 报文（不含 Report ID 的 8 字节，小端）：
 *   [0..1] 年（uint16 LE，如 2026 = 0x07EA）
 *   [2]    月 1~12
 *   [3]    日 1~31
 *   [4]    时 0~23
 *   [5]    分 0~59
 *   [6]    秒 0~59
 *   [7]    保留（填 0；留给以后做时区/有效性标志）
 *
 * 中断 OUT 传输时主机把 Report ID 放在缓冲第一个字节，共 9 字节；
 * 走控制管道 SET_REPORT 时不带 ID，共 8 字节。两种路径都能收。
 */

#ifndef USB_USB_HID_TIME_H_
#define USB_USB_HID_TIME_H_

/* 注册时间下发接口；失败只降级（键盘/多媒体不受影响） */
int usb_hid_time_register(void);

#endif /* USB_USB_HID_TIME_H_ */
