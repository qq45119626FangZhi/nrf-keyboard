/*
 * cts_time：把 BLE CTS（Current Time Service）接到软件时钟上。
 *
 * 手机 / 电脑连上键盘后，只要主机支持 CTS 客户端（nRF Connect、
 * 部分 Android 系统设置、Windows 的 BLE 时间同步工具），
 * 写入 Current Time 特性即可给屏幕校时；主机读取时返回当前时间。
 *
 * 必须在 bt_enable() 之前或之后都可以调用（Zephyr CTS 服务的注册时机
 * 由 bt_enable 负责），但为了不漏掉任何写入，main 里放在 ble_hid_init()
 * 之前调用。
 */

#ifndef BLE_CTS_TIME_H_
#define BLE_CTS_TIME_H_

#include <stdbool.h>

/* 注册 CTS 回调；未启用 CONFIG_BT_CTS 时返回 -ENOTSUP */
int cts_time_init(void);

/* CTS 服务是否可用 */
bool cts_time_is_ready(void);

#endif /* BLE_CTS_TIME_H_ */
