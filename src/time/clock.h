/*
 * clock：软件实时时钟（RTC）。
 *
 * 时间来源只有 BLE CTS（Current Time Service）校时，掉电靠 NVS 保存：
 *   - 内部保存“墙上时间”（wall clock）：一个 Unix 毫秒基准 + k_uptime_get()
 *     的增量，睡眠期间 uptime 继续走，因此低功耗不影响走时；
 *   - CTS 的 Current Time 按规范就是“本地时间”，这里原样保存、原样显示，
 *     不再叠加时区偏移（见 clock.c 的 CLOCK_TZ_OFFSET_SEC）；
 *   - 每 10 分钟写一次 NVS；收到校时后延迟 2 s 再写，避免主机连续写入时
 *     反复擦写 Flash。
 *
 * 未校时（首次上电、NVS 空白）时 clock_is_valid() 为 false，屏幕显示占位符。
 */

#ifndef TIME_CLOCK_H_
#define TIME_CLOCK_H_

#include <stdbool.h>
#include <stdint.h>

struct clock_time {
	int year;	/* 2000~2099 */
	int month;	/* 1~12 */
	int day;	/* 1~31 */
	int hour;	/* 0~23 */
	int minute;	/* 0~59 */
	int second;	/* 0~59 */
	int weekday;	/* 0=周日, 1=周一 ... 6=周六 */
};

/* 初始化并尝试从 NVS 恢复；失败只降级（时钟无效），不阻塞启动 */
void clock_init(void);

/* 是否已经校过时（有效时间才会显示） */
bool clock_is_valid(void);

/* 设置墙上时间：毫秒，自 1970-01-01 起算（按“本地时间”编码） */
void clock_set_wall_ms(int64_t wall_ms);

/* 按日历字段设置；字段越界返回 -EINVAL */
int clock_set_fields(int year, int month, int day,
		     int hour, int minute, int second);

/* 当前墙上时间（毫秒）；未校时返回 0 */
int64_t clock_wall_ms(void);

/* 取当前日历时间；未校时返回 false */
bool clock_get_time(struct clock_time *out);

/* 立即（防抖后）写一次 NVS */
void clock_request_save(void);

#endif /* TIME_CLOCK_H_ */
