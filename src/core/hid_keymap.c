/*
 * hid_keymap 实现：18 个键位的 Usage ID 表。
 *
 * HID Usage ID 取自 <zephyr/usb/class/hid.h> 的 enum hid_kbd_code；
 * SDK 没有“小键盘小数点”，按 HID 规范自己补 0x63。
 */

#include <zephyr/kernel.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/usb/class/hid.h>

#include "core/hid_keymap.h"

/* HID Usage 0x63 = Keypad .（SDK 枚举里没有这一项） */
#define HID_KEY_KP_DOT 99

static const struct {
	uint16_t keycode;
	uint8_t usage;
} usage_map[] = {
	{ INPUT_KEY_ESC,        HID_KEY_ESC },
	{ INPUT_KEY_NUMLOCK,    HID_KEY_NUMLOCK },
	{ INPUT_KEY_KPSLASH,    HID_KEY_KPSLASH },
	{ INPUT_KEY_KPASTERISK, HID_KEY_KPASTERISK },
	{ INPUT_KEY_KPMINUS,    HID_KEY_KPMINUS },
	{ INPUT_KEY_KP7,        HID_KEY_KP_7 },
	{ INPUT_KEY_KP8,        HID_KEY_KP_8 },
	{ INPUT_KEY_KP9,        HID_KEY_KP_9 },
	{ INPUT_KEY_KP4,        HID_KEY_KP_4 },
	{ INPUT_KEY_KP5,        HID_KEY_KP_5 },
	{ INPUT_KEY_KP6,        HID_KEY_KP_6 },
	{ INPUT_KEY_KPPLUS,     HID_KEY_KPPLUS },
	{ INPUT_KEY_KP1,        HID_KEY_KP_1 },
	{ INPUT_KEY_KP2,        HID_KEY_KP_2 },
	{ INPUT_KEY_KP3,        HID_KEY_KP_3 },
	{ INPUT_KEY_KP0,        HID_KEY_KP_0 },
	{ INPUT_KEY_KPDOT,      HID_KEY_KP_DOT },
	{ INPUT_KEY_KPENTER,    HID_KEY_KPENTER },
};

static const struct {
	uint16_t keycode;
	uint8_t mask;
} modifier_map[] = {
	{ INPUT_KEY_LEFTCTRL,   0x01 },
	{ INPUT_KEY_LEFTSHIFT,  0x02 },
	{ INPUT_KEY_LEFTALT,    0x04 },
	{ INPUT_KEY_LEFTMETA,   0x08 },
	{ INPUT_KEY_RIGHTCTRL,  0x10 },
	{ INPUT_KEY_RIGHTSHIFT, 0x20 },
	{ INPUT_KEY_RIGHTALT,   0x40 },
	{ INPUT_KEY_RIGHTMETA,  0x80 },
};

uint8_t hid_keymap_usage(uint16_t keycode)
{
	for (size_t i = 0; i < ARRAY_SIZE(usage_map); i++) {
		if (usage_map[i].keycode == keycode) {
			return usage_map[i].usage;
		}
	}

	return 0;
}

uint8_t hid_keymap_modifier(uint16_t keycode)
{
	for (size_t i = 0; i < ARRAY_SIZE(modifier_map); i++) {
		if (modifier_map[i].keycode == keycode) {
			return modifier_map[i].mask;
		}
	}

	return 0;
}
