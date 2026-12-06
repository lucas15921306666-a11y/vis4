# V9.2 — 5秒后，按住同一次 Power 自动三脉冲启动

基于 V9.1 的 Waveshare BSP / 原始网页版 UI 工程更新。**取消单独的第一次唤醒按压**。

## 新规则（默认 FAN_BRIDGE_LATCHED）

- ESP32 刚启动，首次按住 POWER：**3次 KEY 脉冲**（第一次唤醒 + 后面双击启动）。
- POWER 松开后 **未满5秒**再次按住：**2次 KEY 脉冲**（直接模拟双击启动）。
- POWER 松开后 **达到5秒**再次按住：**3次 KEY 脉冲**（唤醒 + 双击），**同一次 POWER 按住完成**，无需松开后再次按。
- POWER 提前松开：软件立即 OFF，取消尚未发出的启动脉冲；如果原驱动板已经启动，仍需模拟长按 KEY 停止，实际电机停止有约 1.1s 以上延迟。

**5秒从外部 POWER 松开的时刻开始计算**，而非原驱动板 1100ms 模拟长按停止完成时开始。

## 参数在哪里修改？

打开 `main/fan_board_config.h`：

```c
#define FAN_DRIVER_SLEEP_ASSUME_MS 5000 // 5秒；改3000=3秒，10000=10秒
#define FAN_DRIVER_WAKE_GUARD_MS 400   // 第1次唤醒脉冲与后续双击之间的等待
#define FAN_DRIVER_TAP_MS 20          // 每次短脉冲按下20ms
#define FAN_DRIVER_DOUBLE_GAP_MS 50   // 双击之间松开50ms
#define FAN_DRIVER_SETTLE_MS 20       // 档位指令后的settle 20ms
#define FAN_DRIVER_STOP_HOLD_MS 1100  // 运行后松开Power，原板长按停止
#define FAN_SCREEN_TIMEOUT_MS 60000  // 屏幕独立60秒息屏，**不是驱动板休眠**
```

## 关键时序

`OFF < 5s`：`ON 20ms → OFF 50ms → ON 20ms`。

`OFF ≥ 5s`：`ON 20ms（唤醒） → OFF 400ms → ON 20ms → OFF 50ms → ON 20ms`。

上述 OFF/ON 均指 **GPIO18 模拟原驱动板 KEY 的电平**，不是 ESP32 或电机主电源。按住 POWER 时才启动序列。若 Power 很快松开，程序会取消尚未发送的脉冲。

**注意：** `FAN_BRIDGE_NATIVE_HOLD` 模式因原驱动板单KEY限制，仍然是唤醒脉冲 + 持续保持 KEY，并不是三次短脉冲，且只能实际运行最高档。想让三挡真正切换，请用默认 `FAN_BRIDGE_LATCHED`；其物理停机不可能和松开 POWER 完全同步。

建议先断开电机和 KEY 回路，确认 ESP32 引脚波形，再实际连接。程序基于推定休眠时间，不含电机运行/原板睡眠反馈，不能保证原板识别成功。
