/*
 * Consumer HID 实例（音量加减 / 静音）。
 *
 * 报告格式：16 位 usage 数组，2 B，小端，0 表示松开。
 * 本接口没有 Boot Protocol，也没有输出报告。
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/usb/udc_buf.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/class/usbd_hid.h>

#include "usb/usb_device.h"
#include "usb/usb_hid.h"

LOG_MODULE_REGISTER(usb_hid_consumer, LOG_LEVEL_INF);

#define CONSUMER_NODE	DT_NODELABEL(hid_consumer)

UDC_STATIC_BUF_DEFINE(consumer_report_buf, DT_PROP(CONSUMER_NODE, in_report_size));

static const struct device *const consumer_dev = DEVICE_DT_GET(CONSUMER_NODE);

/* 16 位 usage 数组；范围 0x0000..0x03FF 覆盖音量、静音等常用 Consumer usage */
static const uint8_t consumer_report_desc[] = {
	0x05, 0x0C,        /* Usage Page (Consumer) */
	0x09, 0x01,        /* Usage (Consumer Control) */
	0xA1, 0x01,        /* Collection (Application) */
	0x15, 0x00,        /*   Logical Minimum (0) */
	0x26, 0xFF, 0x03,  /*   Logical Maximum (1023) */
	0x19, 0x00,        /*   Usage Minimum (0) */
	0x2A, 0xFF, 0x03,  /*   Usage Maximum (1023) */
	0x75, 0x10,        /*   Report Size (16) */
	0x95, 0x01,        /*   Report Count (1) */
	0x81, 0x00,        /*   Input (Data,Array,Abs) -> 2 B */
	0xC0,              /* End Collection */
};

static atomic_t cs_inflight;
static atomic_t cs_ready;

/* 首个真实 usage 上报成功时打印一次，作为“音量通道通了”的证据 */
static atomic_t cs_first_report;

/* 最近一次提交的 usage，接口就绪时用它补发一帧 */
static uint16_t cs_cache;

static void cs_sync_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(cs_sync_work, cs_sync_work_handler);

/* 补发失败时的重试间隔 */
#define CS_SYNC_RETRY_MS	1

int usb_hid_consumer_send(const uint8_t usage[HID_CONSUMER_REPORT_SIZE])
{
	uint16_t value = sys_get_le16(usage);
	int err;

	cs_cache = value;

	/*
	 * 未就绪（非 USB 档 / 拔线 / 主机还没完成 SET_CONFIGURATION）一律丢帧，
	 * 理由同键盘：只插充电器时不能留一个 1 ms 的永久重试循环。
	 */
	if (!usb_device_is_active() || !atomic_get(&cs_ready)) {
		return -ENODEV;
	}

	if (atomic_test_and_set_bit(&cs_inflight, 0)) {
		return -EAGAIN;		/* 上一帧还没发完 */
	}

	memcpy(consumer_report_buf, usage, HID_CONSUMER_REPORT_SIZE);

	err = hid_device_submit_report(consumer_dev, HID_CONSUMER_REPORT_SIZE,
				      consumer_report_buf);
	if (err != 0) {
		atomic_clear_bit(&cs_inflight, 0);

		if (err == -EACCES || err == -ENOMEM) {
			return -EAGAIN;
		}

		LOG_WRN("hid_device_submit_report failed: %d", err);

		return err;
	}

	/* 0x0000 是就绪后的同步帧，不算“音量通道已通” */
	if (value != HID_CONSUMER_USAGE_NONE &&
	    !atomic_test_and_set_bit(&cs_first_report, 0)) {
		LOG_INF("[USB] 音量首帧已上报 (usage 0x%04x), 主机应显示音量 OSD",
			value);
	}

	return 0;
}

static void cs_sync_work_handler(struct k_work *work)
{
	uint8_t report[HID_CONSUMER_REPORT_SIZE];

	ARG_UNUSED(work);

	/* 接口刚就绪：明确告诉主机“没有按键按下” */
	sys_put_le16(cs_cache, report);

	if (usb_hid_consumer_send(report) == -EAGAIN) {
		(void)k_work_reschedule(&cs_sync_work, K_MSEC(CS_SYNC_RETRY_MS));
	}
}

static void cs_iface_ready(const struct device *dev, const bool ready)
{
	ARG_UNUSED(dev);

	/* 接口级日志与“枚举成功”汇总由 usb_device 统一打印 */
	if (ready) {
		atomic_clear_bit(&cs_inflight, 0);
		atomic_set(&cs_ready, 1);
		cs_cache = HID_CONSUMER_USAGE_NONE;
		(void)k_work_reschedule(&cs_sync_work, K_NO_WAIT);
	} else {
		atomic_set(&cs_ready, 0);
		atomic_clear_bit(&cs_inflight, 0);
	}

	usb_device_note_iface_ready(USB_HID_IFACE_CONSUMER, ready);
}

static int cs_get_report(const struct device *dev, const uint8_t type,
			 const uint8_t id, const uint16_t len, uint8_t *const buf)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(type);
	ARG_UNUSED(id);
	ARG_UNUSED(len);
	ARG_UNUSED(buf);

	/* 本接口没有可读报告；回调必须存在（A1 要求） */
	return -ENOTSUP;
}

static int cs_set_report(const struct device *dev, const uint8_t type,
			 const uint8_t id, const uint16_t len,
			 const uint8_t *const buf)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(type);
	ARG_UNUSED(id);
	ARG_UNUSED(len);
	ARG_UNUSED(buf);

	return -ENOTSUP;
}

static void cs_set_idle(const struct device *dev, const uint8_t id,
			const uint32_t duration)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(id);
	ARG_UNUSED(duration);
}

static uint32_t cs_get_idle(const struct device *dev, const uint8_t id)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(id);

	return 0;
}

static void cs_set_protocol(const struct device *dev, const uint8_t proto)
{
	ARG_UNUSED(dev);

	/* 只有 Report Protocol，主机请求 Boot 时忽略 */
	LOG_DBG("[USB] Consumer SET_PROTOCOL %u", proto);
}

static void cs_input_report_done(const struct device *dev, const uint8_t *const report)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(report);

	atomic_clear_bit(&cs_inflight, 0);
}

static const struct hid_device_ops cs_ops = {
	.iface_ready = cs_iface_ready,
	.get_report = cs_get_report,
	.set_report = cs_set_report,
	.set_idle = cs_set_idle,
	.get_idle = cs_get_idle,
	.set_protocol = cs_set_protocol,
	.input_report_done = cs_input_report_done,
};

int usb_hid_consumer_register(void)
{
	int err;

	if (!device_is_ready(consumer_dev)) {
		LOG_ERR("%s not ready", consumer_dev->name);
		return -ENODEV;
	}

	err = hid_device_register(consumer_dev, consumer_report_desc,
				  sizeof(consumer_report_desc), &cs_ops);
	if (err != 0) {
		LOG_ERR("hid_device_register failed: %d", err);
		return err;
	}

	LOG_INF("[USB] Consumer HID 已注册 (%d B)", HID_CONSUMER_REPORT_SIZE);

	return 0;
}

void usb_hid_consumer_reset(void)
{
	atomic_set(&cs_ready, 0);
	atomic_clear_bit(&cs_inflight, 0);
	cs_cache = HID_CONSUMER_USAGE_NONE;
}
