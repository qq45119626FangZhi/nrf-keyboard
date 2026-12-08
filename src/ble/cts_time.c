/*
 * cts_time 实现：CTS 回调 -> clock 模块。
 *
 * 只在本文件里依赖 <zephyr/bluetooth/services/cts.h>，clock 与显示模块
 * 不需要知道蓝牙的存在；CONFIG_BT_CTS=n 时整个文件退化为空实现。
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "ble/cts_time.h"
#include "time/clock.h"

LOG_MODULE_REGISTER(cts_time, LOG_LEVEL_INF);

#if IS_ENABLED(CONFIG_BT_CTS)

#include <zephyr/bluetooth/services/cts.h>

static bool ready;

static int cts_fill_current_time(struct bt_cts_time_format *cts_time)
{
	struct clock_time now;

	if (!clock_get_time(&now)) {
		/* 未校时：返回错误，主机读到的就是 ATT 错误而不是假时间 */
		return -ENODATA;
	}

	cts_time->year = (uint16_t)now.year;
	cts_time->mon = (uint8_t)now.month;
	cts_time->mday = (uint8_t)now.day;
	cts_time->hours = (uint8_t)now.hour;
	cts_time->min = (uint8_t)now.minute;
	cts_time->sec = (uint8_t)now.second;
	/* CTS：1=周一 ... 7=周日；clock：0=周日 ... 6=周六 */
	cts_time->wday = (uint8_t)(now.weekday == 0 ? 7 : now.weekday);
	cts_time->fractions256 = 0;
	cts_time->reason = BT_CTS_UPDATE_REASON_EXTERNAL_REF;

	return 0;
}

static int cts_time_write(struct bt_cts_time_format *cts_time)
{
	int err;

	LOG_INF("[CTS] 主机校时: %04u-%02u-%02u %02u:%02u:%02u wday=%u",
		cts_time->year, cts_time->mon, cts_time->mday,
		cts_time->hours, cts_time->min, cts_time->sec,
		cts_time->wday);

	err = clock_set_fields(cts_time->year, cts_time->mon, cts_time->mday,
			       cts_time->hours, cts_time->min, cts_time->sec);
	if (err != 0) {
		LOG_WRN("[CTS] 时间字段非法，忽略（err=%d）", err);
	}

	return err;
}

static void cts_notification_changed(bool enabled)
{
	LOG_INF("[CTS] 时间通知 %s", enabled ? "已开启" : "已关闭");
}

static const struct bt_cts_cb cts_cb = {
	.notification_changed = cts_notification_changed,
	.cts_time_write = cts_time_write,
	.fill_current_cts_time = cts_fill_current_time,
};

int cts_time_init(void)
{
	int err = bt_cts_init(&cts_cb);

	if (err != 0) {
		LOG_ERR("[CTS] 初始化失败: %d", err);
		return err;
	}

	ready = true;
	LOG_INF("[CTS] Current Time Service 已就绪（主机可写入时间校时）");

	return 0;
}

bool cts_time_is_ready(void)
{
	return ready;
}

#else /* !CONFIG_BT_CTS */

int cts_time_init(void)
{
	LOG_WRN("[CTS] 未启用 CONFIG_BT_CTS，无法通过 BLE 校时");
	return -ENOTSUP;
}

bool cts_time_is_ready(void)
{
	return false;
}

#endif /* CONFIG_BT_CTS */
