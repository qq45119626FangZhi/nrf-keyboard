/*
 * hid_host_command_event：把 HID 传输层收到的主机命令广播给业务模块。
 *
 * 分层约定：
 *   - 传输层（USB / 将来 BLE、2.4G）负责协议细节：描述符、报告格式、
 *     端点、枚举，以及“主机命令该怎样应答”；
 *   - 键盘核心只关心“主机要求什么”，通过本事件获知命令，不直接依赖
 *     任何传输层的头文件。
 *
 * 目前 USB 键盘接口会上报：
 *   SET_PROTOCOL -> HID_HOST_COMMAND_SET_PROTOCOL（value: 0 Boot / 1 Report）
 *   SET_REPORT   -> HID_HOST_COMMAND_SET_LED     （value: LED 字节）
 *
 * 将来 BLE HOGP 落地时，BLE 传输层用同一个事件上报它收到的控制点/输出
 * 报告，键盘核心不需要改动。新增命令时在枚举末尾追加，不要改变已有值。
 */

#ifndef HID_HID_HOST_COMMAND_EVENT_H_
#define HID_HID_HOST_COMMAND_EVENT_H_

#include <stdint.h>

#include <app_event_manager.h>

enum hid_host_command {
	/* 主机要求切换 HID 协议：value = 0 Boot，1 Report */
	HID_HOST_COMMAND_SET_PROTOCOL = 0,
	/* 主机下发键盘 LED 状态：value = 原始 LED 字节（bit0 NumLock …） */
	HID_HOST_COMMAND_SET_LED,
};

struct hid_host_command_event {
	struct app_event_header header;

	enum hid_host_command command;
	uint8_t value;
};

APP_EVENT_TYPE_DECLARE(hid_host_command_event);

/*
 * 发布一条主机命令事件。
 *
 * 返回 0 表示已提交；-ENOMEM 表示事件池耗尽（命令仍已被传输层应答，
 * 只是业务层没收到通知）。
 */
int hid_host_command_event_publish(enum hid_host_command command, uint8_t value);

#endif /* HID_HID_HOST_COMMAND_EVENT_H_ */
