/*
 * send_scheduler 实现。
 *
 * 线程模型：键盘核心在 CAF 事件线程调用 send_keyboard/volume，实际发送在
 * 系统工作队列（delayable work）里完成；共享状态全部由 sched_lock 保护。
 * sink 的发送函数必须是非阻塞的（USB/BLE API 都是）。
 *
 * 一次工作的处理顺序（每个唤醒最多发一帧键盘报告）：
 *   键盘队列 → Consumer 步进 → 滚轮
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

#include "core/send_scheduler.h"

LOG_MODULE_REGISTER(send_scheduler, LOG_LEVEL_INF);

/* 键盘队列深度：按 10 次/秒的连击留足 800 ms 缓冲 */
#define KEYBOARD_QUEUE_DEPTH	8

/* 键盘相邻两帧的最小间隔（USB FS 轮询 1 ms） */
#define KEYBOARD_TICK_MS	1

/*
 * 发送失败后的重试间隔：1 ms 起步，连续失败按 2 倍退避到 32 ms。
 *
 * 正常的 -EAGAIN 只持续一个 USB 帧（1 ms），退避不会启动；
 * 但主机挂起总线后 input_report_done 不会回来，固定 1 ms 重试会让
 * 系统工作队列永久 1 kHz 空转，必须退避。
 */
#define SEND_RETRY_MS		1
#define SEND_RETRY_MAX_MS	32

/* 滚轮合并周期 */
#define WHEEL_SEND_INTERVAL_MS	8

/* HID 单包滚轮范围 */
#define WHEEL_STEP_MAX		127

/* 滚轮累加器安全上限（约 787 包），防止传输层长时间不可用时溢出 */
#define WHEEL_ACCUM_MAX		100000

/* Consumer：按下保持时间（太短主机可能采不到） */
#define CONSUMER_HOLD_MS	10

/* Consumer：两次步进之间的松开间隔 */
#define CONSUMER_GAP_MS		2

/* Consumer 待发步数上限，防止通道长时间不可用时无界增长 */
#define CONSUMER_STEPS_MAX	2000
#define CONSUMER_PULSES_MAX	1000

/* 调度层要求“下一次唤醒”的时间；INT32_MAX = 无事可做 */
#define NEXT_NONE		INT32_MAX

enum consumer_phase {
	CONSUMER_IDLE = 0,
	CONSUMER_PRESS,		/* 已发按下，等保持时间到期 */
	CONSUMER_GAP,		/* 已发松开，等间隔到期 */
};

K_MUTEX_DEFINE(sched_lock);

static struct k_work_delayable send_work;
static bool initialized;

/* 一次 flush 已排程（滚轮合并时避免反复推迟定时器） */
static bool flush_scheduled;

/* 当前重试间隔（-EAGAIN 时按倍数退避，任一次成功提交后复位） */
static int32_t retry_delay_ms = SEND_RETRY_MS;

/* -ENODEV 诊断日志限频（1 s），避免通道不可用时刷屏 */
static int64_t kb_enodev_log_ms;
static int64_t cs_enodev_log_ms;

static const struct hid_report_sink *sink;

/* ---- 键盘 FIFO ---- */
static struct hid_keyboard_state kb_queue[KEYBOARD_QUEUE_DEPTH];
static uint8_t kb_head;			/* 队首下标 */
static uint8_t kb_count;		/* 已用槽位 */
static struct hid_keyboard_state kb_last;	/* 最后一次入队的快照 */
static bool kb_last_valid;		/* kb_last 是否有效 */
static bool kb_overflow_logged;		/* 队满只警告一次 */

/* ---- Consumer 步进 ---- */
static enum consumer_phase cs_phase;
static int64_t cs_deadline;		/* 保持/间隔到期时刻（ms） */
static int32_t volume_steps;		/* 带符号的音量步数 */
static uint16_t pulse_usage;		/* 待触发的 Consumer usage */
static uint16_t pulse_count;		/* 待触发次数 */

/* ---- 滚轮 ---- */
static int32_t wheel_accum;
static int64_t wheel_next_ms;		/* 下次允许发送滚轮的时刻 */

/* ===== 默认 sink：未接传输层时打印到 RTT，便于单测 ===== */

/* 把 128 位位图里的 usage 展开成 "0x04 0x05"；空报告明确标注，避免误读成全 0 */
static void usages_to_text(const struct hid_keyboard_state *state,
			   char *buf, size_t size)
{
	static const char hex[] = "0123456789abcdef";
	size_t off = 0;
	bool any = false;

	for (uint8_t usage = 0; usage <= HID_KEYBOARD_USAGE_MAX; usage++) {
		if (!hid_keyboard_state_usage_get(state, usage)) {
			continue;
		}

		/* "0xNN" 4 字符 + 分隔空格 + 结尾 '\0' */
		if (off + 6 > size) {
			break;
		}

		if (any) {
			buf[off++] = ' ';
		}
		buf[off++] = '0';
		buf[off++] = 'x';
		buf[off++] = hex[(usage >> 4) & 0x0F];
		buf[off++] = hex[usage & 0x0F];
		any = true;
	}

	if (any) {
		buf[off] = '\0';
	} else {
		strcpy(buf, "无(全键释放)");
	}
}

static int default_send_keyboard(const struct hid_keyboard_state *state)
{
	char keys[80];

	usages_to_text(state, keys, sizeof(keys));

	LOG_INF("[HID] 键盘 mod=0x%02x 按下: %s", state->modifiers, keys);

	/* 原始位图留给需要逐字节核对的场合 */
	LOG_HEXDUMP_DBG(state->usages, sizeof(state->usages), "[HID] 位图");

	return 0;
}

static int default_send_consumer(const uint8_t usage[HID_CONSUMER_REPORT_SIZE])
{
	uint16_t value = sys_get_le16(usage);
	const char *name = "?";

	switch (value) {
	case HID_CONSUMER_USAGE_NONE:
		name = "松开";
		break;
	case HID_CONSUMER_USAGE_VOL_UP:
		name = "音量+";
		break;
	case HID_CONSUMER_USAGE_VOL_DOWN:
		name = "音量-";
		break;
	case HID_CONSUMER_USAGE_MUTE:
		name = "静音";
		break;
	default:
		break;
	}

	LOG_INF("[HID] Consumer 0x%04x %s", value, name);

	return 0;
}

static int default_send_mouse(const struct hid_mouse_report *report)
{
	int magnitude = (report->wheel > 0) ? report->wheel : -report->wheel;

	LOG_INF("[HID] 滚轮 %c%d", report->wheel > 0 ? '+' : '-', magnitude);

	return 0;
}

static const struct hid_report_sink default_sink = {
	.keyboard = default_send_keyboard,
	.consumer = default_send_consumer,
	.mouse = default_send_mouse,
};

/* ===== 通用 ===== */

/* 调用者必须持有 sched_lock：取本次重试间隔，并让下一次再退避一档 */
static int32_t retry_delay_locked(void)
{
	int32_t delay = retry_delay_ms;

	retry_delay_ms = MIN(retry_delay_ms * 2, SEND_RETRY_MAX_MS);

	return delay;
}

/* 调用者必须持有 sched_lock：有成功提交就恢复 1 ms 响应 */
static void retry_reset_locked(void)
{
	retry_delay_ms = SEND_RETRY_MS;
}

/* 调用者必须持有 sched_lock */
static void schedule_locked(k_timeout_t delay)
{
	flush_scheduled = true;
	(void)k_work_reschedule(&send_work, delay);
}

/* 调用者必须持有 sched_lock */
static void kb_clear_locked(void)
{
	kb_head = 0;
	kb_count = 0;
	kb_last_valid = false;
	kb_overflow_logged = false;
}

/* 调用者必须持有 sched_lock */
static void kb_drop_head_locked(void)
{
	if (kb_count == 0) {
		return;
	}

	kb_head = (uint8_t)((kb_head + 1) % KEYBOARD_QUEUE_DEPTH);
	kb_count--;

	if (kb_count == 0) {
		kb_overflow_logged = false;
	}
}

/* 调用者必须持有 sched_lock */
static void kb_push_locked(const struct hid_keyboard_state *state)
{
	uint8_t tail;

	/* 完整快照：与上次入队相同就没有新信息，直接丢弃 */
	if (kb_last_valid && memcmp(&kb_last, state, sizeof(*state)) == 0) {
		return;
	}

	if (kb_count == KEYBOARD_QUEUE_DEPTH) {
		/* 丢最旧、保最新：主机必须停在最新的完整状态上 */
		kb_drop_head_locked();

		if (!kb_overflow_logged) {
			LOG_WRN("键盘队列已满，丢弃最旧一帧");
			kb_overflow_logged = true;
		}
	}

	tail = (uint8_t)((kb_head + kb_count) % KEYBOARD_QUEUE_DEPTH);
	kb_queue[tail] = *state;
	kb_count++;

	kb_last = *state;
	kb_last_valid = true;
}

/* ===== Consumer 步进状态机 ===== */

/* 调用者必须持有 sched_lock；返回 true 表示已提交 */
static bool cs_send_locked(uint16_t usage)
{
	uint8_t report[HID_CONSUMER_REPORT_SIZE];
	int err;

	sys_put_le16(usage, report);

	err = sink->consumer(report);
	if (err == 0) {
		retry_reset_locked();
		return true;
	}

	if (err == -EAGAIN) {
		/* 传输层忙：保留状态，下个周期重试 */
		return false;
	}

	/* -ENODEV（非 USB 档 / 拔线 / 未枚举）是正常状态，其余才值得告警 */
	if (err == -ENODEV) {
		int64_t now = k_uptime_get();

		if (now - cs_enodev_log_ms >= 1000) {
			cs_enodev_log_ms = now;
			LOG_WRN("音量/静音通道未就绪（主机未连接），丢弃待发数据");
		}
	} else {
		LOG_WRN("Consumer 发送失败 %d，丢弃待发数据", err);
	}
	volume_steps = 0;
	pulse_count = 0;
	cs_phase = CONSUMER_IDLE;

	return false;
}

/* 调用者必须持有 sched_lock */
static bool cs_has_pending(void)
{
	return (volume_steps != 0) || (pulse_count > 0) || (cs_phase != CONSUMER_IDLE);
}

/* 调用者必须持有 sched_lock；返回下一次唤醒的毫秒数 */
static int32_t cs_start_locked(int64_t now)
{
	uint16_t usage;

	if (volume_steps > 0) {
		usage = HID_CONSUMER_USAGE_VOL_UP;
	} else if (volume_steps < 0) {
		usage = HID_CONSUMER_USAGE_VOL_DOWN;
	} else if (pulse_count > 0) {
		usage = pulse_usage;
	} else {
		return NEXT_NONE;
	}

	if (!cs_send_locked(usage)) {
		return cs_has_pending() ? retry_delay_locked() : NEXT_NONE;
	}

	cs_phase = CONSUMER_PRESS;
	cs_deadline = now + CONSUMER_HOLD_MS;

	return CONSUMER_HOLD_MS;
}

/* 调用者必须持有 sched_lock；返回下一次唤醒的毫秒数 */
static int32_t cs_step_locked(int64_t now)
{
	switch (cs_phase) {
	case CONSUMER_PRESS:
		if (now < cs_deadline) {
			return (int32_t)(cs_deadline - now);
		}

		if (!cs_send_locked(HID_CONSUMER_USAGE_NONE)) {
			return cs_has_pending() ? retry_delay_locked() : NEXT_NONE;
		}

		/* 这一步已经完整发出，扣减待发数量 */
		if (volume_steps > 0) {
			volume_steps--;
		} else if (volume_steps < 0) {
			volume_steps++;
		} else if (pulse_count > 0) {
			pulse_count--;
		}

		cs_phase = CONSUMER_GAP;
		cs_deadline = now + CONSUMER_GAP_MS;

		return CONSUMER_GAP_MS;

	case CONSUMER_GAP:
		if (now < cs_deadline) {
			return (int32_t)(cs_deadline - now);
		}

		cs_phase = CONSUMER_IDLE;

		return cs_start_locked(now);

	case CONSUMER_IDLE:
	default:
		return cs_start_locked(now);
	}
}

/* ===== 滚轮 ===== */

/* 调用者必须持有 sched_lock；返回下一次唤醒的毫秒数 */
static int32_t wheel_step_locked(int64_t now)
{
	struct hid_mouse_report report = { .buttons = 0 };
	int err;

	if (wheel_accum == 0 || sink->mouse == NULL) {
		return NEXT_NONE;
	}

	if (now < wheel_next_ms) {
		return (int32_t)(wheel_next_ms - now);
	}

	report.wheel = (int8_t)CLAMP(wheel_accum, -WHEEL_STEP_MAX, WHEEL_STEP_MAX);

	err = sink->mouse(&report);
	if (err == -EAGAIN) {
		return retry_delay_locked();
	}

	if (err != 0) {
		LOG_WRN("滚轮发送失败 %d，丢弃增量", err);
		wheel_accum = 0;
		return NEXT_NONE;
	}

	retry_reset_locked();

	wheel_accum -= report.wheel;
	wheel_next_ms = now + WHEEL_SEND_INTERVAL_MS;

	/* 超过 ±127 的剩余增量留到下个周期，不丢 */
	return (wheel_accum != 0) ? WHEEL_SEND_INTERVAL_MS : NEXT_NONE;
}

/* ===== 工作队列 ===== */

/* 调用者必须持有 sched_lock；返回下一次唤醒的毫秒数 */
static int32_t flush_locked(void)
{
	int64_t now = k_uptime_get();
	int32_t next = NEXT_NONE;
	int32_t delay;
	int err;

	if (kb_count > 0) {
		err = sink->keyboard(&kb_queue[kb_head]);

		if (err == -EAGAIN) {
			/* 上一帧还没发完：不出队，退避后重试 */
			return retry_delay_locked();
		}

		if (err == -ENODEV) {
			/* 通道不可用（非 USB 档 / 拔线）：整个队列作废 */
			if (now - kb_enodev_log_ms >= 1000) {
				kb_enodev_log_ms = now;
				LOG_WRN("键盘通道未就绪（主机未连接），丢弃待发数据");
			}

			kb_clear_locked();
		} else if (err != 0) {
			LOG_WRN("键盘报告发送失败 %d，丢弃一帧", err);
			kb_drop_head_locked();
		} else {
			retry_reset_locked();
			kb_drop_head_locked();
		}

		if (kb_count > 0) {
			/* 键盘优先：本次唤醒只发一帧，下一帧 1 ms 后再发 */
			next = KEYBOARD_TICK_MS;
		}
	}

	delay = cs_step_locked(now);
	if (delay < next) {
		next = delay;
	}

	delay = wheel_step_locked(now);
	if (delay < next) {
		next = delay;
	}

	return next;
}

static void send_work_handler(struct k_work *work)
{
	int32_t next;

	ARG_UNUSED(work);

	k_mutex_lock(&sched_lock, K_FOREVER);

	flush_scheduled = false;
	next = flush_locked();

	if (next != NEXT_NONE) {
		schedule_locked(K_MSEC(next));
	}

	k_mutex_unlock(&sched_lock);
}

/* ===== 对外接口 ===== */

void send_scheduler_init(const struct hid_report_sink *report_sink)
{
	k_mutex_lock(&sched_lock, K_FOREVER);

	if (!initialized) {
		k_work_init_delayable(&send_work, send_work_handler);
		sink = &default_sink;
		initialized = true;
	}

	if (report_sink != NULL) {
		sink = report_sink;
	}

	k_mutex_unlock(&sched_lock);
}

void send_scheduler_set_sink(const struct hid_report_sink *report_sink)
{
	k_mutex_lock(&sched_lock, K_FOREVER);

	if (initialized) {
		sink = (report_sink != NULL) ? report_sink : &default_sink;
	}

	k_mutex_unlock(&sched_lock);
}

void send_scheduler_release_sink(const struct hid_report_sink *report_sink)
{
	if (report_sink == NULL) {
		return;
	}

	k_mutex_lock(&sched_lock, K_FOREVER);

	if (initialized && sink == report_sink) {
		sink = &default_sink;
	}

	k_mutex_unlock(&sched_lock);
}

int send_scheduler_send_keyboard(const struct hid_keyboard_state *state)
{
	if (state == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&sched_lock, K_FOREVER);

	if (!initialized) {
		/* 调度层未初始化（事件早于 keyboard_core_init） */
		k_mutex_unlock(&sched_lock);
		return -EAGAIN;
	}

	kb_push_locked(state);
	schedule_locked(K_NO_WAIT);

	k_mutex_unlock(&sched_lock);

	return 0;
}

void send_scheduler_volume(int16_t steps)
{
	if (steps == 0) {
		return;
	}

	k_mutex_lock(&sched_lock, K_FOREVER);

	if (!initialized) {
		k_mutex_unlock(&sched_lock);
		return;
	}

	volume_steps = CLAMP(volume_steps + steps,
			     -CONSUMER_STEPS_MAX, CONSUMER_STEPS_MAX);
	schedule_locked(K_NO_WAIT);

	k_mutex_unlock(&sched_lock);
}

void send_scheduler_consumer_pulse(uint16_t usage, uint16_t count)
{
	if (usage == HID_CONSUMER_USAGE_NONE || count == 0) {
		return;
	}

	k_mutex_lock(&sched_lock, K_FOREVER);

	if (!initialized) {
		k_mutex_unlock(&sched_lock);
		return;
	}

	/* 换一种 usage 时旧队列作废，避免把两种按键混成一次长按 */
	if (pulse_count != 0 && pulse_usage != usage) {
		pulse_count = 0;
	}

	pulse_usage = usage;
	pulse_count = (uint16_t)MIN((int)pulse_count + (int)count,
				    CONSUMER_PULSES_MAX);
	schedule_locked(K_NO_WAIT);

	k_mutex_unlock(&sched_lock);
}

void send_scheduler_wheel(int16_t delta)
{
	if (delta == 0) {
		return;
	}

	k_mutex_lock(&sched_lock, K_FOREVER);

	if (!initialized) {
		k_mutex_unlock(&sched_lock);
		return;
	}

	wheel_accum = CLAMP(wheel_accum + delta, -WHEEL_ACCUM_MAX, WHEEL_ACCUM_MAX);

	/* 已有唤醒在排队就不要重复排程，否则高频旋转会不断推迟发送 */
	if (!flush_scheduled) {
		schedule_locked(K_MSEC(WHEEL_SEND_INTERVAL_MS));
	}

	k_mutex_unlock(&sched_lock);
}

void send_scheduler_reset(void)
{
	k_mutex_lock(&sched_lock, K_FOREVER);

	kb_clear_locked();

	wheel_accum = 0;
	wheel_next_ms = 0;

	volume_steps = 0;
	pulse_count = 0;

	if (cs_phase == CONSUMER_PRESS) {
		/* 已经按下但没松开：立刻补一帧松开，避免主机卡住 */
		cs_deadline = 0;
	} else {
		cs_phase = CONSUMER_IDLE;
	}

	if (initialized) {
		if (flush_scheduled) {
			(void)k_work_cancel_delayable(&send_work);
			flush_scheduled = false;
		}

		if (cs_phase != CONSUMER_IDLE) {
			schedule_locked(K_NO_WAIT);
		}
	}

	k_mutex_unlock(&sched_lock);
}
