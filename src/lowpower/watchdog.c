/*
 * watchdog：nRF52840 硬件看门狗。
 *
 * 设计要点：
 *   - 超时 8 s，每 2 s 喂一次（定时工作在系统工作队列上）；
 *   - 喂狗不依赖按键/事件，空闲、CAF 挂起（低功耗）期间照常喂，
 *     只有“系统工作队列停摆”才会断粮 → 超时复位；
 *   - 调试器暂停 CPU 时暂停计数（WDT_OPT_PAUSE_HALTED_BY_DBG），
 *     避免 RTT 断点/单步调试被 8 s 复位打断；
 *   - CPU 睡眠期间继续计数（不传 WDT_OPT_PAUSE_IN_SLEEP）：
 *     CAF 挂起后仍能守住死锁。代价只是每 2 s 一次极短的唤醒，
 *     相对 BLE 连接间隔（15–50 ms）可以忽略。
 *
 * 注意：nRF WDT 一旦启动就只能靠复位停止，所以这里是“最后一道防线”，
 * 不提供运行时关闭接口；喂狗间隔必须明显小于超时，给工作队列留余量。
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/logging/log.h>

#include "lowpower/watchdog.h"

LOG_MODULE_REGISTER(watchdog, LOG_LEVEL_INF);

/* 超时 8 s，喂狗 2 s：容忍工作队列短时忙（NVS 擦写百毫秒级） */
#define WDT_TIMEOUT_MS		8000
#define WDT_FEED_INTERVAL_MS	2000

static const struct device *const wdt_dev = DEVICE_DT_GET(DT_NODELABEL(wdt0));

static struct k_work_delayable feed_work;

/* < 0 表示尚未成功启动 */
static int wdt_channel = -1;

static void feed_work_handler(struct k_work *work)
{
	int err;

	ARG_UNUSED(work);

	err = wdt_feed(wdt_dev, wdt_channel);
	if (err != 0) {
		/* 喂狗失败本身就是异常：让日志留下证据，超时后照常复位 */
		LOG_ERR("[WDT] 喂狗失败: %d", err);
	}

	(void)k_work_reschedule(&feed_work, K_MSEC(WDT_FEED_INTERVAL_MS));
}

int watchdog_init(void)
{
	struct wdt_timeout_cfg cfg = {
		.window = {
			.min = 0,
			.max = WDT_TIMEOUT_MS,
		},
		.callback = NULL,
		.flags = WDT_FLAG_RESET_SOC,
	};
	int err;

	if (wdt_channel >= 0) {
		return 0;
	}

	if (!device_is_ready(wdt_dev)) {
		LOG_ERR("[WDT] WDT 设备未就绪");
		return -ENODEV;
	}

	wdt_channel = wdt_install_timeout(wdt_dev, &cfg);
	if (wdt_channel < 0) {
		err = wdt_channel;
		wdt_channel = -1;
		LOG_ERR("[WDT] 安装超时失败: %d", err);
		return err;
	}

	/*
	 * 只暂停“调试器 halted”这一种情况；睡眠期间继续计数，
	 * 这样低功耗下的死锁同样能复位。
	 */
	err = wdt_setup(wdt_dev, WDT_OPT_PAUSE_HALTED_BY_DBG);
	if (err != 0) {
		LOG_ERR("[WDT] 启动失败: %d", err);
		wdt_channel = -1;
		return err;
	}

	k_work_init_delayable(&feed_work, feed_work_handler);

	/* 计数器从 wdt_setup 开始走，先立即喂一次再排下一次 */
	err = wdt_feed(wdt_dev, wdt_channel);
	if (err != 0) {
		LOG_ERR("[WDT] 首次喂狗失败: %d", err);
		wdt_channel = -1;
		return err;
	}

	(void)k_work_reschedule(&feed_work, K_MSEC(WDT_FEED_INTERVAL_MS));

	LOG_INF("[WDT] 硬件看门狗已启动：超时 %d ms，每 %d ms 喂狗"
		"（睡眠期间继续计数，调试暂停时暂停）",
		WDT_TIMEOUT_MS, WDT_FEED_INTERVAL_MS);

	return 0;
}
