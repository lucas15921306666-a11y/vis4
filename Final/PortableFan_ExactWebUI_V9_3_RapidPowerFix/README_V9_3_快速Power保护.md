# PortableFan V9.3 — 快速 Power 操作防乱档版

**本版修复 V9.2 在快速松开／再按 Power 时，驱动板挡位可能不同步的问题。** 修改基于 V9.2 的完整工程；最终网页版 240×240 UI、Waveshare V2 TCA9554 初始化、BO​​OT Fake 电量、PWR 调试界面、AXP2101 状态、IO41/IO42、GPIO18 MOSFET、三档循环均保留。

## 新的 Power 防抢占逻辑

- Power（IO41）按住满 **150ms**（消抖完成之后计时）才允许向原驱动板输出启动脉冲。短暂点按不会生成半套双击。
- 一旦开始启动双击，**两个短脉冲必须成对完成**。如果中途松开，ESP32 在完成双击后会安排长按关机，避免残留单次短按改变原驱动板挡位。
- Power 松开以后，若有可能已经运行，则关机请求会被**锁定**。在模拟长按关机 **1100ms** 完成之前，不允许下一个开机命令插队。
- 长按关机结束后，MOSFET 释放、等待 **400ms** 保护时间，然后才允许新的双击开机。如果这时 Power 仍然按住，就执行新的启动；如果已松开，就不再启动。
- 如果在首次唤醒的 **400ms** 间隔中松开又按下，新按下的请求不会沿用旧请求直接执行启动。
- 驱动板 **超过5秒**推定休眠，则下一次持续按住 Power 的启动使用 3 脉冲（唤醒一次、间隔400ms、双击两次）；5 秒以内为 2 脉冲。

## 可修改的参数

在 `main/fan_board_config.h`：

```c
#define FAN_DEBOUNCE_MS 35
#define FAN_POWER_ARM_MS 150                  // 新增：Power 防误触门槛
#define FAN_DRIVER_TAP_MS 20                  // 保留你的实测值
#define FAN_DRIVER_DOUBLE_GAP_MS 50          // 保留你的实测值
#define FAN_DRIVER_SETTLE_MS 20              // 保留你的实测值
#define FAN_DRIVER_STOP_HOLD_MS 1100         // 原板长按关机
#define FAN_DRIVER_STOP_RECOVERY_MS 400      // 新增：关机后静默保护间隔
#define FAN_DRIVER_SLEEP_ASSUME_MS 5000      // 5s 推定休眠阈值
#define FAN_DRIVER_WAKE_GUARD_MS 400         // 唤醒和启动双击间隔
```

**150ms 指软件识别 Power 按下之后的持续时间；因还有 35ms 按键消抖，用户实际感觉启动大约在按下后 185ms 开始。** 按键快速连按的响应会略慢，这是为了防止硬件命令交叠。

## 物理限制与安全

当前选择 `FAN_BRIDGE_LATCHED`：外部 Power 松开后，原驱动板仍需要 **1100ms 长按关机 + 400ms 释放保护**；无法做到电机瞬时停转。界面会立即进入请求的 OFF 状态，但不表示电机已停。调试页的 `Driver est.` 只是软件估计，不是转速反馈。

这套修复能避免**ESP32 自己交叠命令**，但不能保证原驱动板识别每一个 20ms 脉冲。若单个短脉冲实际被漏识别，挡位仍可能失去同步。要彻底确保一致，需要读取电机电流/转速作为反馈，或改为直接控制驱动板的速度输入。**不要在电机还在高速转动时反复进行压力测试；先断开风机负载或固定好设备、确保供电安全。**

## 烧录

在 VS Code 打开**直接包含** `CMakeLists.txt` 的文件夹：

```powershell
$env:IDF_TARGET = 'esp32s3'
idf.py build
idf.py -p COM5 flash monitor
```

不需要再次 `set-target`（如果新解压目录尚未配置过目标，可先运行一次 `idf.py set-target esp32s3`）。

## 推荐验证

1. 保持 Power 松开，开启串口监视器。确认屏幕正常显示；检查 GPIO18 的 MOSFET 模块接法。
2. Power 点按不足约 185ms：不应触发 MOSFET 启动脉冲。
3. Power 持续按住：待三脉冲或双脉冲完成，风机进入预计运行挡位。
4. 松开 Power 并在不足 1 秒内再次按住：串口应先出现 `Queued STOP` / `Long STOP finished` / `STOP guard complete`，然后才有新 `double-click START`。
5. 在不同的 ECO / NORMAL / BOOST 目标下重复测试；对照风机实际风量确认没有漏短按。

## 验证范围

已用 **直接从本版 main.c 提取的实际驱动状态机** 做 GCC 主机测试，覆盖：极短按、睡眠后三脉冲、提前松开唤醒、双击中途松开、关机期间重按、模拟三档、两种 bridge 模式。没有连接你的实际 ESP-IDF 编译环境和风扇驱动板；最终编译和实物可靠性仍需测试。

