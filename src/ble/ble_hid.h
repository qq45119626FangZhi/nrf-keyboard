/*
 * ble_hid：BLE HID（HID over GATT）传输层。
 *
 * 只在 BLE 档接入 send_scheduler；USB / 2.4G 档完全不参与，
 * 因此不影响现有 USB HID 与 2.4G 的调试行为。
 */

#ifndef BLE_BLE_HID_H_
#define BLE_BLE_HID_H_

#include <stdbool.h>

#include "core/send_scheduler.h"

/*
 * 初始化 BLE 栈、HIDS 服务与回调。
 *
 * 必须在 mode_init() 之前调用（要接住上电第一条 mode_event）。
 * 失败只降级：不接入 sink，BLE 档按键仍走默认 RTT 打印。
 */
int ble_hid_init(void);

/* 供模式仲裁使用；初始化失败时返回的 sink 不会被接入 */
const struct hid_report_sink *ble_hid_sink_get(void);

/* BLE 栈与 HIDS 是否可用 */
bool ble_hid_is_ready(void);

/* 当前是否有主机连着（供 UI 显示连接状态；未初始化时返回 false） */
bool ble_hid_is_connected(void);

#endif /* BLE_BLE_HID_H_ */
