/*
 * usb_hid：把两个 HID 实例接成一个 send_scheduler sink。
 *
 * 本期 USB 不提供鼠标滚轮（D1 已确认），因此 sink 的 mouse 为空：
 * 调度层看到 NULL 会直接丢弃滚轮增量，不会产生空指针调用。
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "usb/usb_hid.h"
#include "usb/usb_hid_time.h"

LOG_MODULE_REGISTER(usb_hid, LOG_LEVEL_INF);

static int usb_send_keyboard(const struct hid_keyboard_state *state)
{
	return usb_hid_keyboard_send(state);
}

static int usb_send_consumer(const uint8_t usage[HID_CONSUMER_REPORT_SIZE])
{
	return usb_hid_consumer_send(usage);
}

static const struct hid_report_sink usb_sink = {
	.keyboard = usb_send_keyboard,
	.consumer = usb_send_consumer,
	.mouse = NULL,
};

const struct hid_report_sink *usb_hid_sink_get(void)
{
	return &usb_sink;
}

int usb_hid_register_all(void)
{
	int err;

	/* 必须先注册：usbd_init() 里 usbd_hid_init() 会检查实例是否已注册 */
	err = usb_hid_keyboard_register();
	if (err != 0) {
		return err;
	}

	err = usb_hid_consumer_register();
	if (err != 0) {
		return err;
	}

	/*
	 * 时间接口是附加功能：注册失败只降级，不能连累键盘/多媒体枚举。
	 * （端点不够之类的问题会在这里暴露，日志里能直接看到。）
	 */
	err = usb_hid_time_register();
	if (err != 0) {
		LOG_WRN("[USB] 时间接口不可用: %d（键盘、多媒体不受影响）", err);
	}

	return 0;
}

void usb_hid_reset(void)
{
	usb_hid_keyboard_reset();
	usb_hid_consumer_reset();
}
