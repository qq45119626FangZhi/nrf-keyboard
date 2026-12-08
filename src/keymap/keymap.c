/*
 * keymap 模块实现：从 DTS keymap 生成 keycode -> (row, col) 反查表。
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/input/input_keymap.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "keymap/keymap.h"

LOG_MODULE_REGISTER(keymap, LOG_LEVEL_INF);

#define KEYMAP_NODE DT_NODELABEL(keymap0)

#define KEYMAP_ENTRY(keymap_entry) ((keymap_entry) & 0xffff)

#define KEYMAP_ENTRY_ROW(node_id, prop, idx) \
	MATRIX_ROW(DT_PROP_BY_IDX(node_id, prop, idx))
#define KEYMAP_ENTRY_COL(node_id, prop, idx) \
	MATRIX_COL(DT_PROP_BY_IDX(node_id, prop, idx))

#define KEYMAP_POSITION_VALIDATE(node_id, prop, idx)				\
	BUILD_ASSERT(KEYMAP_ENTRY_ROW(node_id, prop, idx) < KEYBOARD_MATRIX_ROWS, \
		     "keymap row out of range");				\
	BUILD_ASSERT(KEYMAP_ENTRY_COL(node_id, prop, idx) < KEYBOARD_MATRIX_COLS, \
		     "keymap col out of range");

#define KEYMAP_POSITION_INIT(node_id, prop, idx)				\
	{								\
		.keycode = KEYMAP_ENTRY(DT_PROP_BY_IDX(node_id, prop, idx)), \
		.row = KEYMAP_ENTRY_ROW(node_id, prop, idx),		\
		.col = KEYMAP_ENTRY_COL(node_id, prop, idx),		\
	},

BUILD_ASSERT(DT_NODE_EXISTS(KEYMAP_NODE), "keymap0 node is missing");
BUILD_ASSERT(DT_PROP(KEYMAP_NODE, row_size) == KEYBOARD_MATRIX_ROWS,
	     "keymap row-size must match KEYBOARD_MATRIX_ROWS");
BUILD_ASSERT(DT_PROP(KEYMAP_NODE, col_size) == KEYBOARD_MATRIX_COLS,
	     "keymap col-size must match KEYBOARD_MATRIX_COLS");
BUILD_ASSERT(DT_PROP_LEN(DT_NODELABEL(kbd_matrix), row_gpios) == KEYBOARD_MATRIX_ROWS,
	     "row-gpios count must match KEYBOARD_MATRIX_ROWS");
BUILD_ASSERT(DT_PROP_LEN(DT_NODELABEL(kbd_matrix), col_gpios) == KEYBOARD_MATRIX_COLS,
	     "col-gpios count must match KEYBOARD_MATRIX_COLS");

DT_FOREACH_PROP_ELEM(KEYMAP_NODE, keymap, KEYMAP_POSITION_VALIDATE)

static const struct key_position positions[] = {
	DT_FOREACH_PROP_ELEM(KEYMAP_NODE, keymap, KEYMAP_POSITION_INIT)
};

BUILD_ASSERT(ARRAY_SIZE(positions) == DT_PROP_LEN(KEYMAP_NODE, keymap),
	     "keymap entry count mismatch");

/* 仅用于 RTT 显示；键名与 3.8 键位表一致。未列出的位置为 NULL。 */
static const char *const key_names[KEYBOARD_MATRIX_ROWS][KEYBOARD_MATRIX_COLS] = {
	[0][3] = "旋钮按键",
	[1][0] = "NUMCLOCK",
	[1][1] = "/",
	[1][2] = "*",
	[1][3] = "-",
	[2][0] = "7",
	[2][1] = "8",
	[2][2] = "9",
	[3][0] = "4",
	[3][1] = "5",
	[3][2] = "6",
	[3][3] = "+",
	[4][0] = "1",
	[4][1] = "2",
	[4][2] = "3",
	[5][0] = "0",
	[5][1] = ".",
	[5][3] = "ENTER",
};

int keymap_init(void)
{
	const struct device *dev = DEVICE_DT_GET(KEYMAP_NODE);

	if (!device_is_ready(dev)) {
		LOG_ERR("%s not ready", dev->name);
		return -ENODEV;
	}

	LOG_INF("%s ready, %u keys", dev->name, (unsigned int)ARRAY_SIZE(positions));
	return 0;
}

const struct key_position *keymap_lookup(uint16_t keycode)
{
	for (size_t i = 0; i < ARRAY_SIZE(positions); i++) {
		if (positions[i].keycode == keycode) {
			return &positions[i];
		}
	}

	return NULL;
}

const char *keymap_key_name(uint8_t row, uint8_t col)
{
	if (row >= KEYBOARD_MATRIX_ROWS || col >= KEYBOARD_MATRIX_COLS) {
		return NULL;
	}

	return key_names[row][col];
}

size_t keymap_size(void)
{
	return ARRAY_SIZE(positions);
}
