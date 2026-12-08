/*
 * font：5x7 点阵字体（只收显示屏实际用到的字符）。
 *
 * 每个字符 5 列，每列 1 字节，bit0 = 最上面一行、bit6 = 最下面一行；
 * 两个字符之间留 1 列空白，所以步进是 6 像素。
 *
 * 收录：空格、'-'、'.'、':'、'%'、0~9、以及 MON/TUE/WED/THU/FRI/SAT/SUN、
 * "TIME NOT SET"、"USB"/"2.4G"/"BLE"/"BT:OK" 用到的字母。
 * 未收录的字符按空格处理（保留字距）。
 */

#ifndef DISPLAY_FONT_H_
#define DISPLAY_FONT_H_

#include <stdint.h>

#define FONT_GLYPH_WIDTH	5
#define FONT_GLYPH_HEIGHT	7
#define FONT_ADVANCE		6	/* 5 列字形 + 1 列字间距 */

/* 取字形（5 字节列数据）；char 未收录时返回 NULL */
const uint8_t *font5x7_get(char c);

#endif /* DISPLAY_FONT_H_ */
