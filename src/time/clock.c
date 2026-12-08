/*
 * clock 实现：Unix 毫秒基准 + k_uptime_get() 增量，NVS 持久化。
 *
 * 为什么不用 Zephyr 的 POSIX time / RTC 驱动：
 *   - nRF52840 没有 RTC 外设可跨断电保持；时间最终还是要落 NVS；
 *   - 只需要“秒级走时 + 日历换算 + 星期”，自带的公历换算（Howard Hinnant
 *     civil_from_days / days_from_civil）不到 40 行，避免额外依赖 rtc 子系统。
 *
 * 时区：CTS 规范里 Current Time 就是服务器所在地的本地时间，主机写什么我们
 * 显示什么，因此 CLOCK_TZ_OFFSET_SEC 默认 0。若实测主机写入的是 UTC（显示
 * 比本地慢 8 小时），把它改成 8 * 3600 即可，其它代码不用动。
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include "time/clock.h"

LOG_MODULE_REGISTER(clock, LOG_LEVEL_INF);

/* 见文件头：默认按 CTS 规范把写进来的时间当作本地时间 */
#define CLOCK_TZ_OFFSET_SEC	0

#define CLOCK_SEC_PER_DAY		86400LL
#define CLOCK_MS_PER_DAY		(CLOCK_SEC_PER_DAY * 1000LL)

/* 有效时间窗口：2024-01-01 ~ 2099-12-31，挡掉 NVS 里的垃圾数据 */
#define CLOCK_MIN_WALL_MS	1704067200000LL
#define CLOCK_MAX_WALL_MS	4102444799000LL

/* 周期落盘间隔；校时后的防抖延迟 */
#define CLOCK_SAVE_PERIOD_MS	(10 * 60 * 1000)
#define CLOCK_SAVE_DELAY_MS	2000

static int64_t base_wall_ms;		/* 基准墙上时间（毫秒） */
static int64_t base_uptime_ms;		/* 设置基准时的 k_uptime_get() */
static bool clock_valid;

static struct k_work_delayable save_work;

static void save_work_handler(struct k_work *work);

/*
 * 公历 <-> 天数换算（Howard Hinnant 算法），day 0 = 1970-01-01。
 * 算法对负数年份同样成立，这里只用到 1970 以后。
 */
static int64_t days_from_civil(int y, unsigned int m, unsigned int d)
{
	int64_t era;
	unsigned int yoe;
	unsigned int doy;
	unsigned int doe;

	y -= (m <= 2);
	era = (y >= 0 ? y : y - 399) / 400;
	yoe = (unsigned int)(y - era * 400);
	doy = (153u * (m > 2 ? m - 3 : m + 9) + 2u) / 5u + d - 1u;
	doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;

	return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int *year, int *month, int *day)
{
	int64_t era;
	unsigned int doe;
	unsigned int yoe;
	int64_t y;
	unsigned int doy;
	unsigned int mp;
	unsigned int d;
	unsigned int m;

	z += 719468;
	era = (z >= 0 ? z : z - 146096) / 146097;
	doe = (unsigned int)(z - era * 146097);
	yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
	y = (int64_t)yoe + era * 400;
	doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
	mp = (5u * doy + 2u) / 153u;
	d = doy - (153u * mp + 2u) / 5u + 1u;
	m = (mp < 10u) ? mp + 3u : mp - 9u;

	*year = (int)(y + (m <= 2));
	*month = (int)m;
	*day = (int)d;
}

static int64_t wall_ms_to_local(int64_t wall_ms)
{
	return wall_ms + (int64_t)CLOCK_TZ_OFFSET_SEC * 1000LL;
}

static bool wall_ms_in_range(int64_t wall_ms)
{
	return wall_ms >= CLOCK_MIN_WALL_MS && wall_ms <= CLOCK_MAX_WALL_MS;
}

bool clock_is_valid(void)
{
	return clock_valid;
}

int64_t clock_wall_ms(void)
{
	if (!clock_valid) {
		return 0;
	}

	/* 只返回存储值；时区偏移只在显示/日历换算时叠加，避免落盘两次 */
	return base_wall_ms + (k_uptime_get() - base_uptime_ms);
}

bool clock_get_time(struct clock_time *out)
{
	int64_t local_ms;
	int64_t days;
	int64_t rem;
	int64_t tod;

	if (out == NULL || !clock_valid) {
		return false;
	}

	local_ms = wall_ms_to_local(clock_wall_ms());
	days = local_ms / CLOCK_MS_PER_DAY;
	rem = local_ms % CLOCK_MS_PER_DAY;
	tod = rem / 1000;

	civil_from_days(days, &out->year, &out->month, &out->day);
	out->hour = (int)(tod / 3600);
	out->minute = (int)(tod % 3600 / 60);
	out->second = (int)(tod % 60);

	/* 1970-01-01 是周四；0=周日 时 (days + 4) % 7 落在周四 */
	out->weekday = (int)((days + 4) % 7);

	return true;
}

int clock_set_fields(int year, int month, int day,
		     int hour, int minute, int second)
{
	int64_t wall_ms;

	if (year < 2024 || year > 2099 ||
	    month < 1 || month > 12 ||
	    day < 1 || day > 31 ||
	    hour < 0 || hour > 23 ||
	    minute < 0 || minute > 59 ||
	    second < 0 || second > 60) {
		return -EINVAL;
	}

	/*
	 * 往返换算，挡掉 2 月 30 日这类“字段合法但日期不存在”的组合：
	 * days_from_civil() 会把 2 月 30 日滚到 3 月 1 日，换算回来对不上。
	 */
	wall_ms = days_from_civil(year, (unsigned int)month, (unsigned int)day) *
		  CLOCK_SEC_PER_DAY * 1000LL +
		  ((int64_t)hour * 3600 + minute * 60 + second) * 1000LL;

	{
		int chk_year;
		int chk_month;
		int chk_day;

		civil_from_days(wall_ms / CLOCK_MS_PER_DAY, &chk_year, &chk_month,
				&chk_day);

		if (chk_year != year || chk_month != month || chk_day != day) {
			return -EINVAL;
		}
	}

	clock_set_wall_ms(wall_ms);

	return 0;
}

void clock_set_wall_ms(int64_t wall_ms)
{
	bool first = !clock_valid;
	int64_t delta;

	if (!wall_ms_in_range(wall_ms)) {
		LOG_WRN("[时钟] 校时值超出有效范围，忽略: %lld",
			(long long)wall_ms);
		return;
	}

	delta = first ? 0 : wall_ms - clock_wall_ms();

	base_wall_ms = wall_ms;
	base_uptime_ms = k_uptime_get();
	clock_valid = true;

	LOG_INF("[时钟] 校时: %lld ms（变化 %lld ms）",
		(long long)wall_ms, (long long)delta);

	/*
	 * 主机可能在一次连接里连续写几次（例如连上后自动同步）。
	 * 变化不到 1 s 视为同一次校时，不重复落盘。
	 */
	if (first || delta > 1000 || delta < -1000) {
		clock_request_save();
	}
}

void clock_request_save(void)
{
	if (!clock_valid) {
		return;
	}

	(void)k_work_reschedule(&save_work, K_MSEC(CLOCK_SAVE_DELAY_MS));
}

static void save_work_handler(struct k_work *work)
{
	int64_t wall_ms = clock_wall_ms();
	int err;

	ARG_UNUSED(work);

	if (wall_ms == 0) {
		return;
	}

	err = settings_save_one("clock/wall_ms", &wall_ms, sizeof(wall_ms));
	if (err != 0) {
		LOG_WRN("[时钟] 保存失败: %d", err);
	} else {
		LOG_DBG("[时钟] 已保存: %lld ms", (long long)wall_ms);
	}

	(void)k_work_reschedule(&save_work, K_MSEC(CLOCK_SAVE_PERIOD_MS));
}

static int clock_settings_set(const char *name, size_t len,
			      settings_read_cb read_cb, void *cb_arg)
{
	const char *next;
	int64_t wall_ms;
	int rc;

	if (!settings_name_steq(name, "wall_ms", &next) || next != NULL) {
		return -ENOENT;
	}

	if (len != sizeof(wall_ms)) {
		return -EINVAL;
	}

	rc = read_cb(cb_arg, &wall_ms, sizeof(wall_ms));
	if (rc < 0) {
		return rc;
	}

	if (!wall_ms_in_range(wall_ms)) {
		LOG_WRN("[时钟] NVS 中的时间无效，忽略: %lld",
			(long long)wall_ms);
		return 0;
	}

	base_wall_ms = wall_ms;
	base_uptime_ms = k_uptime_get();
	clock_valid = true;

	LOG_INF("[时钟] 从 NVS 恢复时间: %lld ms", (long long)wall_ms);

	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(clock, "clock", NULL, clock_settings_set,
			       NULL, NULL);

void clock_init(void)
{
	int err;

	k_work_init_delayable(&save_work, save_work_handler);

	/*
	 * settings_subsys_init() 是幂等的；ble_hid_init() 稍后还会调用
	 * settings_load()，那时会再次命中本模块的 handler，写入同样的值。
	 */
	err = settings_subsys_init();
	if (err != 0) {
		LOG_WRN("[时钟] settings 初始化失败: %d，时间无法掉电保存", err);
		return;
	}

	err = settings_load_subtree("clock");
	if (err != 0) {
		LOG_WRN("[时钟] 读取 NVS 失败: %d", err);
	}

	if (!clock_valid) {
		LOG_INF("[时钟] 尚未校时，等待 BLE CTS 写入时间");
		return;
	}

	(void)k_work_reschedule(&save_work, K_MSEC(CLOCK_SAVE_PERIOD_MS));
}
