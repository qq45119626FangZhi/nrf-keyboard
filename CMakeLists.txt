cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(keyboard)

target_include_directories(app PRIVATE src)

target_sources(app PRIVATE
	src/main.c
	src/keymap/kbd_matrix.c
	src/keymap/keyevent.c
	src/keymap/keymap.c
	src/keymap/knob.c
	src/keymap/knobevent.c
	src/keymap/matrix_diag.c
	src/core/hid_keymap.c
	src/core/hid_encode.c
	src/core/send_scheduler.c
	src/core/keyboard_core.c
	src/hid/hid_led_event.c
	src/hid/hid_led.c
	src/hid/hid_host_command_event.c
	src/leds/led_hw.c
	src/leds/led_effect.c
	src/leds/led_toggle_event.c
	src/usb/usb_hid_keyboard.c
	src/usb/usb_hid_consumer.c
	src/usb/usb_hid.c
	src/usb/usb_hid_time.c
	src/usb/usb_device.c
	src/ble/ble_hid.c
	src/lowpower/key_wakeup.c
	src/lowpower/power_state_logger.c
	src/lowpower/watchdog.c
	src/battery/battery.c
	src/battery/battery_event.c
	src/battery/charge_led.c
	src/battery/ip5306.c
	src/mode/mode.c
	src/mode/mode_event.c
	src/time/clock.c
	src/ble/cts_time.c
	src/display/st7789.c
	src/display/font.c
	src/display/display_ui.c
)
