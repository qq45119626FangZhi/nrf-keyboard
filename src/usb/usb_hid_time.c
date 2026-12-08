/*
 * usb_hid_time 实现：厂商自定义 HID 集合 + 8 字节时间输出报告。
 *
 * 收到报文后调用 clock_set_fields()，与 BLE CTS 完全同一条通路：
 * 校验 → 更新墙上时间 → 屏幕 1 s 内跟上 → 2 s 后防抖落盘 NVS。
 *
 * 注意：HID 回调跑在 USB 栈线程里，不能阻塞。clock_set_fields() 只做
 * 计算 + 一个延时工作的重排，满足要求。
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/class/usbd_hid.h>

#include "time/clock.h"
#include "usb/usb_hid_time.h"

LOG_MODULE_REGISTER(usb_hid_time, LOG_LEVEL_INF);

#define TIME_NODE		DT_NODELABEL(hid_time)
#define TIME_REPORT_ID		0x10
#define TIME_REPORT_LEN		8

static const struct device *const time_dev = DEVICE_DT_GET(TIME_NODE);

/*
 * 厂商自定义集合（Usage Page 0xFF00）：
 *   单个报告，Report ID 0x10，8 字节，Output。
 * 这个接口只有这一个报告，所以可以放心用 Report ID 而不会波及别的接口。
 */
static const uint8_t time_report_desc[] = {
	0x06, 0x00, 0xFF,	/* Usage Page (Vendor Defined 0xFF00) */
	0x09, 0x01,		/* Usage (0x01) */
	0xA1, 0x01,		/* Collection (Application) */
	0x85, TIME_REPORT_ID,	/*   Report ID (0x10) */
	0x09, 0x02,		/*   Usage (0x02) */
	0x15, 0x00,		/*   Logical Minimum (0) */
	0x26, 0xFF, 0x00,	/*   Logical Maximum (255) */
	0x75, 0x08,		/*   Report Size (8) */
	0x95, TIME_REPORT_LEN,	/*   Report Count (8) */
	0x91, 0x02,		/*   Output (Data,Var,Abs) */
	0xC0,			/* End Collection */
};

static void time_report_handle(const uint8_t *buf, size_t len)
{
	int year;
	int mon;
	int day;
	int hour;
	int min;
	int sec;
	int err;

	/*
	 * 中断 OUT 端点：主机会把 Report ID 放在第一个字节（共 9 B）；
	 * 控制管道 SET_REPORT：驱动已经把 ID 拆走，缓冲就是 8 B。
	 */
	if (len >= TIME_REPORT_LEN + 1 && buf[0] == TIME_REPORT_ID) {
		buf++;
		len--;
	}

	if (len < TIME_REPORT_LEN) {
		LOG_WRN("[USB] 时间报文长度 %u，需要 %d 字节",
			(unsigned int)len, TIME_REPORT_LEN);
		return;
	}

	year = (int)buf[0] | ((int)buf[1] << 8);	/* 小端 */
	mon = buf[2];
	day = buf[3];
	hour = buf[4];
	min = buf[5];
	sec = buf[6];
	/* buf[7] 保留 */

	err = clock_set_fields(year, mon, day, hour, min, sec);
	if (err != 0) {
		LOG_WRN("[USB] 主机时间非法，忽略: %04d-%02d-%02d %02d:%02d:%02d (err=%d)",
			year, mon, day, hour, min, sec, err);
		return;
	}

	LOG_INF("[USB] 主机下发时间: %04d-%02d-%02d %02d:%02d:%02d",
		year, mon, day, hour, min, sec);
}

/* 中断 OUT 端点收到数据（带 Report ID） */
static void time_output_report(const struct device *dev, const uint16_t len,
			       const uint8_t *const buf)
{
	ARG_UNUSED(dev);

	time_report_handle(buf, len);
}

/* 控制管道 SET_REPORT（不带 Report ID） */
static int time_set_report(const struct device *dev, const uint8_t type,
			   const uint8_t id, const uint16_t len,
			   const uint8_t *const buf)
{
	ARG_UNUSED(dev);

	if (type != HID_REPORT_TYPE_OUTPUT || len == 0) {
		return -ENOTSUP;
	}

	LOG_DBG("[USB] SET_REPORT id=0x%02x len=%u", id, (unsigned int)len);

	time_report_handle(buf, len);

	return 0;
}

static int time_get_report(const struct device *dev, const uint8_t type,
			   const uint8_t id, const uint16_t len,
			   uint8_t *const buf)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(type);
	ARG_UNUSED(id);
	ARG_UNUSED(len);
	ARG_UNUSED(buf);

	/* 时间只写不读：主机不需要回读 */
	return -ENOTSUP;
}

static const struct hid_device_ops time_ops = {
	.output_report = time_output_report,
	.set_report = time_set_report,
	.get_report = time_get_report,
};

int usb_hid_time_register(void)
{
	int err;

	if (!device_is_ready(time_dev)) {
		LOG_ERR("%s not ready", time_dev->name);
		return -ENODEV;
	}

	err = hid_device_register(time_dev, time_report_desc,
				  sizeof(time_report_desc), &time_ops);
	if (err != 0) {
		LOG_ERR("[USB] 时间接口注册失败: %d", err);
		return err;
	}

	LOG_INF("[USB] 时间接口已注册（Report ID 0x%02x，%d B 输出报告）",
		TIME_REPORT_ID, TIME_REPORT_LEN);

	return 0;
}
