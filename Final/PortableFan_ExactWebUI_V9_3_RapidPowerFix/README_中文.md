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

---

## 上一版完整说明（参考）

# Portable Fan V9.2 — POWER 一次按住自动唤醒并启动 / MODE 三挡循环

基于 **PortableFan Exact WebUI V8 Debug FakeSOC** 的原始 C 代码修改。保留用户上传的 `KeyboardFan_React(1).zip` 对应的 `web_assets.h`、240×240 居中显示、Waveshare V2 CO5300/TCA9554 复位、AXP2101 电池调试、假电量、屏幕触摸唤醒和 60 秒熄屏。

## 一、确定的新交互

| 动作 | 软件状态 / UI |
|---|---|
| 外接 POWER（GPIO41）按住 | 请求 RUN（不再区分 A 短按/长按） |
| 外接 POWER（GPIO41）松开 | 立即把软件状态设为 OFF，Fake 电量计时暂停 |
| POWER 松开未满 5 秒时再次按住 | **同一次按住中发送两次 20ms 短脉冲**，间隔 50ms，模拟双击开机 |
| ESP32 刚开机，或POWER 松开达到 5 秒后再次按住 | **同一次按住中自动发送三次脉冲**：20ms 唤醒 → 等待 400ms → 20ms → 间隔 50ms → 20ms，无需重新按 |
| POWER 在等待唤醒时松开 | 取消未发送的两次启动脉冲，风扇保持 OFF |
| 外接 MODE（原 BOOST 按钮，GPIO42）每按一下 | ECO → NORMAL → BOOST → ECO；按下沿触发一次，长按不重复 |
| 风扇 OFF 时按 MODE | 预选下一次启动的挡位，不启动风扇 |
| 屏幕轻触 | 唤醒屏幕，不操作风扇 |
| 60 秒无触摸或按键操作 | 亮度设为 0，ESP32 / 驱动逻辑继续运行 |
| 板载 BOOT 短按 | Fake 风扇电量 99 → 22 → 10 → 99 |
| 板载 PWR 短按 | 打开 / 关闭独立调试页；BOOT 长按 1.5 秒为备用入口 |

**重要：GPIO41/42 是外部两个按钮，不是板载 PWR/BOOT。** 每枚常开按钮一端接各自 GPIO，另一端接 ESP32 GND，内部上拉使松开 HIGH、按下 LOW。

## 二、必须理解的原驱动板硬件限制

根据你在历史对话中实测/确认的原板行为：

1. 从 OFF 双击 KEY → 正常开机（进入三挡循环）。
2. 运行时短按 KEY → 切换三挡，长按 KEY → 关机。
3. 从 OFF 长按 KEY → **按住时最高挡临时运行**，松开 KEY → 停止。
4. 长时间 OFF 后可能进入低功耗休眠；首次单击 KEY 先唤醒。

**只有一条 KEY 线 + 一个 MOSFET，无法同时实现**“POWER 松开立即物理停机”和“POWER 按住期间 MODE 在三种物理风速间切换”。这是原驱动板状态机的限制，而不是 ESP32 程序不够快。

本工程提供两种互斥的桥接模式，在 `main/fan_board_config.h` 中选择：

### 方案 1：默认 `FAN_BRIDGE_LATCHED`（优先实际三挡调节）

```c
#define FAN_DRIVER_BRIDGE_MODE FAN_BRIDGE_LATCHED
```

- POWER 一次按住：如果驱动板 OFF 未超过 5 秒，发送两次 20ms 按键脉冲，50ms 松开间隔。
- 如果驱动板被推测休眠（初始上电或 POWER 松开超过 5 秒），同一次 POWER 按住先发送 20ms 唤醒脉冲，等待 `FAN_DRIVER_WAKE_GUARD_MS=400` ms，再发送两次 20ms 启动脉冲（两次间隔 50ms），**无需松开重按**。
- 如果在唤醒或双击序列完成前松开 POWER，程序不再发送剩余的启动脉冲；原板未提供实际运行反馈，不能保证每次序列都被接受。
- MODE 按下：ESP32 通过短按次数使原驱动板从 ECO → NORMAL → BOOST → ECO。按当前固件假定原板双击后初始挡为 ECO。
- POWER 松开：软件立即 OFF；但**原驱动板要收到约 1100ms 的长按关机指令才能物理停机**，所以真实电机不会立刻停。这个延迟无法只靠改参数消除。

### 方案 2：`FAN_BRIDGE_NATIVE_HOLD`（优先实际松开即停止）

```c
#define FAN_DRIVER_BRIDGE_MODE FAN_BRIDGE_NATIVE_HOLD
```

- 如果推测原板休眠，同一次 POWER 按住先发一次唤醒脉冲，等待 400ms 后持续模拟原 KEY 按住（原生最高档）。此方案不是三次短脉冲，不支持真实三挡。
- 原驱动板会在自身长按阈值达到后以**最高挡**运行，POWER 松开（输入消抖后）立即释放 KEY，电机随原板停机。
- MODE 仍可以切换屏幕上的 ECO/NORMAL/BOOST 和模拟电量消耗速率，**但不能实际切换原电机挡位**，因为同一 KEY 已经被持续短接。

### 如果需要全部功能都在实际电机上成立

必须额外获得独立的电机运行使能和速度控制通道（例如经验证的驱动 PWM/使能输入），或更换支持独立 RUN / SPEED 控制的驱动器。不能把功率 MOSFET 的 VIN/OUT 随意跨接原按钮或直接串入 2S 电机主供电；需要按额定电流、启动峰值、续流/保护设计后再接线。

## 三、保持不变的引脚

| 功能 | ESP32-S3 GPIO |
|---|---|
| POWER 外部按钮 | GPIO41 → 按钮 → GND |
| MODE 外部按钮 | GPIO42 → 按钮 → GND |
| Ceksezx 模块控制 | GPIO18 → 1kΩ → 模块 PWM；ESP GND → 模块 PWM GND |
| 原板 KEY | 原 MOSFET 低侧短接回路；须验证 KEY 对原板 GND 约 5V 且可安全共地 |
| 旧电池 ADC | GPIO17，**当前禁用**，主界面电量为 Fake |
| 板载 BOOT | GPIO0；假电量测试与调试入口 |
| 板载 PWR | AXP2101 按键事件；调试页入口 |

GPIO41/42 可能与板载 SD/音频信号复用。此工程没有主动初始化 SD 音频；仍需核对 V2 PCB 丝印与功能占用。

## 四、参数与睡眠策略

`main/fan_board_config.h`：

```c
#define FAN_DRIVER_TAP_MS 20
#define FAN_DRIVER_DOUBLE_GAP_MS 50
#define FAN_DRIVER_SETTLE_MS 20
#define FAN_DRIVER_STOP_HOLD_MS 1100
#define FAN_DEBOUNCE_MS 35
#define FAN_DRIVER_SLEEP_ASSUME_MS 5000  // POWER松开后超过多久追加唤醒脉冲
#define FAN_DRIVER_WAKE_GUARD_MS 400     // 唤醒脉冲和双击开机之间的等待时间
#define FAN_SCREEN_TIMEOUT_MS 60000    // 屏幕无操作熄屏时间，独立计时
```

`FAN_DRIVER_SLEEP_ASSUME_MS=5000`（从 POWER 松开开始计时，5s 后假定原板又休眠）是**待实测参数**，不是原板官方规格。程序没有读取原驱动板睡眠状态，因此只能按软件计时推断。重启 ESP32 时也会默认第一次按住 POWER 发送三次脉冲（唤醒 + 双击），**不再要求单独的唤醒按压**。若原板实际休眠时间不同，应实测调整。

已经删除旧版 `FAN_FIRST_A_CLICK_WAKES_DRIVER` 开关；同一次 POWER 按住会自动完成唤醒和双击启动，无需再次按下。

## 五、Fake 主风扇电量 / ESP32 电池

- 主界面 Fake SOC：BOOST 连续逻辑运行 180s 从 99% 变 0%，NORMAL 0.65×，ECO 0.35×；仅在软件 `POWER held` 时扣电（并不能检测电机是否真实旋转）。
- 板载 BOOT 重设 Fake 99% → 22% → 10%，维持原逻辑。
- 调试页独立显示 AXP2101 单节电池电压、芯片估算 SOC、是否充电、USB 输入；仍维持原来的 **50mA** 软件充电配置。
- LP401730 150mAh 安全：连接电池前核实 1S 接口极性、电芯最大充电电流与保护板；固件不能保证上电前 AXP2101 充电电流一定安全。

## 六、建议的测试顺序

1. **先断开电机/原驱动板 KEY 输出**，把 `FAN_ENABLE_MOSFET_KEY` 暂时设为 `0`。USB 供 ESP32，观察 V9.2 界面：第一次 POWER 按住即 RUN，松开 READY，MODE 三挡循环；调试页确认 POWER / Mode；BOOT Fake、电池状态等不变。
2. 有确认安全的 MOSFET/KEY 电路后，改回 `FAN_ENABLE_MOSFET_KEY 1`。先用串口与万用表检查 KEY 脉冲。
3. 默认 LATCHED 桥接下观察：同一次按住中自动唤醒再双击开机，MODE 实际三挡循环，POWER 松开后会有约 1.1s 以上停机延迟。
4. 若要验证原板原生“松开即停”，改为 `FAN_BRIDGE_NATIVE_HOLD`，重编译；注意电机将始终以 HIGH 运行，MODE 只改 UI。
5. 控制输出没有电机运行反馈，串口 `Driver est.` 只是预测；**不要以屏幕显示 OFF 代替实际电机停转确认**。

## 七、ESP-IDF 5.5.6 编译烧录

在 Windows 的项目根目录执行：

```powershell
$env:IDF_TARGET = "esp32s3"
# 仅新工程首次需要 set-target；后续修改不必重复
idf.py set-target esp32s3
idf.py build
idf.py -p COM5 flash monitor
```

此工程保留原 Waveshare V2 BSP + TCA9554 显示初始化。已经使用本地 clang 对桥接状态机两种模式进行语法与时序模拟测试，**未在你的 Windows ESP-IDF/实物驱动板上完成整套编译与运行验证**。
