/*
 * mode：三模拨档采集与 CAF 事件发布。
 *
 * 硬件路径（网表）：
 *   U1（SK-13D07-4 三档拨动开关）公共端 U1.2
 *     -> R5(1k) + C9(100nF) -> P0.29 / AIN5
 *   三档电平：0 V / 1.65 V（100k/100k 分压）/ 3.3 V
 *
 * 判定阈值（用户定义，正好是两档电平的中点）：
 *   < 825 mV        -> USB
 *   825 ~ 2475 mV   -> 2.4G
 *   >= 2475 mV      -> BLE
 *
 * 采样 500 ms 一次，每次 4 个原始值求平均；连续 3 次同档才确认，
 * 并带 150 mV 迟滞，避免拨档停在边界附近时反复切换。
 * 所有工作都在系统工作队列（delayable work）里完成，不新增线程，
 * 也不调用 keep_alive，因此不会阻止低功耗入口。
 *
 * 低功耗行为：
 *   - 进入低功耗（power_down_event 且非致命错误）后停止采样，不再打印
 *     [模式] 状态，拨档变化也不会产生日志；
 *   - 退出低功耗（wake_up_event）后立即采样一次并直接确认（不等 3 次），
 *     打印当前档位；若档位在休眠期间变化，照常打印切换提示并发事件；
 *   - 之后恢复正常 500 ms 采样与切换日志。
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/logging/log.h>

#include <app_event_manager.h>
#include <caf/events/power_event.h>

#define MODULE mode
#include <caf/events/module_state_event.h>

#include "mode/mode.h"
#include "mode/mode_event.h"

LOG_MODULE_REGISTER(MODULE, LOG_LEVEL_INF);

#define USER_NODE	DT_PATH(zephyr_user)

#define MODE_ADC_SAMPLES		4
#define MODE_SAMPLE_PERIOD_MS		500
#define MODE_CONFIRM_COUNT		3
#define MODE_ADC_RETRY_LOG_EVERY	20

#define MODE_THRESHOLD_LOW_MV		825
#define MODE_THRESHOLD_HIGH_MV		2475
#define MODE_HYSTERESIS_MV		150

/* 索引 1 = 三模拨档通道（索引 0 是电池，不能动） */
static const struct adc_dt_spec mode_adc = ADC_DT_SPEC_GET_BY_IDX(USER_NODE, 1);

static struct k_work_delayable sample_work;

static enum system_mode current_mode = SYSTEM_MODE_USB;
static bool mode_valid;

static enum system_mode candidate = SYSTEM_MODE_USB;
static uint8_t confirm_count;

static uint32_t adc_error_count;

static bool low_power;
static bool force_detect;

static void mode_schedule(uint32_t delay_ms)
{
	(void)k_work_reschedule(&sample_work, K_MSEC(delay_ms));
}

static int mode_read_mv(int32_t *out_mv)
{
	int32_t sum = 0;

	for (int i = 0; i < MODE_ADC_SAMPLES; i++) {
		uint16_t raw = 0;
		struct adc_sequence sequence = {
			.buffer = &raw,
			.buffer_size = sizeof(raw),
		};
		int32_t mv;
		int err;

		err = adc_sequence_init_dt(&mode_adc, &sequence);
		if (err != 0) {
			return err;
		}

		err = adc_read_dt(&mode_adc, &sequence);
		if (err != 0) {
			return err;
		}

		mv = (int32_t)raw;
		err = adc_raw_to_millivolts_dt(&mode_adc, &mv);
		if (err != 0) {
			return err;
		}

		sum += mv;
	}

	*out_mv = sum / MODE_ADC_SAMPLES;

	return 0;
}

/*
 * 电压分档。
 *
 * 已处于某一档时，离开该档需要越过边界 150 mV：
 *   - 当前 USB：下边界抬到 975 mV，必须明显升高才离开；
 *   - 当前 BLE：上边界降到 2325 mV。
 * 实际拨档电平离边界有 825 mV，正常操作不会触发迟滞，
 * 它只在拨档半停在边界附近时起作用。
 */
static enum system_mode mode_classify(int32_t mv, enum system_mode ref,
				      bool have_ref)
{
	int32_t low = MODE_THRESHOLD_LOW_MV;
	int32_t high = MODE_THRESHOLD_HIGH_MV;

	if (have_ref) {
		if (ref == SYSTEM_MODE_USB) {
			low += MODE_HYSTERESIS_MV;
		} else if (ref == SYSTEM_MODE_BLE) {
			high -= MODE_HYSTERESIS_MV;
		}
	}

	if (mv < low) {
		return SYSTEM_MODE_USB;
	}
	if (mv < high) {
		return SYSTEM_MODE_2G4;
	}

	return SYSTEM_MODE_BLE;
}

static void mode_commit(enum system_mode mode, int32_t mv, bool force_log)
{
	bool changed = !mode_valid || (mode != current_mode);

	current_mode = mode;
	mode_valid = true;
	candidate = mode;
	confirm_count = MODE_CONFIRM_COUNT;

	if (!changed && !force_log) {
		return;
	}

	LOG_INF("[模式] %s (%d mV)", mode_str(mode), (int)mv);

	if (!changed) {
		/* 唤醒复检：档位没变，只打印当前状态，不重复发事件 */
		return;
	}

	/*
	 * 切换提示：HID 传输层/键盘核心据此停止旧通道、释放全部按键，
	 * 并丢弃切换过程中队列里残留的按键事件。
	 */
	// LOG_INF("[模式] 切换 -> %s (%d mV)，正在切换传输",
	// 	mode_str(mode), (int)mv);

	mode_event_publish(mode, (uint16_t)mv);
}

static void sample_work_handler(struct k_work *work)
{
	enum system_mode zone;
	int32_t mv;
	int err;

	ARG_UNUSED(work);

	/* 低功耗期间不采样、不打印；wake_up_event 会重新排程 */
	if (low_power) {
		return;
	}

	err = mode_read_mv(&mv);
	if (err != 0) {
		adc_error_count++;
		if (adc_error_count == 1 ||
		    (adc_error_count % MODE_ADC_RETRY_LOG_EVERY) == 0) {
			LOG_WRN("mode adc read failed: %d (x%u)",
				err, adc_error_count);
		}
		/* 保持当前模式不变，下个周期继续重试 */
		mode_schedule(MODE_SAMPLE_PERIOD_MS);
		return;
	}

	adc_error_count = 0;
	LOG_DBG("[模式] 采样 %d mV", (int)mv);

	zone = mode_classify(mv, current_mode, mode_valid);

	/*
	 * 唤醒后第一次采样直接确认并打印，不等 3 次（拨档在休眠期间
	 * 可能已经拨到别的档）。
	 */
	if (force_detect) {
		force_detect = false;
		mode_commit(zone, mv, true);
		mode_schedule(MODE_SAMPLE_PERIOD_MS);
		return;
	}

	if (zone != candidate) {
		candidate = zone;
		confirm_count = 1;
	} else if (confirm_count < MODE_CONFIRM_COUNT) {
		confirm_count++;
	}

	if (confirm_count >= MODE_CONFIRM_COUNT && candidate != current_mode) {
		mode_commit(candidate, mv, false);
	}

	mode_schedule(MODE_SAMPLE_PERIOD_MS);
}

int mode_init(void)
{
	int32_t mv;
	int err;

	if (!adc_is_ready_dt(&mode_adc)) {
		LOG_ERR("%s not ready", mode_adc.dev->name);
		return -ENODEV;
	}

	err = adc_channel_setup_dt(&mode_adc);
	if (err != 0) {
		LOG_ERR("adc_channel_setup_dt failed: %d", err);
		return err;
	}

	k_work_init_delayable(&sample_work, sample_work_handler);

	/*
	 * 上电立即判定一次，保证开机日志里第一时间出现初始模式。
	 * R5/C9 已滤除触点抖动，拨档在开机时是静态电平。
	 */
	err = mode_read_mv(&mv);
	if (err == 0) {
		mode_commit(mode_classify(mv, SYSTEM_MODE_USB, false), mv, false);
	} else {
		/* 降级为 USB，采样循环会继续尝试纠正 */
		LOG_WRN("mode adc read failed: %d, defaulting to USB", err);
		mode_valid = true;
		current_mode = SYSTEM_MODE_USB;
		candidate = current_mode;
		confirm_count = MODE_CONFIRM_COUNT;
		LOG_INF("[模式] %s (0 mV, adc 未就绪)", mode_str(current_mode));
		mode_event_publish(current_mode, 0);
	}

	mode_schedule(MODE_SAMPLE_PERIOD_MS);

	return 0;
}

enum system_mode mode_get(void)
{
	return current_mode;
}

bool mode_is_valid(void)
{
	return mode_valid;
}

static bool app_event_handler(const struct app_event_header *aeh)
{
	if (is_power_down_event(aeh)) {
		const struct power_down_event *event =
			cast_power_down_event(aeh);

		/* error = true 表示挂起失败，系统仍在运行，继续正常采样 */
		if (!event->error) {
			low_power = true;
			(void)k_work_cancel_delayable(&sample_work);
		}

		return false;
	}

	if (is_wake_up_event(aeh)) {
		low_power = false;
		/* 唤醒后第一次采样不等 3 次确认，立即打印当前档位 */
		force_detect = true;
		(void)k_work_reschedule(&sample_work, K_NO_WAIT);
	}

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, power_down_event);
APP_EVENT_SUBSCRIBE(MODULE, wake_up_event);
