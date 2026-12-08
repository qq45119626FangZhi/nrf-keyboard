/*
 * hid_keymap：Linux input 键码 -> HID Usage ID。
 *
 * 键位本身由 devicetree 的 input-keymap 决定（boards/.../keyboard.dts），
 * 这里只做“Zephyr input 键码”到“HID 报告里的 Usage ID”的翻译，
 * 与 USB / BLE / 2.4G 无关，三种模式共用。
 */

#ifndef CORE_HID_KEYMAP_H_
#define CORE_HID_KEYMAP_H_

#include <stdint.h>

/* 返回 HID Usage ID；0 表示该键码没有映射 */
uint8_t hid_keymap_usage(uint16_t keycode);

/* 返回修饰键位（HID 报告首字节）；0 表示不是修饰键 */
uint8_t hid_keymap_modifier(uint16_t keycode);

#endif /* CORE_HID_KEYMAP_H_ */
