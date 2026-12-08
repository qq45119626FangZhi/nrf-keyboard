/*
 * IP5306 驱动：I2C 状态读取 + KEY 引脚续命。
 *
 * 寄存器定义（IP5306-I2C）：
 *   0x00 SYS_CTL0：bit5 升压使能、bit4 充电使能、bit2 插入自动开机、
 *                  bit1 升压常开（上电默认全为 1）
 *   0x70 READ0  bit3 = 充电中（1 = 正在充电）
 *   0x71 READ1  bit3 = 已充满（1 = 充电完成）
 *
 * 关键问题：IP5306 在电池供电、负载低于约 45 mA 持续约 32 s 后关闭升压。
 * 本板 MCU 由 IP5306 VOUT 经 SW4 + LDO 供电，升压关断后只剩升压管体二极管
 * 通路（VBAT - Vf），MCU 仍能运行，但 IP5306 自身进入关机态，I2C 不再应答
 * （实测立刻返回 -EIO，且按键唤醒后也不恢复）。
 *
 * 解决办法：模组脚 34（P0.22）经 R26 接到 IP5306 的 KEY（U2 脚 5）。
 * 周期性拉低 100 ms 等效一次电源键短按，可复位轻载检测计时器；
 * 芯片已经关机时，这次短按也能把它重新唤醒。板上未接 LED，
 * 短按没有可见副作用。
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/logging/log.h>

#include "battery/ip5306.h"

LOG_MODULE_REGISTER(ip5306, LOG_LEVEL_INF);

#define USER_NODE	DT_PATH(zephyr_user)
#define IP5306_NODE	DT_NODELABEL(ip5306)

#define IP5306_RETRIES		3
#define IP5306_RETRY_MS		10
#define IP5306_KEY_PULSE_MS	100

#define IP5306_REG_SYS_CTL0		0x00
/* 上电默认使能位：升压 / 充电 / 插入自动开机 / 升压常开 */
#define IP5306_SYS_CTL0_ENABLE_BITS	(BIT(5) | BIT(4) | BIT(2) | BIT(1))

static const struct i2c_dt_spec ip5306_i2c = I2C_DT_SPEC_GET(IP5306_NODE);
static const struct gpio_dt_spec key_gpio =
	GPIO_DT_SPEC_GET(USER_NODE, ip5306_key_gpios);

static bool present;
static bool key_ready;

/*
 * 失败时先做一次总线恢复再重试：TWIM 遇到总线异常会立刻返回 -EIO，
 * 而驱动只在超时路径上恢复总线，不主动恢复就会一直失败。
 */
static int ip5306_read_reg(uint8_t reg, uint8_t *value)
{
	int err = i2c_reg_read_byte_dt(&ip5306_i2c, reg, value);

	if (err == 0) {
		return 0;
	}

	(void)i2c_recover_bus(ip5306_i2c.bus);
	k_sleep(K_MSEC(IP5306_RETRY_MS));

	return i2c_reg_read_byte_dt(&ip5306_i2c, reg, value);
}

static int ip5306_write_reg(uint8_t reg, uint8_t value)
{
	int err = i2c_reg_write_byte_dt(&ip5306_i2c, reg, value);

	if (err == 0) {
		return 0;
	}

	(void)i2c_recover_bus(ip5306_i2c.bus);
	k_sleep(K_MSEC(IP5306_RETRY_MS));

	return i2c_reg_write_byte_dt(&ip5306_i2c, reg, value);
}

/*
 * 检查 SYS_CTL0：正常应为上电默认值（含 0x36 的四个使能位）。
 * 若某个使能位被清掉（例如旧版本固件误写过该寄存器），补回来；
 * 只做读-改-写，绝不盲目写常数。
 */
static void ip5306_check_sys_ctl0(void)
{
	uint8_t reg;
	uint8_t value;
	int err;

	err = ip5306_read_reg(IP5306_REG_SYS_CTL0, &reg);
	if (err != 0) {
		LOG_WRN("read SYS_CTL0 failed (%d)", err);
		return;
	}

	if ((reg & IP5306_SYS_CTL0_ENABLE_BITS) ==
	    IP5306_SYS_CTL0_ENABLE_BITS) {
		LOG_INF("ip5306 SYS_CTL0=0x%02x", (unsigned int)reg);
		return;
	}

	value = reg | IP5306_SYS_CTL0_ENABLE_BITS;

	err = ip5306_write_reg(IP5306_REG_SYS_CTL0, value);
	if (err != 0) {
		LOG_WRN("restore SYS_CTL0 failed (%d), 0x00=0x%02x",
			err, (unsigned int)reg);
		return;
	}

	LOG_WRN("ip5306 SYS_CTL0=0x%02x, restored to 0x%02x",
		(unsigned int)reg, (unsigned int)value);
}

int ip5306_key_init(void)
{
	int err;

	if (key_ready) {
		return 0;
	}

	if (!gpio_is_ready_dt(&key_gpio)) {
		LOG_WRN("%s not ready, ip5306 key unavailable",
			key_gpio.port->name);
		return -ENODEV;
	}

	/* KEY 低有效：默认输出高（释放），拉低即短按 */
	err = gpio_pin_configure_dt(&key_gpio, GPIO_OUTPUT_INACTIVE);
	if (err != 0) {
		LOG_WRN("ip5306 key gpio configure failed: %d", err);
		return err;
	}

	key_ready = true;

	return 0;
}

int ip5306_key_pulse(void)
{
	int err;

	if (!key_ready) {
		return -ENODEV;
	}

	err = gpio_pin_set_dt(&key_gpio, 1);
	if (err != 0) {
		return err;
	}

	k_sleep(K_MSEC(IP5306_KEY_PULSE_MS));

	return gpio_pin_set_dt(&key_gpio, 0);
}

int ip5306_init(void)
{
	uint8_t raw;
	int err = -ENODEV;

	/* KEY 引脚与 I2C 探测相互独立：芯片不在线时 KEY 仍然可用 */
	(void)ip5306_key_init();

	if (!i2c_is_ready_dt(&ip5306_i2c)) {
		LOG_WRN("I2C bus %s not ready, charging state unavailable",
			ip5306_i2c.bus->name);
		return -ENODEV;
	}

	for (int i = 0; i < IP5306_RETRIES; i++) {
		err = ip5306_read_reg(IP5306_REG_READ0, &raw);
		if (err == 0) {
			break;
		}
		k_sleep(K_MSEC(IP5306_RETRY_MS));
	}

	if (err != 0) {
		present = false;
		LOG_WRN("ip5306 not found at 0x%02x (%d), charging state unavailable",
			(unsigned int)ip5306_i2c.addr, err);
		return -ENODEV;
	}

	present = true;
	LOG_INF("ip5306 found at 0x%02x, read0=0x%02x",
		(unsigned int)ip5306_i2c.addr, raw);

	ip5306_check_sys_ctl0();

	return 0;
}

bool ip5306_is_present(void)
{
	return present;
}

int ip5306_read_status(struct ip5306_status *status)
{
	uint8_t reg0;
	uint8_t reg1;
	int err;

	*status = (struct ip5306_status){ 0 };

	err = ip5306_read_reg(IP5306_REG_READ0, &reg0);
	if (err == 0) {
		err = ip5306_read_reg(IP5306_REG_READ1, &reg1);
	}

	if (err != 0) {
		/* 不永久降级：每次采样都重试，芯片重新上电后自动恢复 */
		if (present) {
			present = false;
			LOG_WRN("ip5306 lost (%d), will retry every sample", err);
		}
		return err;
	}

	if (!present) {
		present = true;
		LOG_INF("ip5306 back online");
	}

	status->reg0 = reg0;
	status->reg1 = reg1;
	status->charging = (reg0 & BIT(IP5306_BIT_CHARGING)) != 0;
	status->full = (reg1 & BIT(IP5306_BIT_FULL)) != 0;

	return 0;
}
