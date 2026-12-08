/*
 * display_ui 实现：绘制帧缓冲 + 1 Hz 刷新 + 低功耗息屏。
 *
 * 面板是 ST7789V（320×172 可见区，RGB565）。这里仍然用 1 bit/像素的
 * 帧缓冲（省 RAM），由 st7789_flush() 逐行展开成 16 位色再发出去。
 *
 * 所有 I/O（SPI 整帧、上电/断电延时）都在 display 专用工作队列里做，
 * 事件处理函数只改状态和重排工作项，避免阻塞 CAF 事件线程。
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <app_event_manager.h>
#include <caf/events/power_event.h>

#define MODULE display_ui
#include <caf/events/module_state_event.h>

#include "battery/battery_event.h"
#include "ble/ble_hid.h"
#include "display/display_ui.h"
#include "display/font.h"
#include "display/st7789.h"
#include "time/clock.h"

LOG_MODULE_REGISTER(MODULE, LOG_LEVEL_INF);

/* 刷新周期：要显示秒，1 Hz */
#define REFRESH_PERIOD_MS	1000

/* 上电整屏点白 400 ms：面板/SPI/背光任一路有问题都看得出来 */
#define BOOT_TEST_MS		400

/* 启动后延时自检日志：RTT 晚连时早期日志已被 DROP，用这条兜底 */
#define STATUS_LOG_DELAY_MS	8000

/* 电量未知（还没收到 battery_level_event）用这个哨兵值 */
#define BATTERY_PERCENT_UNKNOWN	0xFF

/*
 * 版面坐标（320x172 横屏），全部内容贴顶，y >= 40 留白：
 *
 *   第 1 行 y=3~16 ：2026-10-27 TUE        [ ▭ 100 ▭ ] ⚡  ᛒ
 *                    └── 日期 + 星期 ──┘   └─ 电量 ─┘    └ 蓝牙（仅连接时）
 *   第 2 行 y=21~34：14:30:05                      ← 与第 1 行间隔 4 px
 *
 * 电量/蓝牙都在第一行、并排靠右；电量不显示 %，数字画在方框里面。
 * 左右各留 12 px 安全边：模组玻璃四周被边框压住几像素，贴边会显示不全。
 */
#define CONTENT_X		12	/* 内容左边界（两行共用） */
#define CONTENT_RIGHT		308	/* 内容右边界（最后一个像素是 307） */
#define TEXT_SCALE		2	/* 字高 14 px，步进 12 px */
#define LINE1_Y			3	/* 第 1 行文字 y=3~16 */
#define LINE_GAP		4	/* 两行文字之间的空白像素 */
#define LINE2_Y			(LINE1_Y + 14 + LINE_GAP)	/* = 21 */

/* 颜色（RGB565）：帧缓冲仍是 1bpp，颜色由驱动按坐标叠加 */
#define COLOR_WHITE		0xFFFF
#define COLOR_GREEN		0x07E0	/* 满电 / 蓝牙已连接 */
#define COLOR_RED		0xF800	/* 电量低于 20% */

/* 蓝牙标志 9x13，贴右边界，与日期同一行 */
#define BT_ICON_W		9
#define BT_ICON_H		13
#define BT_ICON_X		(CONTENT_RIGHT - BT_ICON_W)	/* 299 */

/* 充电闪电 7x8，放在电量框和蓝牙标志之间 */
#define BOLT_W			7
#define BOLT_X			(BT_ICON_X - 6 - BOLT_W)	/* 286 */
#define BOLT_Y			6

/*
 * 电量方框 30x14，数字用 1 倍字（7 px 高）画在框内居中：
 * 框内可用 28x12，数字 100 占 17 px 宽，上下左右都留 2~5 px，不贴边。
 */
#define BATTERY_SCALE		1
#define BATTERY_BODY_W		30
#define BATTERY_BODY_H		14
#define BATTERY_BODY_Y		3	/* 与日期行 3~16 对齐 */
#define BATTERY_TEXT_Y		6	/* 7 px 高的数字在框内垂直居中 */
#define BATTERY_NUB_X		(BOLT_X - 6 - 3)		/* 277 */
#define BATTERY_BODY_X		(BATTERY_NUB_X - 2 - BATTERY_BODY_W)	/* 245 */

/* 电量叠加区：框 + 触点 + 闪电整体上色（数字也在里面） */
#define BATTERY_ZONE_X		BATTERY_BODY_X
#define BATTERY_ZONE_Y		BATTERY_BODY_Y
#define BATTERY_ZONE_W		((BOLT_X + BOLT_W) - BATTERY_BODY_X)	/* 62 */
#define BATTERY_ZONE_H		BATTERY_BODY_H

/* 蓝牙叠加区：只覆盖那 9x13 个像素 */
#define BT_ZONE_X		BT_ICON_X
#define BT_ZONE_Y		LINE1_Y
#define BT_ZONE_W		BT_ICON_W
#define BT_ZONE_H		BT_ICON_H

static const char *const weekday_names[7] = {
	"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT",
};

/* 蓝牙标志（rune ᛒ）：13 行 × 9 列，'#' = 点亮 */
static const char *const bt_art[] = {
	"....#....",
	"....##...",
	"....#.#..",
	"#...#..#.",
	".#..#.#..",
	"..#.#....",
	"...#.....",
	"..#.#....",
	".#..#.#..",
	"#...#..#.",
	"....#.#..",
	"....##...",
	"....#....",
};

/* 充电闪电图标：8 行 × 7 列，'#' = 点亮 */
static const char *const bolt_art[] = {
	"..####.",
	"...##..",
	"..##...",
	".##....",
	"######.",
	"...##..",
	"..##...",
	".##....",
};

static uint8_t fb[ST7789_FB_SIZE];
/* 上一次已经发到面板的内容：一样就不重发，省掉每秒 110 KB 的 SPI */
static uint8_t fb_sent[ST7789_FB_SIZE];
static bool fb_sent_valid;

static uint8_t battery_percent = BATTERY_PERCENT_UNKNOWN;
static enum battery_state battery_state = BATTERY_STATE_UNKNOWN;

/* 电量区当前的颜色（颜色不在 1bpp 帧缓冲里，变化时要强制重发） */
static uint16_t battery_zone_color = COLOR_WHITE;

static bool display_ready;
static bool want_on = true;	/* 目标状态：低功耗时置 false */
static bool panel_on;		/* 面板当前是否已上电 */
static bool boot_test = true;	/* 上电第一帧点白自检 */
static bool flush_error_logged;
static int last_flush_err;
static int init_err;

K_THREAD_STACK_DEFINE(display_wq_stack, 1536);
static struct k_work_q display_wq;

static void refresh_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(refresh_work, refresh_work_handler);

static void status_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(status_work, status_work_handler);

/* ---------------- 绘图基础 ---------------- */

static void fb_pixel(int x, int y)
{
	if (x < 0 || x >= ST7789_WIDTH || y < 0 || y >= ST7789_HEIGHT) {
		return;
	}

	fb[(y / 8) * ST7789_WIDTH + x] |= (uint8_t)BIT(y % 8);
}

static void fb_fill_rect(int x, int y, int w, int h)
{
	for (int j = 0; j < h; j++) {
		for (int i = 0; i < w; i++) {
			fb_pixel(x + i, y + j);
		}
	}
}

static void fb_rect_outline(int x, int y, int w, int h)
{
	for (int i = 0; i < w; i++) {
		fb_pixel(x + i, y);
		fb_pixel(x + i, y + h - 1);
	}

	for (int j = 0; j < h; j++) {
		fb_pixel(x, y + j);
		fb_pixel(x + w - 1, y + j);
	}
}

static void draw_char(int x, int y, char c, int scale)
{
	const uint8_t *glyph = font5x7_get(c);

	if (glyph == NULL) {
		/* 未收录的字符按空格处理，保持字距 */
		return;
	}

	for (int col = 0; col < FONT_GLYPH_WIDTH; col++) {
		for (int row = 0; row < FONT_GLYPH_HEIGHT; row++) {
			if ((glyph[col] & BIT(row)) == 0) {
				continue;
			}

			fb_fill_rect(x + col * scale, y + row * scale,
				     scale, scale);
		}
	}
}

static void draw_text(int x, int y, const char *text, int scale)
{
	for (const char *p = text; *p != '\0'; p++) {
		draw_char(x, y, *p, scale);
		x += FONT_ADVANCE * scale;
	}
}

static int text_width(const char *text, int scale)
{
	return (int)strlen(text) * FONT_ADVANCE * scale - scale;
}

static void draw_charging_bolt(int x, int y, int scale)
{
	for (size_t row = 0; row < ARRAY_SIZE(bolt_art); row++) {
		const char *line = bolt_art[row];

		for (int col = 0; line[col] != '\0'; col++) {
			if (line[col] == '#') {
				fb_fill_rect(x + col * scale, y + (int)row * scale,
					     scale, scale);
			}
		}
	}
}

/* 电量方框：1 px 外壳 + 正极触点，数字由调用者在框内居中绘制 */
static void draw_battery_body(void)
{
	fb_rect_outline(BATTERY_BODY_X, BATTERY_BODY_Y,
			BATTERY_BODY_W, BATTERY_BODY_H);

	fb_fill_rect(BATTERY_NUB_X, BATTERY_BODY_Y + (BATTERY_BODY_H - 8) / 2,
		     3, 8);
}

/* 蓝牙标志：1 倍像素，9×13 */
static void draw_bluetooth(int x, int y)
{
	for (size_t row = 0; row < ARRAY_SIZE(bt_art); row++) {
		const char *line = bt_art[row];

		for (int col = 0; line[col] != '\0'; col++) {
			if (line[col] == '#') {
				fb_pixel(x + col, y + (int)row);
			}
		}
	}
}

/* ---------------- 画面 ---------------- */

static void render(void)
{
	struct clock_time now;
	char date_text[24];
	char time_text[12];
	char percent_text[8];
	int percent;
	bool charging;
	uint16_t want_color;

	memset(fb, 0, sizeof(fb));

	if (clock_get_time(&now)) {
		/* 第 1 行：年月日 + 星期；第 2 行：时分秒 */
		snprintf(date_text, sizeof(date_text), "%04d-%02d-%02d %s",
			 now.year, now.month, now.day,
			 weekday_names[now.weekday % 7]);
		snprintf(time_text, sizeof(time_text), "%02d:%02d:%02d",
			 now.hour, now.minute, now.second);
	} else {
		/* 还没被 BLE CTS 校时：明确显示占位符，而不是假时间 */
		snprintf(date_text, sizeof(date_text), "TIME NOT SET");
		snprintf(time_text, sizeof(time_text), "--:--:--");
	}

	draw_text(CONTENT_X, LINE1_Y, date_text, TEXT_SCALE);
	draw_text(CONTENT_X, LINE2_Y, time_text, TEXT_SCALE);

	charging = (battery_state == BATTERY_STATE_CHARGING ||
		    battery_state == BATTERY_STATE_FULL);

	/* 电量：不显示 %，数字画在方框里居中 */
	if (battery_percent <= 100) {
		percent = battery_percent;
		snprintf(percent_text, sizeof(percent_text), "%d", percent);
	} else {
		percent = 0;
		snprintf(percent_text, sizeof(percent_text), "--");
	}

	draw_battery_body();
	draw_text(BATTERY_BODY_X +
		  (BATTERY_BODY_W - text_width(percent_text, BATTERY_SCALE)) / 2,
		  BATTERY_TEXT_Y, percent_text, BATTERY_SCALE);

	if (charging) {
		draw_charging_bolt(BOLT_X, BOLT_Y, 1);
	}

	/* 蓝牙已连上主机：并排画在电量右边，绿色；断开时自动消失 */
	if (ble_hid_is_connected()) {
		draw_bluetooth(BT_ICON_X, LINE1_Y);
	}

	/* 电量颜色：满电绿 / 低于 20% 红 / 其余白（未知也是白） */
	if (battery_percent > 100) {
		want_color = COLOR_WHITE;
	} else if (battery_percent >= 100) {
		want_color = COLOR_GREEN;
	} else if (battery_percent < 20) {
		want_color = COLOR_RED;
	} else {
		want_color = COLOR_WHITE;
	}

	if (want_color != battery_zone_color) {
		battery_zone_color = want_color;
		st7789_set_color_zone(0, BATTERY_ZONE_X, BATTERY_ZONE_Y,
				      BATTERY_ZONE_W, BATTERY_ZONE_H,
				      battery_zone_color);

		/* 颜色不参与 memcmp 比对，必须强制重发一帧 */
		fb_sent_valid = false;
	}
}

/*
 * 只把"变了的那几行"发给面板。
 *
 * 帧缓冲是 8 行一个 band，逐 band 和上次发出去的内容比；秒每跳一次只有
 * 第 2 行（y=21~34，落在 band 2/3/4）变化，于是单次传输从整屏 110 KB
 * 降到约 15 KB（≈15 ms），不会有整屏重绘的闪烁。
 */
static int flush_if_changed(void)
{
	int first_band = -1;
	int last_band = -1;
	int err;

	for (int band = 0; band < ST7789_BANDS; band++) {
		size_t off = (size_t)band * ST7789_WIDTH;

		if (fb_sent_valid &&
		    memcmp(fb + off, fb_sent + off, ST7789_WIDTH) == 0) {
			continue;
		}

		if (first_band < 0) {
			first_band = band;
		}

		last_band = band;
	}

	if (first_band < 0) {
		return 0;	/* 画面没变，一个字节都不用发 */
	}

	err = st7789_flush_area(fb, (uint16_t)(first_band * 8),
				(uint16_t)MIN(last_band * 8 + 7,
					      ST7789_HEIGHT - 1));
	if (err != 0) {
		return err;
	}

	memcpy(fb_sent, fb, sizeof(fb));
	fb_sent_valid = true;

	return 0;
}

/* ---------------- 刷新 / 息屏 ---------------- */

static void refresh_work_handler(struct k_work *work)
{
	int err;

	ARG_UNUSED(work);

	if (!display_ready) {
		return;
	}

	/*
	 * 息屏：power_down 处理函数只把 want_on 置 false 并重排本工作项，
	 * 真正的 SLPIN 操作在这里做，保证不会和上一帧的 SPI 传输并发。
	 */
	if (!want_on) {
		if (panel_on) {
			st7789_sleep();
			panel_on = false;
			LOG_INF("[屏幕] 已息屏（SLPIN）");
		}

		return;	/* 不再排下一次，等 wake_up_event 重新调度 */
	}

	if (!panel_on) {
		err = st7789_wake();
		if (err != 0) {
			LOG_WRN("[屏幕] 唤醒面板失败: %d", err);
		}

		panel_on = true;
		/* 唤醒后无条件重画一帧，不依赖 SLPIN 期间 GRAM 是否保住 */
		fb_sent_valid = false;
	}

	if (boot_test) {
		boot_test = false;

		/* 整屏点白：能亮就说明 SPI + DC/CS + 背光 + 初始化都通了 */
		err = st7789_fill(0xFFFF);
		if (err != 0) {
			last_flush_err = err;
			LOG_ERR("[屏幕] 自检帧写入失败: %d", err);
		} else {
			LOG_INF("[屏幕] 上电自检：整屏点亮 %d ms", BOOT_TEST_MS);
		}

		k_msleep(BOOT_TEST_MS);
	}

	render();

	err = flush_if_changed();
	if (err != 0) {
		last_flush_err = err;
		if (!flush_error_logged) {
			flush_error_logged = true;
			LOG_ERR("[屏幕] 刷新失败: %d", err);
		}
	}

	/*
	 * 只在仍然需要点亮时排下一帧：如果息屏请求刚好在本次刷新的
	 * 过程中到达，不再等 1 s 才熄灭。
	 */
	if (want_on) {
		(void)k_work_reschedule_for_queue(&display_wq, &refresh_work,
						  K_MSEC(REFRESH_PERIOD_MS));
	}
}

static void status_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_INF("[屏幕] 自检: ready=%d init_err=%d panel_on=%d backlight=%d "
		"flush_err=%d time_valid=%d battery=%s",
		display_ready, init_err, panel_on, st7789_backlight_is_on(),
		last_flush_err, clock_is_valid(),
		(battery_percent <= 100) ? "有" : "无");
}

static bool app_event_handler(const struct app_event_header *aeh)
{
	if (is_power_down_event(aeh)) {
		const struct power_down_event *event = cast_power_down_event(aeh);

		/* error = true 表示本次挂起失败，系统仍在运行，不熄屏 */
		if (!event->error && display_ready && want_on) {
			want_on = false;
			(void)k_work_reschedule_for_queue(&display_wq,
							  &refresh_work,
							  K_NO_WAIT);
			LOG_INF("[屏幕] 进入低功耗：息屏");
		}

		return false;
	}

	if (is_wake_up_event(aeh)) {
		if (display_ready && !want_on) {
			want_on = true;
			(void)k_work_reschedule_for_queue(&display_wq,
							  &refresh_work,
							  K_NO_WAIT);
			LOG_INF("[屏幕] 退出低功耗：点亮屏幕");
		}

		return false;
	}

	if (is_battery_level_event(aeh)) {
		const struct battery_level_event *event =
			cast_battery_level_event(aeh);

		battery_percent = event->percent;
		return false;
	}

	if (is_battery_state_event(aeh)) {
		const struct battery_state_event *event =
			cast_battery_state_event(aeh);

		battery_state = event->state;
		return false;
	}

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, power_down_event);
APP_EVENT_SUBSCRIBE(MODULE, wake_up_event);
APP_EVENT_SUBSCRIBE(MODULE, battery_level_event);
APP_EVENT_SUBSCRIBE(MODULE, battery_state_event);

int display_ui_init(void)
{
	int err;

	k_work_queue_start(&display_wq, display_wq_stack,
			   K_THREAD_STACK_SIZEOF(display_wq_stack),
			   K_PRIO_PREEMPT(7), NULL);

	/*
	 * RTT 通常在上电后才连上，早期日志会被 DROP；8 s 后补一条状态。
	 * 这条在初始化之前就排上，初始化失败也能看到 ready=0 和 init_err。
	 */
	(void)k_work_reschedule_for_queue(&display_wq, &status_work,
					  K_MSEC(STATUS_LOG_DELAY_MS));

	err = st7789_init();
	if (err != 0) {
		init_err = err;
		LOG_WRN("[屏幕] 初始化失败: %d，屏幕不可用（其它功能不受影响）",
			err);
		return err;
	}

	display_ready = true;
	panel_on = true;
	want_on = true;

	/* 颜色叠加区：0 = 电量（默认白，render() 按电量改色），1 = 蓝牙（绿） */
	st7789_set_color_zone(0, BATTERY_ZONE_X, BATTERY_ZONE_Y,
			      BATTERY_ZONE_W, BATTERY_ZONE_H, battery_zone_color);
	st7789_set_color_zone(1, BT_ZONE_X, BT_ZONE_Y,
			      BT_ZONE_W, BT_ZONE_H, COLOR_GREEN);

	(void)k_work_reschedule_for_queue(&display_wq, &refresh_work,
					  K_NO_WAIT);

	LOG_INF("[屏幕] display_ui_init 完成（1 Hz 刷新，息屏跟随 CAF 低功耗）");

	return 0;
}

bool display_ui_is_ready(void)
{
	return display_ready;
}
