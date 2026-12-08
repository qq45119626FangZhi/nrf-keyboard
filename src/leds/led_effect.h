/*
 * led_effect：RGB 背光开关（+ 键切换，CAF）。
 *
 * 上电不点灯；按数字键盘 “+” 点亮整条灯带，再按一次熄灭并断开 5 V 轨。
 * 只读取 key_event 做判断，不消费事件，键盘 / BLE / USB 通信不受影响。
 *
 * 必须在 app_event_manager_init() 之后调用。
 */

#ifndef LEDS_LED_EFFECT_H_
#define LEDS_LED_EFFECT_H_

int led_effect_init(void);

#endif /* LEDS_LED_EFFECT_H_ */
