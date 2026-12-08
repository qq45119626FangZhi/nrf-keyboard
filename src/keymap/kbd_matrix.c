/*
 * kbd_matrix 实现：订阅 keymap 设备事件，打印并转发为 key_event。
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "keymap/kbd_matrix.h"
#include "keymap/keyevent.h"
#include "keymap/keymap.h"

LOG_MODULE_REGISTER(kbd_matrix, LOG_LEVEL_INF);

#define MATRIX_NODE DT_NODELABEL(kbd_matrix)
#define KEYMAP_NODE DT_NODELABEL(keymap0)

/*
 * input-keymap 输出的是带 sync 的 INPUT_EV_KEY：
 *   value=1 按下，value=0 抬起。
 * 两种状态都打印，格式：`[行,列]-键名 按下(UP)` / `[行,列]-键名 抬起(DOWN)`。
 * 旋钮按压（R0C3）同样输出，键名为“旋钮按键”。
 */
static void kbd_matrix_key_cb(struct input_event *evt, void *user_data)
{
	const struct key_position *pos;
	enum key_event_source source;
	const char *name;
	bool pressed;

	ARG_UNUSED(user_data);

	if (evt->type != INPUT_EV_KEY || !evt->sync) {
		return;
	}

	pos = keymap_lookup(evt->code);
	if (pos == NULL) {
		LOG_WRN("no keymap entry for keycode %u", evt->code);
		return;
	}

	pressed = (evt->value != 0);
	name = keymap_key_name(pos->row, pos->col);

	LOG_RAW("[%u,%u]-%s %s\n", pos->row, pos->col,
		name != NULL ? name : "?", pressed ? "按下(UP)" : "抬起(DOWN)");

	source = (pos->row == KEYBOARD_KNOB_ROW && pos->col == KEYBOARD_KNOB_COL)
			 ? KEY_EVENT_SOURCE_KNOB
			 : KEY_EVENT_SOURCE_MATRIX;

	(void)keyevent_publish(pos->row, pos->col, pos->keycode, pressed, source);
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(KEYMAP_NODE), kbd_matrix_key_cb, NULL);

int kbd_matrix_init(void)
{
	const struct device *matrix = DEVICE_DT_GET(MATRIX_NODE);
	const struct device *keymap = DEVICE_DT_GET(KEYMAP_NODE);

	if (!device_is_ready(matrix)) {
		LOG_ERR("%s not ready", matrix->name);
		return -ENODEV;
	}

	if (!device_is_ready(keymap)) {
		LOG_ERR("%s not ready", keymap->name);
		return -ENODEV;
	}

	LOG_INF("matrix %s -> keymap %s, %u keys",
		matrix->name, keymap->name, (unsigned int)keymap_size());

	return 0;
}
