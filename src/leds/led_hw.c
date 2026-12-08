/*
 * led_hw 实现：WS2812B-MINI × 17，SPIM2 MOSI = P0.20，5 V 轨 = P0.13。
 *
 * 电源时序（见 src/doc/RGB状态灯.md §5.2）：
 *   开：P0.13 高 → 2 ms（灯珠上电复位）→ 先发全黑帧
 *   关：全黑帧 → 1 ms（锁存）→ P0.13 低
 * 断轨后不再写灯带；SPIM 空闲时 MOSI 为低，不会经数据线倒灌供电。
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/logging/log.h>

#include "leds/led_hw.h"

LOG_MODULE_REGISTER(led_hw, LOG_LEVEL_INF);

#define STRIP_NODE	DT_CHOSEN(zephyr_led_strip)
#define USER_NODE	DT_PATH(zephyr_user)

#define LED_COUNT	DT_PROP(STRIP_NODE, chain_length)

/* 默认全局亮度 25%（逻辑值 0~255 再乘这个系数） */
#define LED_BRIGHTNESS		64

/*
 * 17 颗 WS2812 全白可达 0.5~0.85 A，必须限流。
 * 按单颗全白 45 mA 估算：sum(R+G+B) 对应电流，超过上限时整帧等比缩小。
 */
#define LED_MAX_CURRENT_MA	300
#define LED_FULL_MA		45

/* 上电后等待灯珠内部复位；断轨前等待全黑帧锁存 */
#define LED_POWER_ON_DELAY_MS	2
#define LED_LATCH_DELAY_MS	1

static const struct device *const strip = DEVICE_DT_GET(STRIP_NODE);
static const struct gpio_dt_spec rgb_pwr =
	GPIO_DT_SPEC_GET(USER_NODE, rgb_pwr_gpios);

static struct led_rgb frame[LED_COUNT];
static bool strip_ok;
static bool powered;
static bool write_error_logged;
static int init_error;

static int strip_write(const struct led_rgb *px, size_t count)
{
	int err = led_strip_update_rgb(strip, (struct led_rgb *)px, count);

	if (err != 0 && !write_error_logged) {
		write_error_logged = true;
		LOG_WRN("[LED] 灯带输出失败: %d", err);
	}

	return err;
}

int led_hw_init(void)
{
	LOG_INF("[LED] led_hw_init 开始：灯带节点 %s，灯珠 %u，电源 P0.13",
		strip->name, (unsigned int)led_hw_count());

	if (!device_is_ready(strip)) {
		const struct device *spi = DEVICE_DT_GET(DT_BUS(STRIP_NODE));

		LOG_ERR("[LED] 灯带设备 %s 未就绪（SPI %s ready=%d）",
			strip->name, spi->name, device_is_ready(spi));
		init_error = -ENODEV;
		return init_error;
	}

	if (!gpio_is_ready_dt(&rgb_pwr)) {
		LOG_ERR("[LED] RGB 电源引脚 P0.13 未就绪");
		init_error = -ENODEV;
		return init_error;
	}

	/*
	 * 必须显式配置为输出！
	 * gpio_pin_set_dt() 只写 OUT 寄存器，不会设置 DIR；漏掉这一步时
	 * P0.13 保持输入态，被 R15 下拉到地，Q4/Q2 永远不导通，
	 * 表现为“日志全部正常、RGB_VCC_OUT 恒 0 V、灯全灭”。
	 * GPIO_OUTPUT_INACTIVE：ACTIVE_HIGH 且默认低电平（关灯）。
	 */
	int err = gpio_pin_configure_dt(&rgb_pwr, GPIO_OUTPUT_INACTIVE);

	if (err != 0) {
		LOG_ERR("[LED] RGB 电源引脚 P0.13 配置为输出失败: %d", err);
		init_error = err;
		return init_error;
	}

	/* R15 下拉默认关灯；这里再显式关一次，避免复位期间残留电平 */
	(void)gpio_pin_set_dt(&rgb_pwr, 0);
	memset(frame, 0, sizeof(frame));
	strip_ok = true;
	powered = false;

	init_error = 0;

	LOG_INF("[LED] WS2812 × %u 就绪（SPIM2 MOSI P0.20，电源 P0.13）",
		(unsigned int)led_hw_count());

	return 0;
}

size_t led_hw_count(void)
{
	return LED_COUNT;
}

bool led_hw_is_ready(void)
{
	return strip_ok;
}

int led_hw_init_error(void)
{
	return init_error;
}

bool led_hw_is_powered(void)
{
	return powered;
}

int led_hw_power_on(void)
{
	int err;

	if (!strip_ok) {
		return -ENODEV;
	}

	if (powered) {
		return 0;
	}

	err = gpio_pin_set_dt(&rgb_pwr, 1);
	if (err != 0) {
		LOG_WRN("[LED] RGB 供电打开失败: %d", err);
		return err;
	}

	/*
	 * 不要用 gpio_pin_get_dt() 回读输出脚：nRF52840 的
	 * nrf_gpio_cfg_output() 会断开输入缓冲（PIN_CNF.INPUT=Disconnect），
	 * 输出引脚的 PIN_IN 恒读 0。曾把回读 0 误判为“电源未导通”，
	 * 实际灯已点亮。输出是否生效只能量 RGB_VCC_OUT。
	 */
	LOG_INF("[LED] P0.13 -> 高（5 V 轨上电）");

	/* 等 5 V 轨稳定 + 灯珠上电复位，再发第一帧 */
	k_msleep(LED_POWER_ON_DELAY_MS);

	memset(frame, 0, sizeof(frame));
	powered = true;
	err = strip_write(frame, LED_COUNT);

	return err;
}

void led_hw_power_off(void)
{
	if (!strip_ok || !powered) {
		return;
	}

	/* 先让灯珠锁存“全黑”，再断轨，避免最后一帧残留在灯上 */
	memset(frame, 0, sizeof(frame));
	(void)strip_write(frame, LED_COUNT);
	k_msleep(LED_LATCH_DELAY_MS);

	(void)gpio_pin_set_dt(&rgb_pwr, 0);
	powered = false;
}

/*
 * 近似 Gamma 2.0（让低亮度渐变更自然），再乘全局亮度。
 * 顺序不能反：先亮度后 Gamma 会把 25% 亮度压成约 6% 占空比，整条灯太暗。
 */
static uint8_t scale_channel(uint8_t value)
{
	uint32_t gamma = ((uint32_t)value * value + 127U) / 255U;

	return (uint8_t)(gamma * LED_BRIGHTNESS / 255U);
}

int led_hw_show(const struct led_rgb *pixels, size_t count)
{
	uint32_t sum = 0;
	size_t i;

	if (!strip_ok || !powered || pixels == NULL) {
		return -EAGAIN;
	}

	if (count > LED_COUNT) {
		count = LED_COUNT;
	}

	for (i = 0; i < LED_COUNT; i++) {
		if (i < count) {
			frame[i].r = scale_channel(pixels[i].r);
			frame[i].g = scale_channel(pixels[i].g);
			frame[i].b = scale_channel(pixels[i].b);
		} else {
			frame[i].r = 0;
			frame[i].g = 0;
			frame[i].b = 0;
		}

		sum += frame[i].r + frame[i].g + frame[i].b;
	}

	/* 估算电流超限：整帧等比缩小，保持颜色比例 */
	uint32_t limit = (uint32_t)LED_MAX_CURRENT_MA * 3U * 255U / LED_FULL_MA;

	if (sum > limit) {
		for (i = 0; i < LED_COUNT; i++) {
			frame[i].r = (uint8_t)((uint32_t)frame[i].r * limit / sum);
			frame[i].g = (uint8_t)((uint32_t)frame[i].g * limit / sum);
			frame[i].b = (uint8_t)((uint32_t)frame[i].b * limit / sum);
		}
	}

	return strip_write(frame, LED_COUNT);
}
