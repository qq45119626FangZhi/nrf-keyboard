/*
 * keymap 模块：DTS keymap 节点 -> C 反查表 + RTT 键名。
 *
 * DTS 是键位的唯一来源；本模块只做编译期展开，不重复维护键位。
 */

#ifndef KEYMAP_H_
#define KEYMAP_H_

#include <stddef.h>
#include <stdint.h>

#define KEYBOARD_MATRIX_ROWS 6
#define KEYBOARD_MATRIX_COLS 4

#define KEYBOARD_KNOB_ROW 0
#define KEYBOARD_KNOB_COL 3

struct key_position {
	uint16_t keycode;
	uint8_t row;
	uint8_t col;
};

/* 校验 keymap 设备就绪；表本身在编译期生成 */
int keymap_init(void);

/* keycode -> (row, col)，未找到返回 NULL */
const struct key_position *keymap_lookup(uint16_t keycode);

/* (row, col) -> 键名，未定义位置返回 NULL */
const char *keymap_key_name(uint8_t row, uint8_t col);

/* keymap 表项数量 */
size_t keymap_size(void);

#endif /* KEYMAP_H_ */
