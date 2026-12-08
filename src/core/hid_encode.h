/*
 * hid_encode：键盘状态的 HID 报告编码（与传输层无关）。
 *
 * USB 与 BLE 共用同一份编码逻辑，保证两种传输层对同一份按下集合
 * 产生逐字节一致的报告，避免两边行为漂移。
 */

#ifndef CORE_HID_ENCODE_H_
#define CORE_HID_ENCODE_H_

#include <stdint.h>

#include "core/hid_report.h"

/*
 * 编码 Boot Protocol 报告（8 B）：
 *   modifiers + reserved + usage[6]
 * 超过 6 个普通键时按 usage 升序取前 6 个。
 *
 * @param state 完整按下集合
 * @param buf   至少 HID_KEYBOARD_BOOT_REPORT_SIZE 字节
 * @return 报告长度（8）
 */
int hid_encode_boot_report(const struct hid_keyboard_state *state, uint8_t *buf);

/*
 * 编码 Report Protocol 报告（17 B）：
 *   modifiers + 128 位 usage 位图
 *
 * @param state 完整按下集合
 * @param buf   至少 HID_KEYBOARD_REPORT_SIZE 字节
 * @return 报告长度（17）
 */
int hid_encode_report(const struct hid_keyboard_state *state, uint8_t *buf);

#endif /* CORE_HID_ENCODE_H_ */
