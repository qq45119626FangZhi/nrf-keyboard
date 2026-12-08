/*
 * HID 报告格式与键盘状态（与传输层无关）。
 *
 * 传输层（USB HID / BLE HID / 2.4G）只负责把这里的字节原样发出去，
 * 描述符必须与这里的长度一致：
 *
 *   键盘 Report Protocol  1 + 16 = 17 B（修饰键 + 128 位 usage 位图）
 *   键盘 Boot Protocol    8 B（修饰键 + 保留 + 6 个 usage）
 *   键盘 LED 输出         1 B（5 个 LED 位 + 3 位填充）
 *   Consumer 输入         2 B（小端 16 位 usage，0 = 松开）
 *   鼠标滚轮              4 B（按键 + X + Y + 滚轮，X/Y 恒为 0）
 */

#ifndef CORE_HID_REPORT_H_
#define CORE_HID_REPORT_H_

#include <stdbool.h>
#include <stdint.h>

/* ===== 键盘 ===== */

/* Boot Protocol 单包最多 6 个普通键（修饰键单独占首字节） */
#define HID_KEYBOARD_KEYS_MAX		6

/* NKRO 位图覆盖 HID Usage 0x00..0x7F（本键盘最大 usage 为 99） */
#define HID_KEYBOARD_USAGE_BITS		128
#define HID_KEYBOARD_USAGE_BYTES	(HID_KEYBOARD_USAGE_BITS / 8)
#define HID_KEYBOARD_USAGE_MAX		(HID_KEYBOARD_USAGE_BITS - 1)

/* 输入报告长度：Report Protocol 17 B，Boot Protocol 8 B */
#define HID_KEYBOARD_REPORT_SIZE	(1 + HID_KEYBOARD_USAGE_BYTES)
#define HID_KEYBOARD_BOOT_REPORT_SIZE	8

/*
 * 键盘的完整状态。
 *
 * 这是一份“按下集合”的快照：每次变化都发完整状态，传输层不需要理解增量。
 * 位图布局：usages[N / 8] 的 bit(N % 8) = HID Usage N。
 */
struct hid_keyboard_state {
	uint8_t modifiers;			/* bit0 LCtrl ... bit7 RMeta */
	uint8_t usages[HID_KEYBOARD_USAGE_BYTES];
};

static inline bool hid_keyboard_state_usage_get(const struct hid_keyboard_state *state,
						uint8_t usage)
{
	if (usage > HID_KEYBOARD_USAGE_MAX) {
		return false;
	}

	return (state->usages[usage >> 3] & (uint8_t)(1U << (usage & 0x07))) != 0;
}

static inline void hid_keyboard_state_usage_set(struct hid_keyboard_state *state,
						uint8_t usage, bool pressed)
{
	if (usage > HID_KEYBOARD_USAGE_MAX) {
		return;
	}

	if (pressed) {
		state->usages[usage >> 3] |= (uint8_t)(1U << (usage & 0x07));
	} else {
		state->usages[usage >> 3] &= (uint8_t)~(1U << (usage & 0x07));
	}
}

/* ===== Consumer（音量 / 静音） ===== */

/* 16 位 usage 数组报告，同一时刻只允许一个按键，0 表示松开 */
#define HID_CONSUMER_REPORT_SIZE	2

#define HID_CONSUMER_USAGE_NONE		0x0000
#define HID_CONSUMER_USAGE_MUTE		0x00E2
#define HID_CONSUMER_USAGE_VOL_UP	0x00E9
#define HID_CONSUMER_USAGE_VOL_DOWN	0x00EA

/* ===== 鼠标（USB 不使用；BLE 档旋钮走滚轮） ===== */

/*
 * 标准鼠标输入报告：按键 + X + Y + 滚轮。
 * X/Y 恒为 0（本键盘没有指针），保留它们是为了让主机 HID 解析器
 * 看到一个完整的鼠标集合，避免“只有滚轮”的非常规描述符被拒绝。
 */
struct hid_mouse_report {
	uint8_t buttons;
	int8_t x;
	int8_t y;
	int8_t wheel;				/* +1 向上滚，-1 向下滚 */
};

#endif /* CORE_HID_REPORT_H_ */
