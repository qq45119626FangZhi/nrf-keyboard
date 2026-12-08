/*
 * charge_led 实现：订阅 battery_state_event，驱动 LED1（P1.02，低有效）。
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

#include <app_event_manager.h>

#define MODULE charge_led
#include <caf/events/module_state_event.h>

#include "battery/battery_event.h"
#include "battery/charge_led.h"

LOG_MODULE_REGISTER(MODULE, LOG_LEVEL_INF);

#define USER_NODE	DT_PATH(zephyr_user)

static const struct gpio_dt_spec charge_led =
	GPIO_DT_SPEC_GET(USER_NODE, charge_led_gpios);

static bool led_on;
static bool ready;

static void charge_led_set(bool on)
{
	if (!ready || on == led_on) {
		return;
	}

	led_on = on;
	(void)gpio_pin_set_dt(&charge_led, on ? 1 : 0);

	LOG_INF("[充电] LED1 %s", on ? "亮" : "灭");
}

int charge_led_init(void)
{
	int err;

	if (!gpio_is_ready_dt(&charge_led)) {
		LOG_WRN("charge-led-gpios 未声明或 GPIO 未就绪，充电指示不可用");
		return -ENODEV;
	}

	/* ACTIVE_LOW：GPIO_OUTPUT_INACTIVE = 物理高电平 = 熄灭 */
	err = gpio_pin_configure_dt(&charge_led, GPIO_OUTPUT_INACTIVE);
	if (err != 0) {
		LOG_ERR("LED1(P1.02) 配置失败: %d", err);
		return err;
	}

	led_on = false;
	ready = true;

	LOG_INF("[充电] LED1 就绪（P1.02，低电平点亮）");

	return 0;
}

static bool app_event_handler(const struct app_event_header *aeh)
{
	if (is_battery_state_event(aeh)) {
		const struct battery_state_event *event =
			cast_battery_state_event(aeh);

		/*
		 * CHARGING：正在充电；FULL：已充满但 USB 仍插着。
		 * 两者都保持点亮，只有拔掉充电器（IDLE）才熄灭。
		 */
		bool on = (event->state == BATTERY_STATE_CHARGING ||
			   event->state == BATTERY_STATE_FULL);

		charge_led_set(on);
	}

	return false;
}

APP_EVENT_LISTENER(MODULE, app_event_handler);
APP_EVENT_SUBSCRIBE(MODULE, battery_state_event);
