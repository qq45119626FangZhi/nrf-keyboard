/*
 * led_effect：RGB 背光灯效输出（由 keyboard_core 的长按事件驱动）。
 *
 * 行为（2026-10-27 按用户要求调整）：
 *   - 上电不点灯；
 *   - “-” 长按（>= 800 ms）→ 整条 17 颗暖白；再长按关闭；
 *   - “*” 长按（>= 800 ms）→ 逐排配色：ROW1 白 / ROW2 红 / ROW3 蓝 /
 *     ROW4 绿 / ROW5 紫；再长按关闭；
 *   - “/” 长按（>= 800 ms）→ 跑马灯：1→17→1 往返流动，每颗灯有自己的颜色
 *     （17 色彩虹），相邻两颗间隔 200 ms、每颗亮 500 ms（拖尾约 3 颗）；
 *     再长按关闭；
 *   - **上电自检**：开机自动跑一轮跑马灯（约 6.6 s）后熄灭断轨，
 *     不需要按任何键；只有长按 “/” 才会让跑马灯常驻；
 *   - 三种模式互斥：在一种模式时长按另一个键会直接切换到对应模式；
 *   - 进入 CAF 低功耗（power_down_event）时强制熄灭并断轨；
 *     低功耗期间忽略点亮请求；退出低功耗后长按照常生效；
 *   - 本模块不读 key_event：长按/短按语义全部在 keyboard_core 内完成，
 *     短按仍在抬起时补发一次点击，键盘/BLE/USB 通信不受影响。
 *
 * 灯带 I/O（含 ms 级上电/断轨延时）放在独立工作队列，不占用 CAF 事件线程
 * 和系统工作队列。
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <app_event_manager.h>

#define MODULE led_effect
#include <caf/events/module_state_event.h>
#include <caf/events/power_event.h>

#include "leds/led_effect.h"
#include "leds/led_hw.h"
#include "leds/led_toggle_event.h"

LOG_MODULE_REGISTER(MODULE, LOG_LEVEL_INF);

/* 与 DTS chain-length 一致；运行期以 led_hw_count() 为准 */
#define LED_MAX			17

/* 点亮颜色（逻辑值），亮度/Gamma/限流由 led_hw 统一处理 */
#define BACKLIGHT_COLOR		{ .r = 255, .g = 220, .b = 180 }

/* 灯效模式：由 “-” / “*” / “/” 的长按事件切换 */
enum led_mode {
	LED_MODE_OFF = 0,
	LED_MODE_WHITE,		/* 整条暖白（“-” 长按） */
	LED_MODE_ROW_COLORS,	/* 逐排配色（“*” 长按） */
	LED_MODE_MARQUEE,	/* 跑马灯（“/” 长按） */
};

/*
 * 跑马灯参数：
 *   每 MARQUEE_STEP_MS 走一格，每颗灯亮 MARQUEE_HOLD_MS，
 *   HOLD > STEP 时就会形成约 TRAIL 颗的拖尾（默认 500/200 = 3 颗）。
 *   想要“只有一颗灯在跑”，把 HOLD 改成 <= STEP 即可（自动变成 1 颗）。
 */
#define MARQUEE_STEP_MS		200
#define MARQUEE_HOLD_MS		500
#define MARQUEE_TRAIL		((MARQUEE_HOLD_MS + MARQUEE_STEP_MS - 1) / \
				 MARQUEE_STEP_MS)

/*
 * 17 颗灯各自的颜色：色相从 0° 到 339° 均分（彩虹），饱和度和亮度都拉满，
 * 整条灯带一起看是连续的彩虹；跑马灯经过时每颗灯显出自己的颜色。
 * 亮度/限流仍由 led_hw 统一处理，不要在这里再乘系数。
 */
static const struct led_rgb marquee_color[LED_MAX] = {
	{ .r = 255, .g =   0, .b =   0 },	/* 灯  1 */
	{ .r = 255, .g =  90, .b =   0 },	/* 灯  2 */
	{ .r = 255, .g = 180, .b =   0 },	/* 灯  3 */
	{ .r = 240, .g = 255, .b =   0 },	/* 灯  4 */
	{ .r = 150, .g = 255, .b =   0 },	/* 灯  5 */
	{ .r =  60, .g = 255, .b =   0 },	/* 灯  6 */
	{ .r =   0, .g = 255, .b =  30 },	/* 灯  7 */
	{ .r =   0, .g = 255, .b = 120 },	/* 灯  8 */
	{ .r =   0, .g = 255, .b = 210 },	/* 灯  9 */
	{ .r =   0, .g = 210, .b = 255 },	/* 灯 10 */
	{ .r =   0, .g = 120, .b = 255 },	/* 灯 11 */
	{ .r =   0, .g =  30, .b = 255 },	/* 灯 12 */
	{ .r =  60, .g =   0, .b = 255 },	/* 灯 13 */
	{ .r = 150, .g =   0, .b = 255 },	/* 灯 14 */
	{ .r = 240, .g =   0, .b = 255 },	/* 灯 15 */
	{ .r = 255, .g =   0, .b = 180 },	/* 灯 16 */
	{ .r = 255, .g =   0, .b =  90 },	/* 灯 17 */
};

BUILD_ASSERT(ARRAY_SIZE(marquee_color) == LED_MAX,
	     "跑马灯颜色数量必须与灯珠数一致");

/*
 * 逐排配色的灯链分段（来源：网表，见 src/doc/硬件连接.md §5.1）。
 * 端点为“后一位”的链索引：ROW1 0~3、ROW2 4~6、ROW3 7~10、
 * ROW4 11~13、ROW5 14~16。
 */
static const uint8_t row_color_end[] = { 4, 7, 11, 14, 17 };

static const struct led_rgb row_color[] = {
	{ .r = 255, .g = 220, .b = 180 },	/* ROW1 白色（暖白） */
	{ .r = 255, .g = 0,   .b = 0   },	/* ROW2 红色 */
	{ .r = 0,   .g = 0,   .b = 255 },	/* ROW3 蓝色 */
	{ .r = 0,   .g = 255, .b = 0   },	/* ROW4 绿色 */
	{ .r = 160, .g = 0,   .b = 255 },	/* ROW5 紫色 */
};

BUILD_ASSERT(ARRAY_SIZE(row_color_end) == ARRAY_SIZE(row_color),
	     "逐排配色的分段与颜色数量不一致");

/* 点亮期间每秒重发一帧：便于示波器抓 P0.20，也能在灯珠被干扰复位后自愈 */
#define REFRESH_MS		1000

static struct led_rgb pixels[LED_MAX];
static enum led_mode current_mode;

/* 跑马灯状态：当前位置、拖尾里最近点亮的几颗、方向（去程/回程） */
static uint8_t marquee_pos;
static uint8_t marquee_trail[MARQUEE_TRAIL];
static bool marquee_dir_back;
static bool marquee_started;

/*
 * 上电自检：开机自动跑一轮跑马灯（1→17→1）后熄灭。
 * 只有长按 “/” 才会让跑马灯常驻，长按再关。
 */
static bool marquee_one_shot;
static bool marquee_finished;	/* 本轮已经回到 1 号灯，下一拍熄灭 */
static bool led_ready;
static bool frame_logged;
static bool init_attempted;
static bool suspended;
static int init_err;

K_THREAD_STACK_DEFINE(led_wq_stack, 1280);
static struct k_work_q led_wq;

static void update_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(update_work, update_work_handler);

/* 启动 3 s 后再打一次状态：RTT 连接较晚时也能看到初始化结果 */
static void status_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(status_work, status_work_handler);

static size_t effect_count(void)
{
	size_t n = led_hw_count();

	return (n > LED_MAX) ? LED_MAX : n;
}

static void status_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_INF("[LED] 启动自检: attempted=%d ready=%d init_err=%d strip_ok=%d "
		"powered=%d count=%u",
		init_attempted, led_ready, init_err, led_hw_is_ready(),
		led_hw_is_powered(), (unsigned int)led_hw_count());

	if (!led_ready) {
		LOG_ERR("[LED] 灯带初始化失败（错误码 %d），RGB 不可用", init_err);
	}
}

/* 跑马灯回到起点：1 号灯，去程，拖尾清空 */
static void marquee_reset(void)
{
	memset(marquee_trail, 0xFF, sizeof(marquee_trail));
	marquee_trail[0] = 0;
	marquee_pos = 0;
	marquee_dir_back = false;
}

/*
 * 跑马灯前进一格：0 → n-1 再折返到 0，末端不重复点亮。
 * 返回 true 表示这一格刚好回到 1 号灯（往返一轮走完）。
 */
static bool marquee_advance(size_t n)
{
	bool back_to_start = false;

	if (n < 2) {
		marquee_pos = 0;
		back_to_start = true;
	} else if (!marquee_dir_back) {
		if ((size_t)marquee_pos + 1 >= n) {
			marquee_dir_back = true;
			marquee_pos = (uint8_t)(n - 2);	/* 17 号亮完接着 16 号 */
		} else {
			marquee_pos++;
		}
	} else if (marquee_pos == 0) {
		marquee_dir_back = false;
		marquee_pos = 1;
	} else {
		marquee_pos--;

		if (marquee_pos == 0) {
			back_to_start = true;
		}
	}

	if (MARQUEE_TRAIL > 1) {
		memmove(&marquee_trail[1], &marquee_trail[0],
			sizeof(marquee_trail) - 1);
	}

	marquee_trail[0] = marquee_pos;

	return back_to_start;
}

/* 按当前模式填充整条灯链；n 为实际灯珠数（正常为 17） */
static void fill_frame(size_t n)
{
	if (current_mode == LED_MODE_MARQUEE) {
		memset(pixels, 0, sizeof(pixels));

		/* 拖尾里每一颗用自己位置上的颜色，跑过去就是一段彩虹 */
		for (size_t k = 0; k < ARRAY_SIZE(marquee_trail); k++) {
			uint8_t idx = marquee_trail[k];

			if (idx < n) {
				pixels[idx] = marquee_color[idx];
			}
		}

		return;
	}

	if (current_mode == LED_MODE_WHITE) {
		struct led_rgb color = BACKLIGHT_COLOR;

		for (size_t i = 0; i < n; i++) {
			pixels[i] = color;
		}
		return;
	}

	/* LED_MODE_ROW_COLORS */
	size_t start = 0;

	for (size_t r = 0; r < ARRAY_SIZE(row_color); r++) {
		size_t end = MIN((size_t)row_color_end[r], n);

		for (size_t i = start; i < end; i++) {
			pixels[i] = row_color[r];
		}

		start = end;
	}
}

static void update_work_handler(struct k_work *work)
{
	size_t n = effect_count();
	int next_ms = REFRESH_MS;
	int err;

	ARG_UNUSED(work);

	if (current_mode == LED_MODE_OFF) {
		led_hw_power_off();
		return;
	}

	if (!led_hw_is_powered()) {
		err = led_hw_power_on();
		if (err != 0) {
			LOG_WRN("[LED] RGB 上电失败: %d", err);
			return;
		}
	}

	if (current_mode == LED_MODE_MARQUEE) {
		if (!marquee_started) {
			/* 刚切到跑马灯：从 1 号灯开始，不要一上来就跳到 2 号 */
			marquee_started = true;
			marquee_reset();
		} else if (marquee_one_shot && marquee_finished) {
			/* 上电自检：一轮跑完就熄灭，不常驻 */
			LOG_INF("[LED] 上电自检跑马灯结束，熄灭");
			current_mode = LED_MODE_OFF;
			marquee_started = false;
			marquee_one_shot = false;
			led_hw_power_off();
			return;
		} else if (marquee_advance(n)) {
			/* 这一帧是往返的最后一颗（回到 1 号灯），下一拍熄灭 */
			marquee_finished = true;
		}

		next_ms = MARQUEE_STEP_MS;
	}

	fill_frame(n);

	err = led_hw_show(pixels, n);
	if (err != 0) {
		LOG_WRN("[LED] RGB 输出失败: %d", err);
		return;
	}

	if (!frame_logged) {
		frame_logged = true;
		LOG_INF("[LED] 全部背光帧已输出（%u 灯）；若仍不亮，请量 "
			"RGB_VCC_OUT 与 P0.20 波形", (unsigned int)n);
	}

	/*
	 * 静态灯效每秒重发一帧：示波器每次 1 s 都能抓到 P0.20 的 4 MHz 帧，
	 * 灯珠被干扰复位后也能自愈。跑马灯则按 200 ms 的步进走。
	 */
	(void)k_work_reschedule_for_queue(&led_wq, &update_work,
					  K_MSEC(next_ms));
}

static const char *led_mode_str(enum led_mode mode)
{
	switch (mode) {
	case LED_MODE_OFF:
		return "关闭";
	case LED_MODE_WHITE:
		return "整条暖白";
	case LED_MODE_ROW_COLORS:
		return "逐排配色（白/红/蓝/绿/紫）";
	case LED_MODE_MARQUEE:
		return "跑马灯（1→17→1，17 色彩虹）";
	default:
		return "?";
	}
}

static bool app_event_handler(const struct app_event_header *aeh)
{
	if (is_power_down_event(aeh)) {
		const struct power_down_event *event = cast_power_down_event(aeh);

		/* error = true 表示本次挂起失败，系统仍在运行，不熄灯 */
		if (!event->error) {
			suspended = true;

			if (current_mode != LED_MODE_OFF) {
				current_mode = LED_MODE_OFF;
				marquee_started = false;
				marquee_one_shot = false;
				marquee_finished = false;
				LOG_INF("[LED] 进入低功耗：熄灭全部 RGB");

				(void)k_work_reschedule_for_queue(&led_wq,
								  &update_work,
								  K_NO_WAIT);
			} else {
				LOG_DBG("[LED] 进入低功耗（RGB 已关闭）");
			}
		}

		return false;
	}

	if (is_wake_up_event(aeh)) {
		suspended = false;
		LOG_DBG("[LED] 退出低功耗，长按可重新点亮");
		return false;
	}

	if (is_led_toggle_event(aeh)) {
		const struct led_toggle_event *event = cast_led_toggle_event(aeh);
		enum led_mode want;

		switch (event->kind) {
		case LED_TOGGLE_ROW_COLORS:
			want = LED_MODE_ROW_COLORS;
			break;
		case LED_TOGGLE_MARQUEE:
			want = LED_MODE_MARQUEE;
			break;
		case LED_TOGGLE_WHITE:
		default:
			want = LED_MODE_WHITE;
			break;
		}

		LOG_INF("[LED] 切换请求 kind=%d: attempted=%d ready=%d init_err=%d "
			"strip_ok=%d powered=%d count=%u",
			(int)event->kind, init_attempted, led_ready, init_err,
			led_hw_is_ready(), led_hw_is_powered(),
			(unsigned int)led_hw_count());

		/* 低功耗期间不点灯：必须等退出低功耗后再长按 */
		if (suspended) {
			LOG_INF("[LED] 低功耗中，忽略点亮请求");
			return false;
		}

		if (!led_ready) {
			LOG_WRN("[LED] 灯带未初始化成功，无法控制背光");
			return false;
		}

		/*
		 * 同一模式再长按一次 → 关闭；不同模式 → 直接切换。
		 * 例外：上电自检动画还在跑时按 “/”，把它转成常驻而不是关掉。
		 */
		if (marquee_one_shot && want == LED_MODE_MARQUEE) {
			current_mode = LED_MODE_MARQUEE;
		} else {
			current_mode = (current_mode == want) ? LED_MODE_OFF : want;
		}

		/* 用户插手了：取消上电自检的一次性属性，跑马灯恢复常驻语义 */
		marquee_started = false;
		marquee_one_shot = false;
		marquee_finished = false;

		LOG_INF("[LED] 灯效 -> %s（%u 灯）",
			led_mode_str(current_mode),
			(unsigned int)effect_count());

		(void)k_work_reschedule_for_queue(&led_wq, &update_work,
						  K_NO_WAIT);
	}

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, led_toggle_event);
APP_EVENT_SUBSCRIBE(MODULE, power_down_event);
APP_EVENT_SUBSCRIBE(MODULE, wake_up_event);

int led_effect_init(void)
{
	int err;

	init_attempted = true;

	/*
	 * 先启动工作队列：即使灯带初始化失败，启动自检日志也还能打出来；
	 * 否则失败时返回会留下一个不可用的队列。
	 */
	k_work_queue_start(&led_wq, led_wq_stack,
			   K_THREAD_STACK_SIZEOF(led_wq_stack),
			   K_PRIO_PREEMPT(7), NULL);

	(void)k_work_reschedule_for_queue(&led_wq, &status_work, K_MSEC(3000));

	LOG_INF("[LED] led_effect_init 开始");

	err = led_hw_init();
	if (err != 0) {
		init_err = err;
		LOG_ERR("[LED] led_hw_init 失败: %d", err);
		return err;
	}

	led_ready = true;

	/*
	 * 上电自检：整条灯带跑一轮跑马灯（1→17→1），
	 * 33 格 × 200 ms ≈ 6.6 s，跑完自动熄灭并断轨。
	 * 只有长按 “/” 才会让跑马灯常驻，再长按关闭。
	 */
	marquee_one_shot = true;
	marquee_finished = false;
	marquee_started = false;
	current_mode = LED_MODE_MARQUEE;
	(void)k_work_reschedule_for_queue(&led_wq, &update_work, K_NO_WAIT);

	LOG_INF("[LED] led_effect_init 完成（上电跑一轮跑马灯；长按 “-” 暖白，"
		"“*” 逐排配色，“/” 跑马灯开关）");

	return 0;
}
