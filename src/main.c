#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <app_event_manager.h>

/* main 也是 CAF 模块：power manager 收到 main 的 READY 后才开始空闲倒计时 */
#define MODULE main
#include <caf/events/module_state_event.h>

#include "battery/battery.h"
#include "battery/charge_led.h"
#include "ble/ble_hid.h"
#include "ble/cts_time.h"
#include "core/keyboard_core.h"
#include "display/display_ui.h"
#include "hid/hid_led.h"
#include "keymap/kbd_matrix.h"
#include "leds/led_effect.h"
#include "keymap/keymap.h"
#include "keymap/knob.h"
#include "lowpower/watchdog.h"
#include "mode/mode.h"
#include "time/clock.h"
#include "usb/usb_device.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

int main(void)
{
    int err;

    /* CAF 事件总线必须先于任何事件发布者初始化 */
    err = app_event_manager_init();
    if (err != 0) {
        LOG_ERR("app_event_manager_init failed: %d", err);
        return err;
    }

    /*
     * 软件时钟：从 NVS 恢复上次的时间。必须在屏幕初始化之前，
     * 屏幕第一帧就要用它判断是否已校时。
     */
    clock_init();

    err = keymap_init();
    if (err != 0) {
        LOG_ERR("keymap_init failed: %d", err);
        return err;
    }

    err = kbd_matrix_init();
    if (err != 0) {
        LOG_ERR("kbd_matrix_init failed: %d", err);
        return err;
    }

    err = knob_init();
    if (err != 0) {
        LOG_ERR("knob_init failed: %d", err);
        return err;
    }

    /*
     * 键盘核心必须在 mode_init() 之前就绪：mode 上电会立刻发布
     * 第一条 mode_event，核心要能处理它（释放全部按键）。
     */
    err = keyboard_core_init();
    if (err != 0) {
        LOG_WRN("keyboard_core_init failed: %d", err);
    }

    /*
     * RGB 背光：按 “+” 键开关整条灯带。失败只降级（灯带不亮），
     * 不影响键盘 / USB / BLE 任何功能。
     */
    err = led_effect_init();
    if (err != 0) {
        LOG_WRN("led_effect_init failed: %d, RGB disabled", err);
    }

    /* NumLock 指示灯（临时借用 LED2）：未声明 GPIO 时只打日志 */
    err = hid_led_init();
    if (err != 0) {
        LOG_WRN("hid_led_init failed: %d, NumLock 只输出日志", err);
    }

    /*
     * 屏幕：显示时间/日期/星期/电量，息屏跟随 CAF 低功耗。
     * 必须在 battery_init 之前：电池模块初始化末尾会立刻发第一条状态事件，
     * 订阅者要已经就位。失败只降级（无显示），不影响键盘。
     */
    err = display_ui_init();
    if (err != 0) {
        LOG_WRN("display_ui_init failed: %d, display disabled", err);
    }

    /*
     * USB 复合设备必须在 mode_init() 之前：mode 上电会立刻发布第一条
     * mode_event，USB 层要能接住它决定是否使能。失败只降级为纯无线键盘。
     */
    err = usb_device_init();
    if (err != 0) {
        LOG_WRN("usb_device_init failed: %d, USB disabled", err);
    }

    /*
     * CTS（Current Time Service）：主机连上后可写入时间给屏幕校时。
     * bt_cts_init() 在 bt_enable 前后调用都安全，放在前面是为了不漏掉
     * 任何一次写入。失败只降级为“屏幕时间靠 NVS 走时”。
     */
    err = cts_time_init();
    if (err != 0) {
        LOG_WRN("cts_time_init failed: %d, BLE 校时不可用", err);
    }

    /*
     * BLE 栈与 HIDS 服务也必须在 mode_init() 之前：上电第一条 mode_event
     * 要能接住。失败只降级，BLE 档按键仍走默认 RTT 打印。
     */
    err = ble_hid_init();
    if (err != 0) {
        LOG_WRN("ble_hid_init failed: %d, BLE disabled", err);
    }

    /*
     * 充电指示灯（LED1）必须先于 battery_init：电池模块会在初始化末尾
     * 立即采样一次，订阅者要已经就位才能收到第一批状态事件。
     */
    err = charge_led_init();
    if (err != 0) {
        LOG_WRN("charge_led_init failed: %d, charging LED disabled", err);
    }

    /* 电池采集是辅助功能：失败只降级，不阻止键盘工作 */
    err = battery_init();
    if (err != 0) {
        LOG_WRN("battery_init failed: %d, battery monitor disabled", err);
    }

    /* 三模拨档检测：失败时降级为固定 USB 模式 */
    err = mode_init();
    if (err != 0) {
        LOG_WRN("mode_init failed: %d, defaulting to USB", err);
    }

    /*
     * 硬件看门狗放在所有初始化之后：settings_load / BLE 建链等步骤本身
     * 可能耗时较长，提前启动会把正常初始化误判为卡死。失败只降级。
     */
    err = watchdog_init();
    if (err != 0) {
        LOG_WRN("watchdog_init failed: %d, hang recovery disabled", err);
    }

    LOG_INF("keyboard bring-up ready");

    /* 应用初始化完成；CAF power manager 从此开始 30 秒空闲倒计时 */
    module_set_state(MODULE_STATE_READY);

    return 0;
}
0