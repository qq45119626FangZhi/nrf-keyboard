/*
 * keyboard_core：键盘核心模块。
 *
 * 订阅模式、按键、旋钮三类事件，维护按键状态并生成 HID 报告，
 * 再交给 send_scheduler 发送。传输层（USB / 将来 BLE、2.4G）通过
 * send_scheduler 的 sink 注入，本模块不依赖任何具体传输层；
 * 主机命令经 hid_host_command_event 广播给本模块（只记录，应答在传输层）。
 */

#ifndef CORE_KEYBOARD_CORE_H_
#define CORE_KEYBOARD_CORE_H_

/*
 * 初始化键盘核心：初始化发送调度层并开始接收事件。
 *
 * 必须在 app_event_manager_init() 之后、mode_init() 之前调用，
 * 保证上电时的第一条 mode_event 不会在调度层就绪前被处理。
 */
int keyboard_core_init(void);

#endif /* CORE_KEYBOARD_CORE_H_ */
