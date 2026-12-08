/*
 * IP5306（I2C 版本）最小驱动。
 *
 * U2 原理图标注 IP5305T，实为 IP5306-I2C：2/3 脚 = SCL/SDA，5 脚 = KEY。
 * 本驱动负责“探测 + 读状态 + KEY 续命”，失败时整体降级，
 * 不影响电池电压采集（见 src/doc/电源电池管理.md）。
 */

#ifndef IP5306_H_
#define IP5306_H_

#include <stdbool.h>
#include <stdint.h>

#include "battery/battery_event.h"

/* 7 位地址；整体规划 §4.8 给出 0x75，需实板 i2c scan 复核 */
#define IP5306_I2C_ADDR		0x75

/* 只读状态寄存器 */
#define IP5306_REG_READ0	0x70	/* bit3 = 充电中 */
#define IP5306_REG_READ1	0x71	/* bit3 = 已充满 */
#define IP5306_BIT_CHARGING	3
#define IP5306_BIT_FULL		3

struct ip5306_status {
	uint8_t reg0;	/* 0x70 原始值 */
	uint8_t reg1;	/* 0x71 原始值 */
	bool charging;	/* 0x70 bit3 */
	bool full;	/* 0x71 bit3 */
};

/*
 * 探测芯片。
 *
 * 成功返回 0；I2C 设备未就绪或地址无 ACK 返回 -ENODEV。
 * 失败只记录一次警告，调用方无需把它当致命错误。
 */
int ip5306_init(void);

bool ip5306_is_present(void);

/*
 * 读取一次充电/充满状态。
 *
 * 返回 0 表示读取成功；失败返回 I2C 错误码（多为 -EIO）。
 * 不做永久降级：每次调用都会重试，芯片恢复后自动重新上线。
 */
int ip5306_read_status(struct ip5306_status *status);

/*
 * KEY 引脚（P0.22）初始化 / 短按一次。
 *
 * IP5306 在电池供电且负载 < 约 45 mA 持续约 32 s 后会关闭升压，
 * 拉低 KEY 100 ms 等效一次电源键短按，可复位轻载计时器；
 * 芯片已关机时，这次短按也会把它重新唤醒。
 */
int ip5306_key_init(void);
int ip5306_key_pulse(void);

#endif /* IP5306_H_ */
