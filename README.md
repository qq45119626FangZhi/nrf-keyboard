# fangzhi 直播控制键盘

基于 Nordic nRF52840 与 nRF Connect SDK (NCS) v3.2.3 的蓝牙 HID 小键盘固件。设备以标准 BLE HID 键盘 / Consumer Control 身份接入手机，将 18 个小键盘按键与 EC11 旋钮编码为 Android `KeyEvent`，由直播 App 映射为前景图、摄像头、背景视频、音量及功能场景的快捷操作。固件支持 USB / 2.4G / BLE 三模拨档，当前主要使用 BLE 链路。

## 1. 项目背景

手机直播场景中，主播需要频繁切换背景视频与分组、调整前景贴片位置、控制摄像头构图与音量。触屏操作会打断直播节奏，因此本项目采用一枚蓝牙小键盘加旋钮实现盲操作：

- **固件侧**：nRF52840 采集 6×4 矩阵与 EC11 旋钮，编码为标准 HID 键盘 / Consumer 报告。
- **手机侧**：直播 App 收到 `KEYCODE_NUMPAD_*` 等键码后，按“锁定态 / 非锁定态”两套语义执行直播间动作。
- **传输侧**：BLE HID，Just Works 配对、单设备绑定、NVS 持久化；60 秒无操作自动停止广播以省电。

## 2. 功能特性

- **18 键小键盘**：数字 `0`–`9`、`/ * - + . Enter`、`NumLock`、`ESC`，键位定义在设备树 `keymap0` 中。
- **EC11 旋钮**：按下为 Consumer Mute；旋转在 USB/BLE 档调节音量，2.4G 档保留为滚轮。
- **BLE HID**：HIDS 键盘 + Consumer 报告、BAS 电量、DIS 设备信息；广播包含完整设备名 `fangzhi-keyboard`；连接参数快档 15–30 ms、慢档 30–50 ms。
- **三模拨档**：USB / 2.4G / BLE，模式事件由 `mode` 模块发布。
- **状态反馈**：WS2812 RGB 灯效，ST7789 屏幕显示时间 / 电量 / 蓝牙状态。
- **电源管理**：CAF 30 秒空闲低功耗、电池 ADC 采样、IP5306 充电指示、硬件看门狗。
- **时间同步**：BLE CTS 校时；USB HID Report ID `0x10` 主机校时工具 `tools/usb_time_sync.py`。
- **报告格式**：1 字节修饰键 + 128 位 Usage 位图，Report Protocol 17 字节、Boot Protocol 8 字节。

## 3. 硬件与键位

| 部件 | 说明 |
| --- | --- |
| MCU | nRF52840，自定义板 `keyboard/nrf52840`（vendor: `fangzhi`） |
| 按键 | 6×4 矩阵，实际启用 18 键；键值唯一来源为 `boards/fangzhi/keyboard/keyboard.dts` |
| 旋钮 | EC11 正交编码器，按下为按键 |
| 灯效 | WS2812B，SPI 驱动 |
| 屏幕 | ST7789V，SPI 驱动，5×7 字体 |
| 电源 | SAADC 电池采样 + IP5306 充放电管理 |
| 其他 | 三模拨档开关、充电指示灯、J-Link / nrfutil / pyOCD 烧录支持 |

固件侧键值映射（`src/core/hid_keymap.c`）：

| 物理键 | Zephyr input 键码 | HID Usage |
| --- | --- | --- |
| `0`–`9` | `INPUT_KEY_KP0`–`INPUT_KEY_KP9` | `HID_KEY_KP_0`–`HID_KEY_KP_9` |
| `/` | `INPUT_KEY_KPSLASH` | `HID_KEY_KPSLASH` |
| `*` | `INPUT_KEY_KPASTERISK` | `HID_KEY_KPASTERISK` |
| `-` | `INPUT_KEY_KPMINUS` | `HID_KEY_KPMINUS` |
| `+` | `INPUT_KEY_KPPLUS` | `HID_KEY_KPPLUS` |
| `.` | `INPUT_KEY_KPDOT` | 自定义 `HID_KEY_KP_DOT 99`（Usage `0x63`） |
| `Enter` | `INPUT_KEY_KPENTER` | `HID_KEY_KPENTER` |
| `NumLock` / `ESC` | `INPUT_KEY_NUMLOCK` / `INPUT_KEY_ESC` | 对应 HID Usage |

## 4. 手机端按键功能映射

下表按直播 App 侧 `onKeyDown()` 逻辑整理。`isLockOn` 是 App 维护的锁定状态：锁定后小键盘区用于**场景控制**，未锁定时用于**播放与菜单**。500 ms 内连击 3 次会触发多画面显示 / 隐藏。

### 4.1 前景图控制

| 按键 | 动作 |
| --- | --- |
| `Shift + 9`（keyCode 16） | 前景图上移 `moveProduct(DIR_UP)` |
| `Shift + 0`（keyCode 7） | 前景图下移 `moveProduct(DIR_DOWN)` |
| `=` / 小键盘 `=` | 短按：显示 / 隐藏前景图 `showHideAd()`；长按：前景图位置复位 `moveProductInit()` |
| 小键盘 `/` | 上一张前景图 `pre()` |
| 小键盘 `*` | 下一张前景图 `next()` |

### 4.2 绿幕与画面切换

| 按键 | 锁定态 | 非锁定态 |
| --- | --- | --- |
| 小键盘 `.` | 切换绿幕 `CUTOUT_0` | `onBgPlay()` |
| `VOLUME_MUTE`（遥控器） | 切换键盘绿幕 `switchKeyBroadCutout()` | 同左 |
| `FORWARD_DEL` | 切换绿幕 `CUTOUT_0` | 同左 |
| `Del` | 下一功能页 `onChangeNextTab()` | 显示 / 隐藏功能菜单 `showHideMenu()` |

### 4.3 音量与播放

| 按键 | 锁定态 | 非锁定态 |
| --- | --- | --- |
| 小键盘 `0` | 切换背景声音 `changeBgVolume()` | 单击播放 / 暂停；500 ms 内三击显示多画面 `showMulti(true)` |
| `Insert` | 切换背景声音 `changeBgVolume()` | 播放 / 暂停 `playOrPauseMusic()` |
| 小键盘 `1` | 摄像头左下移动 | 500 ms 内三击隐藏多画面 `showMulti(false)` |
| 旋钮（固件层） | Consumer `VOL_UP` / `VOL_DOWN` | 同左 |

### 4.4 背景组与视频切换

| 按键 | 锁定态 |
| --- | --- |
| 小键盘 `4` | 上一组 `preGroup()` |
| 小键盘 `6` | 下一组 `nextGroup()` |
| 小键盘 `2` | 下一视频 `next()` |
| 小键盘 `8` | 上一视频 `pre()` |
| `ZOOM_OUT`（遥控器） | 下一视频 `next()` |
| `ZOOM_IN`（遥控器） | 上一视频 `pre()` |

### 4.5 摄像头控制（锁定态）

| 按键 | 动作 |
| --- | --- |
| 小键盘 `7` | 摄像头移至左上 `DIR_UP_LEFT` |
| 小键盘 `9` | 摄像头移至右上 `DIR_UP_RIGHT` |
| 小键盘 `1` | 摄像头移至左下 `DIR_DOWN_LEFT` |
| 小键盘 `3` | 摄像头移至右下 `DIR_DOWN_RIGHT` |
| 小键盘 `5` | 摄像头回屏幕中心 `resetCamera()` |
| 小键盘 `Enter` | 摄像头恢复原始状态 `resetCamera()` |
| 小键盘 `-` | 缩小摄像头 |
| 小键盘 `+` | 放大摄像头 |
| `Tab` | 切换前后摄像头 `changeCameraAuto()` |

### 4.6 固件键位与 App 键码的对应关系

- 小键盘 `0`–`9`、`/ * - + . Enter` 分别对应 Android `KEYCODE_NUMPAD_0`–`KEYCODE_NUMPAD_9`、`KEYCODE_NUMPAD_DIVIDE / MULTIPLY / SUBTRACT / ADD / DOT / ENTER`，由本固件直接发送。
- `KEYCODE_TAB / DEL / INSERT / ZOOM_IN / ZOOM_OUT / VOLUME_MUTE / FORWARD_DEL` 以及数字行 `Shift+9 / Shift+0` 由 App 侧其他输入入口（遥控器或外接键盘）提供，固件 18 键不直接覆盖。
- 旋钮按下映射为 Consumer `MUTE`（`src/core/keyboard_core.c`），旋转走音量 / 滚轮。

## 5. 固件架构

`src/main.c` 只负责初始化编排：CAF 事件总线与时钟 → keymap / 矩阵 / 旋钮 / 键盘核心 → 灯效 / HID LED / 屏幕 / USB / CTS / BLE → 充电灯 / 电池 / 三模拨档 / 看门狗，最后置 `MODULE_STATE_READY` 并启动 30 秒空闲倒计时。部分辅助模块初始化失败只降级，不阻断键盘主功能。

按键数据流：

```text
矩阵 / 旋钮 → key_event → keyboard_core（状态机 + 修饰键 + Usage 位图）
            → hid_encode（17 B Report） → send_scheduler → BLE HIDS 或 USB HID
```

| 目录 | 职责 |
| --- | --- |
| `src/keymap/` | 6×4 矩阵映射、输入事件、旋钮正交解码、矩阵诊断；键位以 DTS 为唯一来源 |
| `src/core/` | 按键状态机、HID 报告定义、键码转 Usage、报告编码与发送调度 |
| `src/hid/` | HID LED / NumLock 状态、主机命令事件，隔离传输层与业务层 |
| `src/leds/` | WS2812B 驱动、灯效、长按切换事件 |
| `src/usb/` | USB Device Next 复合设备：键盘 HID、Consumer HID、时间 HID、CDC ACM |
| `src/ble/` | BLE HIDS 传输、CTS 蓝牙校时 |
| `src/lowpower/` | CAF 低功耗唤醒、状态日志、硬件看门狗 |
| `src/battery/` | SAADC 电量采集、IP5306 状态与充电指示 |
| `src/mode/` | USB / 2.4G / BLE 三模拨档检测并发布 `mode_event` |
| `src/time/` | 软件实时时钟，CTS 校时与 NVS 持久化 |
| `src/display/` | ST7789V 驱动、字体、时间 / 电量 / 蓝牙 UI |
| `tools/` | 主机侧 USB HID 校时工具 `usb_time_sync.py` |
| `src/doc/` | 12 份子系统设计与验证文档 |

## 6. BLE HID 说明

- 设备名：`fangzhi-keyboard`（`prj.conf:88`），广播包内直接携带完整名称。
- 服务：HIDS（Report ID 1 键盘、2 Consumer、3 LED 输出）、BAS、DIS。
- 配对：`BT_SMP` + `BONDABLE`，`BT_MAX_PAIRED=1`，HIDS 默认要求加密；连接后请求 `BT_SECURITY_L2`（Just Works）；绑定与 CCC 通过 Settings + NVS 持久化。
- 广播：可连接广播，60 秒无操作自动停止；按键或旋钮可重新唤醒广播窗口。
- 连接参数：快档 15–30 ms / latency 0 / supervision 4 s；慢档 30–50 ms / latency 4 / supervision 5 s（CAF 挂起时使用）。
- 报告描述符：键盘为 1 字节修饰键 + 128 位 Usage 位图，Consumer 为 16 位 Usage 数组。

## 7. 开发环境与构建

**环境**：NCS v3.2.3，本机安装目录 `D:\C_Project_IDE\nRF`（SDK 在 `v3.2.3`，工具链在 `toolchains`），VS Code + nRF Connect 扩展。

nRF Connect 通过 CMake 包注册表发现 SDK；若从旧路径迁移过安装目录，需确认：

```powershell
D:\C_Project_IDE\nRF\nrfutil.exe sdk-manager config install-dir set "D:\C_Project_IDE\nRF"
D:\C_Project_IDE\nRF\nrfutil.exe sdk-manager list
D:\C_Project_IDE\nRF\nrfutil.exe sdk-manager sdk register v3.2.3 --install-dir "D:\C_Project_IDE\nRF" --sdk-path "D:\C_Project_IDE\nRF\v3.2.3"
```

**构建**（必须在 nRF Connect 环境中执行；项目未启用 MCUboot，须带 `--no-sysbuild`）：

```bash
west build -b keyboard/nrf52840 --no-sysbuild -- \
  -DBOARD_ROOT=F:/C202606/project/nrf/keyboard -DSNIPPET=rtt-console
```

全量重建：

```bash
west build -d build . --pristine --no-sysbuild \
  --board keyboard/nrf52840 -- -DBOARD_ROOT=f:/C202606/project/nrf/keyboard
```

**烧录**：

```bash
west flash
west flash --erase   # 全擦除，清除绑定信息
```

**主机校时**（可选）：

```bash
pip install hidapi
python tools/usb_time_sync.py --once
```

## 8. 注意事项

- 构建请使用 nRF Connect 面板的 **Pristine Build** 或上述 `west` 命令；不要用 VS Code CMake Tools 的 MinGW 工具包配置，否则 `find_package(Zephyr)` 会失败。
- `prj.conf` 中 DIS 的 PnP VID/PID 仍为 Zephyr 占位值（`0x2FE3 / 0x0001`），量产前需替换。
- 项目未启用 sysbuild / MCUboot，烧录目标为 `build/zephyr/zephyr.hex`。
- 2.4G 档旋钮行为为滚轮，与 USB/BLE 档的音量调节不同。
- 日志通过 RTT 输出（`SNIPPET=rtt-console`）。

## 9. 相关文档

- `开发文档.md`：NCS 环境搭建、板级包创建、Zephyr / CAF 概念与开发调试记录。
- `src/doc/BLE_HID.md`：BLE HID 设计与环境变量说明。
- `src/doc/三模切换.md`、`USB_HID.md`、`矩阵按键.md`、`旋钮编码器.md`、`低功耗唤醒.md`、`电源电池管理.md`、`RGB状态灯.md`、`屏幕.md`、`看门狗.md`、`硬件连接.md`、`整体规划.md`。
