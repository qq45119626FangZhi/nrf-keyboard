/*
 * st7789：Sitronix ST7789V，16 bit/pixel（RGB565），4 线 SPI，只写。
 *
 * 接线（原理图 P3，横屏安装）：
 *   BL  = P1.11（低有效，实测低=亮）   RES = P1.10（低有效）
 *   DC  = P0.03                        CS  = P0.02（低有效）
 *   SDA = P0.28 (MOSI)                 SCK = P1.13
 *
 * 面板几何：控制器 320x240 GRAM，本玻璃有效区 320x172，y 偏移 34、
 * x 偏移 0（见 DTS 的 panel-width / panel-height / x-offset / y-offset）。
 *
 * 帧缓冲是 1 bit/像素的“页面式”布局：fb[x + band * WIDTH]，band = y / 8，
 * bit(y % 8)。320x172 只占 7040 B；刷新时逐行展开成 RGB565 再发出去，
 * 因此不需要 110 KB 的 16 位整帧缓冲。
 */

#ifndef DISPLAY_ST7789_H_
#define DISPLAY_ST7789_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/devicetree.h>

#define ST7789_NODE		DT_NODELABEL(oled)

#define ST7789_WIDTH		DT_PROP(ST7789_NODE, panel_width)
#define ST7789_HEIGHT		DT_PROP(ST7789_NODE, panel_height)
#define ST7789_X_OFFSET		DT_PROP(ST7789_NODE, x_offset)
#define ST7789_Y_OFFSET		DT_PROP(ST7789_NODE, y_offset)

/* 每 8 行一批，每批 WIDTH 字节（一列一个字节，bit0 = 该批最上面一行） */
#define ST7789_BANDS		((ST7789_HEIGHT + 7) / 8)
#define ST7789_FB_SIZE		(ST7789_WIDTH * ST7789_BANDS)

/* 复位 + 初始化 + 黑屏；失败返回负错误码（屏幕不可用） */
int st7789_init(void);

bool st7789_is_ready(void);

/* 前景/背景色（RGB565）；默认白色字 + 黑色底 */
void st7789_set_colors(uint16_t fg, uint16_t bg);

/* 颜色叠加区数量：0 = 电量，1 = 蓝牙标志 */
#define ST7789_ZONE_COUNT	2

/*
 * 颜色叠加区：矩形内被点亮的像素改用 color 输出，其余仍是前景色。
 *
 * 帧缓冲还是 1bpp（省 RAM），颜色在展开成 RGB565 时按坐标替换 ——
 * 用来给电量这种小块元素上色，不需要 110 KB 的 16 位帧缓冲。
 * 各区域互不重叠时效果最直观；重叠时索引小的优先。
 */
void st7789_set_color_zone(uint8_t idx, uint16_t x, uint16_t y, uint16_t w,
			   uint16_t h, uint16_t color);

/* 取消某一叠加区（该区域回到前景色） */
void st7789_clear_color_zone(uint8_t idx);

/* 整屏填充纯色（自检用） */
int st7789_fill(uint16_t color);

/* 输出一整帧：1bpp 页面式帧缓冲 → RGB565 */
int st7789_flush(const uint8_t *fb);

/*
 * 只输出 y0..y1 行（含端点，0 <= y0 <= y1 < HEIGHT）。
 * 秒级刷新只有时间那几行在变，用它把单次传输从 110 KB 降到十几 KB。
 */
int st7789_flush_area(const uint8_t *fb, uint16_t y0, uint16_t y1);

/* 面板休眠/唤醒（关背光 + SLPIN，面板电流 < 1 mA） */
void st7789_sleep(void);
int st7789_wake(void);

/* 背光（P1.11，低有效，这里用逻辑值：true = 亮） */
int st7789_set_backlight(bool on);
bool st7789_backlight_is_on(void);

#endif /* DISPLAY_ST7789_H_ */
