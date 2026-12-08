/*
 * knob 实现：订阅 gpio-qdec 设备的 REL 事件，打印、累计卡点，
 * 并转成 knob_event 发布到 CAF 总线。
 *
 * gpio-qdec 每累计 steps-per-period（=4）个正交边沿上报一次：
 *   evt->type  = INPUT_EV_REL
 *   evt->code  = INPUT_REL_DIAL
 *   evt->value = 卡点增量（+1 顺时针 / -1 逆时针，快速旋转可能为 ±N）
 *   evt->sync  = true
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>

#include <caf/events/keep_alive_event.h>

#include "keymap/knob.h"
#include "keymap/knobevent.h"

LOG_MODULE_REGISTER(knob, LOG_LEVEL_INF);

#define KNOB_NODE DT_NODELABEL(knob_qdec)

/* 累计卡点，可正可负、无界；角度与圈内位置由它归一化得到 */
static int32_t total_detents;

/*
 * 打印格式与按键日志并列（共用 RTT buffer 0）：
 *   [旋钮] 顺时针 +1 卡点 | 累计 13 | 本周 13/20 | 角度 234°
 * 「本周」= 当前一圈内的卡点位置（0~19），角度 = 位置 × 18°。
 */
static void knob_cb(struct input_event *evt, void *user_data)
{
	int32_t delta;
	int32_t magnitude;
	uint32_t position;
	uint32_t angle;

	ARG_UNUSED(user_data);

	if (evt->type != INPUT_EV_REL || !evt->sync) {
		return;
	}

	delta = evt->value;
	if (delta == 0) {
		return;
	}

	magnitude = (delta > 0) ? delta : -delta;
	total_detents += delta;

	position = ((total_detents % KNOB_DETENTS_PER_REV) + KNOB_DETENTS_PER_REV)
		   % KNOB_DETENTS_PER_REV;
	angle = position * KNOB_DEG_PER_DETENT;

	LOG_RAW("[旋钮] %s %c%d 卡点 | 累计 %d | 本周 %u/%u | 角度 %u°\n",
		delta > 0 ? "顺时针" : "逆时针",
		delta > 0 ? '+' : '-',
		(int)magnitude,
		(int)total_detents,
		position,
		KNOB_DETENTS_PER_REV,
		angle);

	/* 旋转同样算“活动”：重置 CAF power manager 的空闲倒计时 */
	keep_alive();

	/* 通知键盘核心（HID 滚轮）；输入线程里只做无阻塞的事件提交 */
	(void)knobevent_publish((int16_t)delta);
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(KNOB_NODE), knob_cb, NULL);

int knob_init(void)
{
	const struct device *qdec = DEVICE_DT_GET(KNOB_NODE);

	if (!device_is_ready(qdec)) {
		LOG_ERR("%s not ready", qdec->name);
		return -ENODEV;
	}

	LOG_INF("knob %s: %d detents/rev, %d steps/rev, %d deg/detent",
		qdec->name, KNOB_DETENTS_PER_REV, KNOB_STEPS_PER_REV,
		KNOB_DEG_PER_DETENT);

	return 0;
}
