/*
 * 矩阵原始电平诊断（仅调试用）。
 *
 * 目的：绕过 gpio-kbd-matrix / input-keymap / CAF 事件链路，直接用与 DTS
 * 相同的 GPIO 逐个拉高一列并读取所有行。这样可以判定“某个按键没有事件”
 * 是硬件（开关、二极管、焊接、排线）问题还是软件问题：
 *
 *   matrix_diag scan [秒数]    默认扫描 15 秒
 *
 * 运行期间由用户按下待测按键：
 *   - 若对应 COL/ROW 打印出来，说明引脚映射与硬件通路正常，问题在驱动参数
 *     或上层软件；
 *   - 若完全不出现，说明该 (行,列) 的硬件通路未闭合（开关/二极管/焊接）。
 *
 * 实现要点：
 *   - 通过 PM suspend 让矩阵驱动线程停止扫描并关闭行中断；
 *   - 重新配置引脚为“列推挽输出、行下拉输入”，逐个列驱动；
 *   - 结束后恢复引脚并 resume，驱动会自行恢复全列驱动与行中断。
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>

#include "keymap/keymap.h"

LOG_MODULE_REGISTER(matrix_diag, LOG_LEVEL_INF);

#define MATRIX_NODE DT_NODELABEL(kbd_matrix)
#define ROW_COUNT   DT_PROP_LEN(MATRIX_NODE, row_gpios)
#define COL_COUNT   DT_PROP_LEN(MATRIX_NODE, col_gpios)

BUILD_ASSERT(ROW_COUNT == KEYBOARD_MATRIX_ROWS, "row-gpios count mismatch");
BUILD_ASSERT(COL_COUNT == KEYBOARD_MATRIX_COLS, "col-gpios count mismatch");
BUILD_ASSERT(COL_COUNT <= 8, "column mask must fit in uint8_t");

static const struct gpio_dt_spec row_gpios[] = {
	DT_FOREACH_PROP_ELEM_SEP(MATRIX_NODE, row_gpios, GPIO_DT_SPEC_GET_BY_IDX, (,))
};

static const struct gpio_dt_spec col_gpios[] = {
	DT_FOREACH_PROP_ELEM_SEP(MATRIX_NODE, col_gpios, GPIO_DT_SPEC_GET_BY_IDX, (,))
};

/* 驱动 suspend 后扫描线程最多还要跑一个 poll-timeout 周期，等它完全停下 */
#define SUSPEND_SETTLE_MS 150

static void print_state(uint8_t col, uint8_t rows)
{
	LOG_INF("COL%u rows=0x%02x", col, rows);

	for (uint8_t r = 0; r < ROW_COUNT; r++) {
		if (rows & BIT(r)) {
			const char *name = keymap_key_name(r, col);

			LOG_INF("    [%u,%u]-%s", r, col, name != NULL ? name : "(undefined)");
		}
	}
}

static void print_pin_map(void)
{
	for (uint8_t r = 0; r < ROW_COUNT; r++) {
		LOG_INF("ROW%u = %s.%u", r, row_gpios[r].port->name, row_gpios[r].pin);
	}

	for (uint8_t c = 0; c < COL_COUNT; c++) {
		LOG_INF("COL%u = %s.%u", c, col_gpios[c].port->name, col_gpios[c].pin);
	}
}

static int restore_pins(void)
{
	int ret = 0;

	/* 列回到未选中电平（低），行回到带下拉的输入 */
	for (uint8_t c = 0; c < COL_COUNT; c++) {
		int err = gpio_pin_configure_dt(&col_gpios[c], GPIO_OUTPUT_INACTIVE);

		if (err != 0 && ret == 0) {
			ret = err;
		}
	}

	for (uint8_t r = 0; r < ROW_COUNT; r++) {
		int err = gpio_pin_configure_dt(&row_gpios[r], GPIO_INPUT);

		if (err != 0 && ret == 0) {
			ret = err;
		}
	}

	return ret;
}

static int cmd_scan(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = DEVICE_DT_GET(MATRIX_NODE);
	unsigned long seconds = 15UL;
	uint8_t last[COL_COUNT];
	int ret;

	if (argc > 1) {
		int err;

		seconds = shell_strtoul(argv[1], 10, &err);
		if (err != 0 || seconds == 0 || seconds > 120) {
			shell_error(sh, "invalid duration, expect 1..120 seconds");
			return -EINVAL;
		}
	}

	if (!device_is_ready(dev)) {
		shell_error(sh, "matrix device %s not ready", dev->name);
		return -ENODEV;
	}

	ret = pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND);
	if (ret != 0 && ret != -EALREADY) {
		shell_error(sh, "suspend failed: %d", ret);
		return ret;
	}

	/* 等驱动线程结束当前轮询，此时行中断已关闭 */
	k_msleep(SUSPEND_SETTLE_MS);

	ret = 0;
	for (uint8_t c = 0; c < COL_COUNT; c++) {
		int err = gpio_pin_configure_dt(&col_gpios[c], GPIO_OUTPUT_INACTIVE);

		if (err != 0) {
			LOG_ERR("COL%u configure failed: %d", c, err);
			ret = err;
		}
	}
	for (uint8_t r = 0; r < ROW_COUNT; r++) {
		int err = gpio_pin_configure_dt(&row_gpios[r], GPIO_INPUT);

		if (err != 0) {
			LOG_ERR("ROW%u configure failed: %d", r, err);
			ret = err;
		}
	}
	if (ret != 0) {
		LOG_ERR("pin configuration failed: %d", ret);
		(void)restore_pins();
		(void)pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME);
		return ret;
	}

	print_pin_map();
	LOG_INF("raw matrix scan started, press the key under test (%lu s)", seconds);

	memset(last, 0xff, sizeof(last));

	for (unsigned long it = 0; it < seconds * 50UL; it++) {
		for (uint8_t c = 0; c < COL_COUNT; c++) {
			uint8_t rows = 0;

			(void)gpio_pin_set_dt(&col_gpios[c], 1);
			k_busy_wait(200);

			for (uint8_t r = 0; r < ROW_COUNT; r++) {
				if (gpio_pin_get_dt(&row_gpios[r]) > 0) {
					rows |= BIT(r);
				}
			}

			(void)gpio_pin_set_dt(&col_gpios[c], 0);

			if (rows != last[c]) {
				last[c] = rows;
				print_state(c, rows);
			}
		}

		k_msleep(20);
	}

	(void)restore_pins();
	ret = pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME);
	if (ret != 0 && ret != -EALREADY) {
		LOG_ERR("resume failed: %d", ret);
	}

	LOG_INF("raw matrix scan finished");

	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_matrix_diag,
	SHELL_CMD_ARG(scan, NULL,
		      "Scan raw matrix pins. Usage: matrix_diag scan [seconds]",
		      cmd_scan, 1, 1),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(matrix_diag, &sub_matrix_diag, "Raw kbd matrix diagnostics", NULL);
