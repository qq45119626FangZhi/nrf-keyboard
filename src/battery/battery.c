/*
 * battery：电池电压/电量采集与 CAF 事件发布。
 *
 * 硬件路径：
 *   VBAT --R6(100k)--+-- P0.31 / AIN7
 *                    +-- R8(100k) -- Q1 漏极，Q1 源极 = GND
 *   P0.09 --R9(1k)-- Q1 栅极（高电平使能分压）
 *
 * 分压比 1:2，因此 VBAT = 引脚电压 x 2。
 *
 * 注意：Q1 关断时 P0.31 经 R6 直接挂到 VBAT（4.2 V），超过 SAADC 的
 * 绝对最大输入，因此本模块上电后把 P0.09 拉高并保持常开（约 21 uA）。
 *
 * 每 3 秒采样一次，同时读取 IP5306 的充电/充满状态，全部通过 CAF 总线发布。
 * 所有工作都在系统工作队列（delayable work）里完成，不新增线程，
 * 也不占用 GPIOTE。
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

#include <hal/nrf_power.h>

#include <app_event_manager.h>
#include <caf/events/power_event.h>
#include <caf/events/power_manager_event.h>

#define MODULE battery
#include <caf/events/module_state_event.h>

#include "battery/battery.h"
#include "battery/battery_event.h"
#include "battery/ip5306.h"

LOG_MODULE_REGISTER(MODULE, LOG_LEVEL_INF);

#define USER_NODE	DT_PATH(zephyr_user)

#define BATTERY_ADC_SAMPLES		4
#define BATTERY_DIVIDER_RATIO		2	/* R6 = R8 = 100k */
#define BATTERY_SAMPLE_PERIOD_MS	60000
#define BATTERY_LOW_PERCENT		10
#define BATTERY_LOW_REARM_PERCENT	20

/*
 * IP5306 轻载约 32 s 就会关断升压，这里用独立的 5 s 定时器短按 KEY 续命。
 *
 * 注意：续命周期与电池采样周期解耦。采样周期已改为 60 s，如果仍由采样
 * 触发续命，芯片会在拔掉充电器约 32 s 后关机（下一次采样要等 60 s），
 * 保护就失效了。
 *
 * 充电时也照常短按：充电状态最多滞后 60 s，不能用来决定是否续命；
 * 短按在充电时只会刷新电量显示/轻载计时，板上没有 LED，无副作用。
 *
 * 两次短按必须拉开距离：芯片把 1 s 内的两次短按识别为“双击关机”。
 */
#define BATTERY_IP5306_KICK_MS		5000
#define BATTERY_IP5306_KICK_MIN_GAP_MS	3000

/*
 * USB VBUS 插入/拔出检测。
 *
 * VBUS 接在模组第 27 脚（nRF52840 专用 VBUS），不是普通 GPIO：
 * 读 POWER->USBREGSTATUS.VBUSDETECT 即可，无需占用 GPIO，也不需要
 * 启动 USB 设备栈（BLE/2.4G 档同样有效）。
 *
 * 1 s 轮询一次，边沿变化时补一次电池采样，让充电指示灯尽快更新。
 * 注意 P0.30 是矩阵 COL3，不能拿来当 VBUS 用。
 */
#define BATTERY_VBUS_POLL_MS	1000

static struct k_work_delayable vbus_work;
static bool vbus_present;

/* 电量曲线：3300 mV -> 0%，4200 mV -> 100%，中间线性插值后取 10% 档 */
#define BATTERY_EMPTY_MV	3300
#define BATTERY_FULL_MV		4200

static const struct adc_dt_spec battery_adc = ADC_DT_SPEC_GET(USER_NODE);
static const struct gpio_dt_spec enable_gpio =
	GPIO_DT_SPEC_GET(USER_NODE, battery_en_gpios);

static struct k_work_delayable sample_work;
static struct k_work_delayable kick_work;
static int64_t last_kick_ms = -BATTERY_IP5306_KICK_MS;
static int32_t filtered_mv = -1;
static bool low_warned;
static bool low_power;

static void battery_schedule(uint32_t delay_ms)
{
	(void)k_work_reschedule(&sample_work, K_MSEC(delay_ms));
}

/* 给 IP5306 一次 KEY 短按：复位轻载关机计时，或把已关机的芯片唤醒 */
static void battery_kick_ip5306(void)
{
	/* 防止周期续命与唤醒补按靠得太近，被芯片当成双击关机 */
	if (k_uptime_get() - last_kick_ms < BATTERY_IP5306_KICK_MIN_GAP_MS) {
		return;
	}

	(void)ip5306_key_pulse();
	last_kick_ms = k_uptime_get();
}

static void kick_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	battery_kick_ip5306();

	/* 独立的续命节拍，不受采样周期（60 s）影响 */
	(void)k_work_reschedule(&kick_work, K_MSEC(BATTERY_IP5306_KICK_MS));
}

/* 读取 nRF52840 POWER 外设的 VBUS 检测位（专用 VBUS 脚，非 GPIO） */
static bool battery_vbus_present(void)
{
	return nrf_power_usbregstatus_vbusdet_get(NRF_POWER);
}

/*
 * 充电中（VBUS 存在）禁止进入低功耗，只有使用电池时才允许挂起。
 *
 * POWER_MANAGER_LEVEL_ALIVE：本模块要求系统保持唤醒；
 * POWER_MANAGER_LEVEL_MAX：解除限制，恢复正常的空闲挂起
 * （CAF 惯例用 MAX 表示“不限制”，见 ble_state_pm.c）。
 *
 * 解除限制时 power_manager 会自动重置并重启空闲倒计时
 * （见 power_manager.c 的 restrict 分支），不会把低功耗永久锁死。
 */
static void battery_restrict_power(bool vbus)
{
	power_manager_restrict(MODULE_IDX(MODULE),
			       vbus ? POWER_MANAGER_LEVEL_ALIVE
				    : POWER_MANAGER_LEVEL_MAX);

	LOG_INF("[电源] %s，%s低功耗", vbus ? "USB 供电" : "电池供电",
		vbus ? "禁止" : "恢复");
}

static void vbus_work_handler(struct k_work *work)
{
	bool now = battery_vbus_present();

	ARG_UNUSED(work);

	if (now != vbus_present) {
		vbus_present = now;
		LOG_INF("[电源] USB VBUS %s，立即采样", now ? "插入" : "移除");

		/* 充电中禁止挂起；拔出后恢复空闲低功耗 */
		battery_restrict_power(now);

		/* 插拔边沿立即补一次采样，充电指示灯不用等 60 s */
		battery_schedule(0);
	}

	(void)k_work_reschedule(&vbus_work, K_MSEC(BATTERY_VBUS_POLL_MS));
}

static int battery_read_pin_mv(int32_t *out_mv)
{
	int32_t sum = 0;

	for (int i = 0; i < BATTERY_ADC_SAMPLES; i++) {
		uint16_t raw = 0;
		struct adc_sequence sequence = {
			.buffer = &raw,
			.buffer_size = sizeof(raw),
		};
		int32_t mv;
		int err;

		err = adc_sequence_init_dt(&battery_adc, &sequence);
		if (err != 0) {
			return err;
		}

		err = adc_read_dt(&battery_adc, &sequence);
		if (err != 0) {
			return err;
		}

		mv = (int32_t)raw;
		err = adc_raw_to_millivolts_dt(&battery_adc, &mv);
		if (err != 0) {
			return err;
		}

		sum += mv;
	}

	*out_mv = sum / BATTERY_ADC_SAMPLES;

	return 0;
}

static uint8_t battery_mv_to_percent(int32_t mv)
{
	int32_t percent;

	if (mv <= BATTERY_EMPTY_MV) {
		return 0;
	}
	if (mv >= BATTERY_FULL_MV) {
		return 100;
	}

	percent = (mv - BATTERY_EMPTY_MV) * 100 /
		  (BATTERY_FULL_MV - BATTERY_EMPTY_MV);

	/* 10% 档位四舍五入 */
	percent = ((percent + 5) / 10) * 10;

	return (uint8_t)MIN(percent, 100);
}

static void publish_level(uint16_t millivolts, uint8_t percent)
{
	struct battery_level_event *event = new_battery_level_event();

	if (event == NULL) {
		LOG_ERR("battery_level_event allocation failed");
		return;
	}

	event->millivolts = millivolts;
	event->percent = percent;

	APP_EVENT_SUBMIT(event);
}

static void publish_state(enum battery_state state)
{
	struct battery_state_event *event = new_battery_state_event();

	if (event == NULL) {
		LOG_ERR("battery_state_event allocation failed");
		return;
	}

	event->state = state;

	APP_EVENT_SUBMIT(event);
}

static void sample_work_handler(struct k_work *work)
{
	struct ip5306_status status;
	enum battery_state state = BATTERY_STATE_UNKNOWN;
	int32_t pin_mv;
	int32_t battery_mv;
	uint8_t percent;
	int err;

	ARG_UNUSED(work);

	err = battery_read_pin_mv(&pin_mv);
	if (err != 0) {
		if (!low_power) {
			LOG_ERR("battery adc read failed: %d", err);
		}
		battery_schedule(BATTERY_SAMPLE_PERIOD_MS);
		return;
	}

	battery_mv = pin_mv * BATTERY_DIVIDER_RATIO;

	if (filtered_mv < 0) {
		filtered_mv = battery_mv;
	} else {
		filtered_mv = (filtered_mv * 3 + battery_mv) / 4;
	}

	percent = battery_mv_to_percent(filtered_mv);
	publish_level((uint16_t)filtered_mv, percent);

	err = ip5306_read_status(&status);
	if (err == 0) {
		if (status.full) {
			state = BATTERY_STATE_FULL;
		} else if (status.charging) {
			state = BATTERY_STATE_CHARGING;
		} else {
			state = BATTERY_STATE_IDLE;
		}

		if (!low_power) {
			LOG_INF("Battery: %d mV, %u%%, state=%s (0x70=0x%02x, 0x71=0x%02x)",
				(int)filtered_mv, percent,
				battery_state_str(state),
				status.reg0, status.reg1);
		}
	} else {
		if (!low_power) {
			LOG_INF("Battery: %d mV, %u%%, state=UNKNOWN (ip5306 err %d)",
				(int)filtered_mv, percent, err);
		}
	}

	publish_state(state);

	/*
	 * 低功耗期间不打印电源信息；low_warned 也保持不变，
	 * 唤醒后如果仍然低电会重新告警。
	 */
	if (!low_power) {
		if (percent <= BATTERY_LOW_PERCENT) {
			if (!low_warned) {
				LOG_WRN("battery low: %d mV, %u%%",
					(int)filtered_mv, percent);
				low_warned = true;
			}
		} else if (percent >= BATTERY_LOW_REARM_PERCENT) {
			low_warned = false;
		}
	}

	battery_schedule(BATTERY_SAMPLE_PERIOD_MS);
}

int battery_init(void)
{
	int err;

	if (!adc_is_ready_dt(&battery_adc)) {
		LOG_ERR("%s not ready", battery_adc.dev->name);
		return -ENODEV;
	}

	err = adc_channel_setup_dt(&battery_adc);
	if (err != 0) {
		LOG_ERR("adc_channel_setup_dt failed: %d", err);
		return err;
	}

	if (!gpio_is_ready_dt(&enable_gpio)) {
		LOG_ERR("%s not ready", enable_gpio.port->name);
		return -ENODEV;
	}

	/*
	 * Q1 常开：关断时分压中点会被 R6 拉到 VBAT，超过 SAADC 绝对最大值。
	 * 代价是约 21 uA 的静态电流。
	 */
	err = gpio_pin_configure_dt(&enable_gpio, GPIO_OUTPUT_ACTIVE);
	if (err != 0) {
		LOG_ERR("battery enable gpio configure failed: %d", err);
		return err;
	}

	/* 探测失败只降级，不影响电压采集 */
	(void)ip5306_init();

	k_work_init_delayable(&kick_work, kick_work_handler);
	k_work_init_delayable(&sample_work, sample_work_handler);
	k_work_init_delayable(&vbus_work, vbus_work_handler);

	/* 上电先短按一次 KEY，确保 IP5306 不处于关机态 */
	battery_kick_ip5306();

	/* 续命节拍独立于 60 s 采样周期 */
	(void)k_work_reschedule(&kick_work, K_MSEC(BATTERY_IP5306_KICK_MS));

	/* VBUS 轮询：插拔边沿立即触发采样 */
	vbus_present = battery_vbus_present();
	battery_restrict_power(vbus_present);
	(void)k_work_reschedule(&vbus_work, K_MSEC(BATTERY_VBUS_POLL_MS));

	/* 上电立即采样一次，充电指示灯不必等 60 s */
	battery_schedule(0);

	LOG_INF("battery monitor started (%d ms period)",
		BATTERY_SAMPLE_PERIOD_MS);

	return 0;
}

static bool app_event_handler(const struct app_event_header *aeh)
{
	if (is_power_down_event(aeh)) {
		const struct power_down_event *event =
			cast_power_down_event(aeh);

		/* error = true 表示本次挂起失败，系统仍处于唤醒状态 */
		low_power = !event->error;

		return false;
	}

	if (is_wake_up_event(aeh)) {
		low_power = false;

		/* 退出低功耗后立刻采样一次，恢复电源信息打印 */
		(void)k_work_reschedule(&sample_work, K_NO_WAIT);

		/*
		 * 补一次 KEY 短按：若 IP5306 在待机期间因轻载关机，
		 * 这一步会把它重新唤醒；只提交工作项，不阻塞事件线程。
		 */
		(void)k_work_reschedule(&kick_work, K_NO_WAIT);
	}

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, power_down_event);
APP_EVENT_SUBSCRIBE(MODULE, wake_up_event);
