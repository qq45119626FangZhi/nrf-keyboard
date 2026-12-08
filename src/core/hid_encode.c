/*
 * hid_encode 实现。
 *
 * 编码算法与 USB Boot / Report 报告完全一致，USB 与 BLE 共用。
 */

#include <string.h>

#include "core/hid_encode.h"

int hid_encode_boot_report(const struct hid_keyboard_state *state, uint8_t *buf)
{
	uint8_t n = 0;

	buf[0] = state->modifiers;
	buf[1] = 0;

	/* usage 0 表示“无按键”，永远不会被置位，从 1 开始 */
	for (unsigned int usage = 1; usage <= HID_KEYBOARD_USAGE_MAX; usage++) {
		if (!hid_keyboard_state_usage_get(state, (uint8_t)usage)) {
			continue;
		}

		if (n == HID_KEYBOARD_KEYS_MAX) {
			break;
		}

		buf[2 + n] = (uint8_t)usage;
		n++;
	}

	memset(&buf[2 + n], 0, HID_KEYBOARD_KEYS_MAX - n);

	return HID_KEYBOARD_BOOT_REPORT_SIZE;
}

int hid_encode_report(const struct hid_keyboard_state *state, uint8_t *buf)
{
	buf[0] = state->modifiers;
	memcpy(&buf[1], state->usages, sizeof(state->usages));

	return HID_KEYBOARD_REPORT_SIZE;
}
