/*
 * st7789 实现：SPIM1 + GPIO（DC/RES/CS/BL）。
 *
 * 时序要点（数据手册 + 模组给的“就绪等待 120 ms”）：
 *   - 复位释放后等 120 ms 再发指令；
 *   - SWRESET(0x01) 后等 120 ms，SLPOUT(0x11) 后等 120 ms；
 *   - DISPON(0x29) 后等 120 ms 再开背光，否则会先看到花屏；
 *   - 写显存前先 CASET/RASET 设地址窗口，再 RAMWR，然后连续送像素。
 *
 * 像素格式：RGB565，高位先发。nRF 是 little-endian，所以展开时按
 * [高字节, 低字节] 逐字节写入（等价于 LVGL 的 LV_COLOR_16_SWAP）。
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/logging/log.h>

#include "display/st7789.h"

LOG_MODULE_REGISTER(st7789, LOG_LEVEL_INF);

#define OLED_NODE	DT_NODELABEL(oled)
#define USER_NODE	DT_PATH(zephyr_user)

/* nRF52840 的 SPIM1 最高 8 MHz（SPIM3 才支持 32 MHz） */
#define PANEL_SPI_FREQ	8000000

/* SWRESET/SLPOUT/DISPON 之后的就绪等待（模组要求 120 ms） */
#define PANEL_READY_MS	120

/* 一次 SPI 传输展开多少行：6 行 × 320 px × 2 B = 3840 B */
#define ROWS_PER_CHUNK	6

#define DEFAULT_FG	0xFFFF	/* 白 */
#define DEFAULT_BG	0x0000	/* 黑 */

static const struct spi_dt_spec panel_spi =
	SPI_DT_SPEC_GET(OLED_NODE,
			SPI_OP_MODE_MASTER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB, 0);

static const struct gpio_dt_spec panel_bl =
	GPIO_DT_SPEC_GET(USER_NODE, oled_bl_gpios);
static const struct gpio_dt_spec panel_dc =
	GPIO_DT_SPEC_GET(USER_NODE, oled_dc_gpios);
static const struct gpio_dt_spec panel_res =
	GPIO_DT_SPEC_GET(USER_NODE, oled_reset_gpios);

/*
 * 初始化指令（不含 SWRESET / SLPOUT / DISPON，它们各自要插入等待）。
 * 这是 ST7789V 的通用序列；本面板是 IPS，所以打开 INVON(0x21)。
 *
 * 表格式：[命令, 参数个数, 参数...]。**命令和参数必须分成两次 SPI 传输**：
 * 4 线 SPI 里 DC 低 = 命令、DC 高 = 参数。若把参数和命令塞进同一个 DC=0
 * 的传输，面板会把参数当成下一条命令，结果是全屏无显示，而 SPI 侧
 * 完全不报错（2026-10-27 上板踩过这个坑）。
 */
static const uint8_t init_cmds[] = {
	0x3A, 1, 0x55,					/* COLMOD：16 bit/pixel RGB565 */
	0x36, 1, 0xA0,					/* MADCTL：MV=1 + MY=1（横屏，实测 0x60 是上下颠倒） */
	0xB2, 5, 0x0C, 0x0C, 0x00, 0x33, 0x33,		/* PORCTRL */
	0xB7, 1, 0x35,					/* GCTRL */
	0xBB, 1, 0x19,					/* VCOMS */
	0xC0, 1, 0x2C,					/* LCMCTRL */
	0xC2, 1, 0x01,					/* VDVVRHEN */
	0xC3, 1, 0x12,					/* VRHS */
	0xC4, 1, 0x20,					/* VDVS */
	0xC6, 1, 0x0F,					/* FRCTRL2：60 Hz */
	0xD0, 2, 0xA4, 0xA1,				/* PWCTRL1 */
	0xE0, 14, 0xD0, 0x04, 0x0D, 0x11, 0x13, 0x2B, 0x3F,	/* PVGAMCTRL */
		  0x54, 0x4C, 0x18, 0x0D, 0x0B, 0x1F, 0x23,
	0xE1, 14, 0xD0, 0x04, 0x0C, 0x11, 0x13, 0x2C, 0x3F,	/* NVGAMCTRL */
		  0x44, 0x51, 0x2F, 0x1F, 0x1F, 0x20, 0x23,
	0x21, 0,					/* INVON：IPS 需要反显 */
	0x13, 0,					/* NORON：普通显示模式 */
};

static uint8_t conv_buf[ST7789_WIDTH * 2 * ROWS_PER_CHUNK];

static uint16_t fg_color = DEFAULT_FG;
static uint16_t bg_color = DEFAULT_BG;

/* 颜色叠加区（见 st7789_set_color_zone） */
struct color_zone {
	uint16_t x;
	uint16_t y;
	uint16_t w;
	uint16_t h;
	uint16_t color;
	bool enabled;
};

static struct color_zone zones[ST7789_ZONE_COUNT];

static bool ready;
static bool backlight_on;
static bool write_error_logged;

static int write_buf(const uint8_t *buf, size_t len, bool data)
{
	/* spi_write_dt 的 buf 字段是 void *，这里只读，转换是安全的 */
	struct spi_buf tx = {
		.buf = (void *)buf,
		.len = len,
	};
	struct spi_buf_set tx_set = {
		.buffers = &tx,
		.count = 1,
	};
	int err;

	err = gpio_pin_set_dt(&panel_dc, data ? 1 : 0);
	if (err != 0) {
		return err;
	}

	return spi_write_dt(&panel_spi, &tx_set);
}

/* 单字节命令：DC = 0 */
static int write_cmd(uint8_t cmd)
{
	return write_buf(&cmd, 1, false);
}

static int write_data(const uint8_t *data, size_t len)
{
	return write_buf(data, len, true);
}

/* 带参数的命令：先 DC=0 发命令，再 DC=1 发参数（绝对不能合并在一次传输里） */
static int write_cmd_data(uint8_t cmd, const uint8_t *data, size_t len)
{
	int err;

	err = write_cmd(cmd);
	if (err != 0) {
		return err;
	}

	if (len == 0) {
		return 0;
	}

	return write_data(data, len);
}

static int send_init_cmds(void)
{
	for (size_t i = 0; i < sizeof(init_cmds); ) {
		uint8_t cmd = init_cmds[i++];
		size_t params = init_cmds[i++];
		int err;

		if ((i + params) > sizeof(init_cmds)) {
			return -EINVAL;	/* 表写错了，别把越界数据发出去 */
		}

		err = write_cmd_data(cmd, &init_cmds[i], params);
		if (err != 0) {
			return err;
		}

		i += params;
	}

	return 0;
}

/* 背光 P1.11：低有效，DTS 里是 GPIO_ACTIVE_LOW，这里用逻辑值 */
static int backlight_set(bool on)
{
	int err;

	if (!gpio_is_ready_dt(&panel_bl)) {
		return -ENODEV;
	}

	err = gpio_pin_set_dt(&panel_bl, on ? 1 : 0);
	if (err != 0) {
		return err;
	}

	backlight_on = on;

	return 0;
}

/* CASET / RASET 设窗口，随后 RAMWR 准备接收像素 */
static int set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
	const uint8_t caset[] = {
		(uint8_t)(x0 >> 8), (uint8_t)x0,
		(uint8_t)(x1 >> 8), (uint8_t)x1,
	};
	const uint8_t raset[] = {
		(uint8_t)(y0 >> 8), (uint8_t)y0,
		(uint8_t)(y1 >> 8), (uint8_t)y1,
	};
	int err;

	err = write_cmd_data(0x2A, caset, sizeof(caset));	/* CASET */
	if (err != 0) {
		return err;
	}

	err = write_cmd_data(0x2B, raset, sizeof(raset));	/* RASET */
	if (err != 0) {
		return err;
	}

	return write_cmd(0x2C);					/* RAMWR */
}

static int begin_frame(void)
{
	return set_window(ST7789_X_OFFSET,
			  ST7789_Y_OFFSET,
			  ST7789_X_OFFSET + ST7789_WIDTH - 1,
			  ST7789_Y_OFFSET + ST7789_HEIGHT - 1);
}

void st7789_set_colors(uint16_t fg, uint16_t bg)
{
	fg_color = fg;
	bg_color = bg;
}

void st7789_set_color_zone(uint8_t idx, uint16_t x, uint16_t y, uint16_t w,
			   uint16_t h, uint16_t color)
{
	if (idx >= ST7789_ZONE_COUNT) {
		return;
	}

	zones[idx].x = x;
	zones[idx].y = y;
	zones[idx].w = w;
	zones[idx].h = h;
	zones[idx].color = color;
	zones[idx].enabled = (w != 0 && h != 0);
}

void st7789_clear_color_zone(uint8_t idx)
{
	if (idx >= ST7789_ZONE_COUNT) {
		return;
	}

	zones[idx].enabled = false;
}

/* 该像素落所在的叠加区颜色；不在任何区域内返回 false */
static bool zone_color_at(int x, int py, uint16_t *color)
{
	for (size_t i = 0; i < ARRAY_SIZE(zones); i++) {
		if (!zones[i].enabled) {
			continue;
		}

		if (x >= zones[i].x && x < (int)zones[i].x + (int)zones[i].w &&
		    py >= zones[i].y && py < (int)zones[i].y + (int)zones[i].h) {
			*color = zones[i].color;
			return true;
		}
	}

	return false;
}

int st7789_fill(uint16_t color)
{
	uint8_t hi = (uint8_t)(color >> 8);
	uint8_t lo = (uint8_t)color;
	int err;

	if (!ready) {
		return -ENODEV;
	}

	for (int i = 0; i < ST7789_WIDTH * 2; i += 2) {
		conv_buf[i] = hi;
		conv_buf[i + 1] = lo;
	}

	err = begin_frame();
	if (err != 0) {
		return err;
	}

	for (int y = 0; y < ST7789_HEIGHT; y++) {
		err = write_data(conv_buf, ST7789_WIDTH * 2);
		if (err != 0) {
			return err;
		}
	}

	return 0;
}

int st7789_flush_area(const uint8_t *fb, uint16_t y0, uint16_t y1)
{
	int err;

	if (!ready) {
		return -ENODEV;
	}

	if (y0 > y1 || y1 >= ST7789_HEIGHT) {
		return -EINVAL;
	}

	err = set_window(ST7789_X_OFFSET, ST7789_Y_OFFSET + y0,
			 ST7789_X_OFFSET + ST7789_WIDTH - 1,
			 ST7789_Y_OFFSET + y1);
	if (err != 0) {
		goto fail;
	}

	for (int y = y0; y <= (int)y1; y += ROWS_PER_CHUNK) {
		int rows = MIN(ROWS_PER_CHUNK, (int)y1 - y + 1);
		uint8_t *dst = conv_buf;

		for (int r = 0; r < rows; r++) {
			int py = y + r;
			const uint8_t *band = fb + (size_t)(py / 8) * ST7789_WIDTH;
			uint8_t mask = (uint8_t)BIT(py % 8);

			for (int x = 0; x < ST7789_WIDTH; x++) {
				uint16_t c;
				uint16_t zone_c;

				if ((band[x] & mask) == 0) {
					c = bg_color;
				} else if (zone_color_at(x, py, &zone_c)) {
					c = zone_c;
				} else {
					c = fg_color;
				}

				/* RGB565 高位先发 */
				*dst++ = (uint8_t)(c >> 8);
				*dst++ = (uint8_t)c;
			}
		}

		err = write_data(conv_buf, (size_t)rows * ST7789_WIDTH * 2);
		if (err != 0) {
			goto fail;
		}
	}

	return 0;

fail:
	if (!write_error_logged) {
		write_error_logged = true;
		LOG_ERR("[屏幕] SPI 写入失败: %d", err);
	}

	return err;
}

int st7789_flush(const uint8_t *fb)
{
	return st7789_flush_area(fb, 0, ST7789_HEIGHT - 1);
}

void st7789_sleep(void)
{
	if (!ready) {
		return;
	}

	(void)write_cmd(0x28);		/* DISPOFF */
	k_msleep(20);
	(void)backlight_set(false);
	(void)write_cmd(0x10);		/* SLPIN */
	k_msleep(PANEL_READY_MS);
}

int st7789_wake(void)
{
	int err;

	if (!ready) {
		return -ENODEV;
	}

	err = write_cmd(0x11);		/* SLPOUT */
	if (err != 0) {
		return err;
	}

	k_msleep(PANEL_READY_MS);

	err = write_cmd(0x29);		/* DISPON */
	if (err != 0) {
		return err;
	}

	k_msleep(PANEL_READY_MS);

	/* 背光最后开：避免面板未就绪时先亮一片花屏 */
	return backlight_set(true);
}

bool st7789_backlight_is_on(void)
{
	return backlight_on;
}

int st7789_set_backlight(bool on)
{
	return backlight_set(on);
}

int st7789_init(void)
{
	int err;

	if (!spi_is_ready_dt(&panel_spi)) {
		LOG_ERR("[屏幕] SPIM1 未就绪（检查 DTS &spi1 / pinctrl）");
		return -ENODEV;
	}

	if (!gpio_is_ready_dt(&panel_dc) || !gpio_is_ready_dt(&panel_res) ||
	    !gpio_is_ready_dt(&panel_bl)) {
		LOG_ERR("[屏幕] BL(P1.11) / DC(P0.03) / RES(P1.10) GPIO 未就绪");
		return -ENODEV;
	}

	/* 背光先关（低有效 → 逻辑 inactive = 物理高 = 灭） */
	err = gpio_pin_configure_dt(&panel_bl, GPIO_OUTPUT_INACTIVE);
	if (err != 0) {
		LOG_ERR("[屏幕] 背光 P1.11 配置失败: %d", err);
		return err;
	}

	err = gpio_pin_configure_dt(&panel_dc, GPIO_OUTPUT_INACTIVE);
	if (err != 0) {
		LOG_ERR("[屏幕] DC 配置失败: %d", err);
		return err;
	}

	/* ACTIVE_LOW：GPIO_OUTPUT_INACTIVE = 物理高 = 复位释放 */
	err = gpio_pin_configure_dt(&panel_res, GPIO_OUTPUT_INACTIVE);
	if (err != 0) {
		LOG_ERR("[屏幕] RES 配置失败: %d", err);
		return err;
	}

	k_msleep(10);

	/* 硬复位：拉低 20 ms 再释放，等 120 ms 让内部电源稳定 */
	(void)gpio_pin_set_dt(&panel_res, 1);
	k_msleep(20);
	(void)gpio_pin_set_dt(&panel_res, 0);
	k_msleep(PANEL_READY_MS);

	err = write_cmd(0x01);		/* SWRESET */
	if (err != 0) {
		LOG_ERR("[屏幕] 软复位失败: %d", err);
		return err;
	}

	k_msleep(PANEL_READY_MS);

	err = write_cmd(0x11);		/* SLPOUT */
	if (err != 0) {
		LOG_ERR("[屏幕] 退出休眠失败: %d", err);
		return err;
	}

	k_msleep(PANEL_READY_MS);

	err = send_init_cmds();
	if (err != 0) {
		LOG_ERR("[屏幕] 初始化指令写入失败: %d", err);
		return err;
	}

	k_msleep(10);

	err = write_cmd(0x29);		/* DISPON */
	if (err != 0) {
		LOG_ERR("[屏幕] 开显示失败: %d", err);
		return err;
	}

	k_msleep(PANEL_READY_MS);

	/* 先清成黑，避免上电瞬间显示 GRAM 里的随机内容 */
	ready = true;

	err = st7789_fill(DEFAULT_BG);
	if (err != 0) {
		LOG_WRN("[屏幕] 清屏失败: %d", err);
	}

	err = backlight_set(true);
	if (err != 0) {
		LOG_WRN("[屏幕] 背光打开失败: %d", err);
	}

	LOG_INF("[屏幕] ST7789V 就绪：%dx%d（GRID %dx%d，偏移 %d,%d），"
		"SPI %u Hz，RGB565，背光 P1.11=%s",
		ST7789_WIDTH, ST7789_HEIGHT,
		ST7789_WIDTH + ST7789_X_OFFSET, ST7789_HEIGHT + ST7789_Y_OFFSET,
		ST7789_X_OFFSET, ST7789_Y_OFFSET,
		(unsigned int)DT_PROP(OLED_NODE, spi_max_frequency),
		backlight_on ? "亮" : "灭");

	return 0;
}

bool st7789_is_ready(void)
{
	return ready;
}
