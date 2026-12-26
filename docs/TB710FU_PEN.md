# TB710FU 手写笔诊断与复测

**轻点和原生双击仍未通过。** 本轮在一台 12 GiB 设备上，5 次轻点均有 HID 按下与松开，前台测试窗收到 0 次。5 次普通点按均到达前台，拖动成功，双击未被 AppKit 识别。按下计数、窗口点击、压力和倾角需要分别验收。以下改动覆盖报文、按键边沿、掌触和状态显示，不能据此认为轻点已经可用。

手写笔通过 NT36532 和触屏共用 SPI。内核启动触控线程后会按 `kern.tb710fu_pen` 的设置发送笔支持命令，默认开启。亮屏、待机恢复和触屏固件重载成功后重新应用当前设置。HID 设备名为 `TB710FU Stylus`。

## 笔接管已有触点

手指按下、虚拟触控板拖动或键盘触点还在时，笔的首帧可能直接带有压力。先取消旧触点、释放指针和触控板按键，再提交笔报告。首次释放失败时只对未释放的输入立即重试一次。仍失败时保留掌触屏蔽，等待下一帧，不能把过期按下补到悬停或离开帧。

复测时分别在直触、绝对鼠标、双路、触控板四种模式下按住一个手指后落笔。对比直接轻点与先悬停再按下，核对窗口是否漏点或产生误拖。成功的 HID 报告顺序不能代替 AppKit 收到的点击。

## 读取状态

```sh
sysctl -n kern.tb710fu_pen_status
```

该节点只读。返回一行空格分隔的 `key=value`，包含末尾 NUL，最多 896 字节。读取只访问缓存，不唤醒触屏、不访问 SPI，不导出坐标、笔序列号或原始报文。各字段独立采样，状态变化瞬间可再读一次。计数器为本次启动以来的 32 位无符号数。

| 字段 | 如何判断 |
| --- | --- |
| `enabled` | 用户指定的开关，1 开启，0 关闭。 |
| `pending`, `attempts` | 1 表示等待线程处理或等待控制器应答。次数指当前或最近一轮命令的发送尝试，最多 5 次。灭屏时命令可等待亮屏。 |
| `ack`, `rc` | `-1/-1` 表示尚未完成，`1/0` 表示控制器已确认设置，包括确认关闭。确认命令不能证明笔已连接。`ack=0` 时，`rc=-5` 表示 SPI 故障，`-110` 表示等不到确认，`-42` 表示固件恢复尚未成功。 |
| `touch_ready`, `fw`, `hid_ready` | 触控线程启动标记、最近读取的固件版本十进制值、笔 HID 设备和报告缓冲区可用标记。 |
| `mode_event`, `mode_frames` | 最近一次固件模式通知和通知包数量。-1 为未收到，0 为退出，1 为检测到笔，2 为进入笔模式。通知可能重复，与当前是否悬停分开判断。 |
| `samples`, `frames`, `age_ms` | 解码到的有效在场采样数、成功交给 HID 的不同在场报告数、最近有效采样距今毫秒数。未收到时年龄为 -1。稳定悬停可只增加 `samples`。合成松键和离开不计入 `frames`。 |
| `in_range`, `tip`, `buttons` | 最近成功提交的 HID 状态。悬停时为 1、0，落笔时为 1、1。两枚侧键使用位掩码 1 和 2，两键同按为 3。 |
| `battery`, `battery_source`, `charging` | 在开启、有新鲜在场报告且 HID 提交成功时，输出范围 1–100 的 NVT 原始读数并标记 `battery_source=nvt`。0、越界值、离开或采样已过 40 ms 时为 `unknown`。内核未识别笔型号，单一读数无法确定单位、剩余电量或充电状态。控制板仅在 3 秒内从不同在场采样读到相同的 2–100 数值后显示“触控估计”。离场后只有磁吸时可显示两分钟内的历史估计。蓝牙 BAS 另行处理。`charging` 固定为 `unknown`。 |
| `metadata`, `invalid` | 收到的 0xF0/0xF1 元数据包数和异常包数。空闲时忽略全零笔格式。 |
| `tails`, `hid_errors`, `touch_errors` | 因缺帧超时开始释放的次数、笔 HID 提交失败次数、共用触屏读取或帧异常次数。 |
| `tip_down`, `tip_up`, `light_down` | 成功交给 HID 的按下、抬起、首帧压力在 1 到 64 的按下计数。补交成功的抬起也计数，轮询和拒收均不计。 |
| `first_64`, `first_128`, `first_256`, `first_512`, `first_4095`, `first_over` | 在 HID 提交前统计每次连续正压力的首帧。六档分别为 1–64、65–128、129–256、257–512、513–4095 和超过 4095 的原始值。零压力、离场、停用、重新配置或间隔达到 40 ms 后重新计数。无效坐标与元数据不计。 |
| `raw_64` 至 `raw_over` | 同样六档的全部有效正压采样，包含轮询重复帧。与首帧、成功 HID 按下及 AppKit 目标窗口分别比较。 |
| `zero_active`, `zero_buttons` | 已有在场笔的格式 0x01 双零帧次数及其中带侧键的次数。计入重复帧，不等于点击次数。 |
| `hall_mask`, `hall_age_ms` | 两路磁吸传感器。0 表示两路远离，1 或 2 是单侧，3 是双侧，-1 未知。年龄是最近通过采样的毫秒数。磁吸并不能证明正在充电。 |

## 轻点与磁吸复测

P26-2 用户报告重按才能可靠单击。该版本以非零笔压设置笔尖接触，无法由这个现象推定硬件有正常的重按要求。[Apple 对 Tip Switch 和压力分别处理](https://github.com/apple-oss-distributions/IOHIDFamily/blob/777ccd9698845aadf711e32d843c8c9b777431d9/IOHIDFamily/IOHIDEventDriver.cpp#L3845-L3881)。新版本保持原始压力与倾角，轻触起笔仅在 20 个原始单位的半径内固定起点，约等于 2× 模式下 1 pt。压力超过 64 或移出该范围后至抬起不再固定。松开在末次成功接触处提交，下一次悬停恢复位置。64 是防抖条件，不是触发点击的最低压力。

在已解锁的前台使用仅统计本窗口 `mouseDown`、`mouseUp`、`mouseDragged` 和 `clickCount` 的 AppKit 测试程序。悬停后轻点三次、重按一次、双击和拖动。对比同一段时间的 HID 增量与目标窗口收到的事件。没有按下增量先看采样、模式通知和超时。有按下而无抬起先看补交和错误。有成对边沿但窗口没有点击则查事件路由、拖动与焦点。诊断只保存计数，不保存输入内容或坐标。

同板原厂与 OOS7 设备树中的 `hall_switch` 3、4 分别是低有效 GPIO 163、200。现有工作线程每约 40 ms 观察一次，确认两路都是 GPIO 输入并稳定至少 75 ms 后发布，超过 500 ms 失效。[TLMM 参考](https://github.com/torvalds/linux/blob/v6.16/drivers/pinctrl/qcom/pinctrl-sm8650.c)。保护盖传感器单独处理。先空置、单侧、完整吸附、再拿开，分别停留两秒。检查提示不会抢焦点，锁屏和灭屏恢复后不显示陈旧读数。

硬件控制的“磁吸提示”默认开。“读取蓝牙笔电量”默认关。启用后仅当系统已连接且可唯一识别一支白名单笔时读取 BAS。支持 Lenovo Tab Pen Pro、Pro 2、Plus 和 Lenovo Precision Pen 3。未主动搜索或配对。电量来自 `2A19`，达到 60 秒即失效。充电状态单独读 `2BED`，兼容 [联想同板实现](https://github.com/sungwon1002/android_device_lenovo_TB710FU/blob/c7417afe92c8a2f8dcf4189dab19884a99ebf571/input/src/com/tb520fu/input/PenController.java#L725-L734) 的 `2A1A` 仅认单字节 `0x30`。BLE、磁吸与 NVT 读数不可互相代替。

同板 CPS8601 使用 `hub_i2c3@0x98c000` 地址 `0x41`、GPIO 70/71、IRQ 12。不要复用其他机型的充电 GPIO。没有完成供电、温控、异物与故障处置验证，当前仅接入状态观察。观察到吸附后还需确认蓝牙充电状态或可信的独立电量变化。

## 固件识别

两份 245,760 字节的触控固件均通过同一解析器的长度、ILM/DLM 范围和 DLM 校验，内容不同。测试构建沿用设备仓库中验证包的触控固件输入。引导时以实际加载的文件为准。以下哈希便于复验，校验成功只证明格式兼容。

| 来源 | SHA-256 | ILM / DLM 字节 |
| --- | --- | --- |
| `assets/verified` 中的 `novatek_nt36532_fw.bin` | `c44a90b10f86989d35e099d344250b7108f97361651c25fc517101c3c52bb19f` | 130615 / 82439 |
| 同板 Android 备份的 `vendor_a/firmware/novatek_ts_fw.bin` | `c1d6f7ac42f269ae63fa1d968c716ead36b954e6b84a1a5dbc8c575d952938ff` | 130431 / 82447 |

## 报文与恢复顺序

- 同板 [NT36XXX 驱动的笔格式](https://github.com/deinthoedoka/TB710FU-Archlinux/blob/4fb93c35b880614eccc1ca34a238dd7bc81f0340/deploy/pogo-pen/kernel/source/NT36XXX_SPI/nt36xxx.c#L2165-L2304)与[另一份 TB710FU 驱动](https://github.com/SpendyYT/tb710fu-linux/blob/4d04410798b538fbe4b50664e3a66d9500a2ed31/drivers/input/touchscreen/nt36532/nt36xxx.c#L1004-L1030)给出了按键与电量字节。此处 SPI 读路径去掉前导字节，故笔格式位于偏移 65，格式块的第 11、12 偏移分别是侧键与电量。0x01 的压力或距离非零表示在场，压力最大 4095，倾斜限幅至 ±60。0xFF 立即离开。同板 OOS7 与备份中相同的 `nt36532_ts.ko` 会在格式 0x01、坐标有效且压力和距离同时为零时释放笔尖并报告两枚侧键。此处仅在已有在场笔时按末次成功位置补交该变化。该帧不建立悬停，不更新电量和掌触时间，也不延长 40 ms 释放时限。0xF0/0xF1 仅计数。
- 固件另有[笔模式通知](https://github.com/deinthoedoka/TB710FU-Archlinux/blob/4fb93c35b880614eccc1ca34a238dd7bc81f0340/deploy/pogo-pen/kernel/source/NT36XXX_SPI/nt36xxx.c#L1830-L1864)。协议 ID 30、功能页 5 的包[整包跳过](https://github.com/deinthoedoka/TB710FU-Archlinux/blob/4fb93c35b880614eccc1ca34a238dd7bc81f0340/deploy/pogo-pen/kernel/source/NT36XXX_SPI/nt36xxx.c#L1997-L2002)，避免将残留的触点或笔数据再次上报。
- [命令 0x7B](https://github.com/deinthoedoka/TB710FU-Archlinux/blob/4fb93c35b880614eccc1ca34a238dd7bc81f0340/deploy/pogo-pen/kernel/source/NT36XXX_SPI/nt36xxx_ext_proc.c#L1329-L1342)只使用 0 和 1。触控线程发出后继续轮询触点，[等待至少 20 ms 再读回确认，最多 5 次](https://github.com/deinthoedoka/TB710FU-Archlinux/blob/4fb93c35b880614eccc1ca34a238dd7bc81f0340/deploy/pogo-pen/kernel/source/NT36XXX_SPI/nt36xxx_ext_proc.c#L981-L1023)。只有读取成功且应答为 0 才算成功。切换开关时最新设置优先，失败后可重写相同值重试。[固件重载后恢复设置](https://github.com/deinthoedoka/TB710FU-Archlinux/blob/4fb93c35b880614eccc1ca34a238dd7bc81f0340/deploy/pogo-pen/kernel/source/NT36XXX_SPI/nt36xxx_fw_update.c#L922-L928)。
- 缺少有效在场报告达到 40 ms 后，触控线程会在下一次轮询释放笔尖和两枚侧键，再发送离开。若 HID 提交失败，下一轮先补发失败步骤。轮询睡眠会按命令和释放截止时间缩短，调度或 SPI 阻塞仍可能延后实际提交。内容相同的有效报告仍刷新时限。保留原有 150 ms 防误触间隔。
- 只读核对 `TB710FU_OOS7_StylusPro_KSU_v2.0.zip` 内的 `bin/stylus-ctl.sh`、`assets/NVTCapacitivePen.idc` 与 `webroot/index.html`。该模块通过 `/proc/support_pen` 启用笔，另取 BLE 或 CPS 电量。磁吸充电需要[独立 CPS8601 控制器](https://github.com/deinthoedoka/TB710FU-Archlinux/blob/4fb93c35b880614eccc1ca34a238dd7bc81f0340/deploy/pogo-pen/README.md)。触控线程不操作充电 GPIO、电压、BLE 或独立充电芯片，也不套用 Android 的应用压感系数。参考包 SHA-256 为 `940c5ffe74717e15a6b90b7674c79e8b55656d187c562db0c9ff636d6f98ce4a`。

## 笔尖点击和侧键释放

OOS7 模块 v2.0 的 `webroot/index.html` 将主、副侧键列为 `BTN_STYLUS` 和 `BTN_STYLUS2`，默认 `SUPPORT_PEN=1`、`PEN_WAKEUP=0`。模块内的 `bin/tb710_stylus_daemon` 包含 `/proc/support_pen` 路径。这里仅核对配置和接口，保留本板原有唤醒策略。笔尖和两枚侧键分别通过 HID 报告 4 的低三位提交，应用自行定义按键动作。

在 `02d4697` 上，悬停可移动指针，绘图有压感，但笔尖单击无效。采样中 `tip` 能在 0 和 1 之间切换且 `hid_errors=0`。本板和 OPPO 的参考笔描述符都声明了 Tip Switch，均未显式上报 Button 1。为测试 macOS 桌面点击，现将同一笔报告标志字节的第 5 位（从 0 计）声明为 Button 1，随第 0 位 Tip Switch 同步变化。无侧键时悬停、按下、抬起、离开的标志依次为 `0x10 → 0x31 → 0x10 → 0x00`。悬停和离开均清零压力，离开同时清空两枚侧键。报告仍为 10 字节，坐标、压感和倾角位置不变。内核不另外发送鼠标或触屏点击，控制板无需代发事件。`buttons` 仍只表示两枚侧键。

如果 HID 拒收一次松开，下一帧又在相同位置按下，直接去重会让两次笔画或按键连在一起。现在会先在上次成功提交的位置补发松开，再处理重新按下。只松开实际发生过释放的开关，单独松开侧键时保持仍在书写的笔尖和压力。后续真实采样若仍显示松开，可直接完成释放。灭屏或离开正常清空状态，恢复后不会补发旧按键。

## 复测

主机运行 `python3 scripts/check-tb710fu-input-host.py`。覆盖命令应答与总线失败、交错读页、超时边界、通知页识别、电量字节范围、侧键组合及 HID 打包。`test_pen_click` 验证一次落笔即使遇到重复帧、压力变化和拖动，也只产生一次主键按下和一次松开。另用可拒收报告的模型覆盖笔尖和两枚侧键的 64 种状态转换、连续拒收、灭屏释放与重新进入。主机测试无法证实 macOS 是否把该笔报告转换成应用点击。

1. 冷启动亮屏，查看 `touch_ready=1 hid_ready=1`、`pending=0 ack=1`。若仅有确认而 `samples` 始终不增，先比较 `mode_frames`、`invalid`、`touch_errors`，再核对笔型号、电量与固件。
2. 在绘图应用中测试悬停、轻重笔画、单独按两枚侧键、同时按下和带键移出。对照 `tip`、`buttons`、`frames`，离开后应回到 `in_range=0 tip=0 buttons=0`。连续移动时若 `samples` 增长而 `frames` 停止，查看 `hid_errors`。
3. 记录当前开关，在悬停时关闭，确认松键离开和关闭命令应答，再开启检查后续笔画。若原来关闭，测试后恢复原值。命令失败时重写相同值可启动新一轮尝试。

```sh
sysctl -n kern.tb710fu_pen
sudo sysctl -w kern.tb710fu_pen=0
sysctl -n kern.tb710fu_pen_status
sudo sysctl -w kern.tb710fu_pen=1
sysctl -n kern.tb710fu_pen_status
```

4. 让掌根压住画布或键盘，落笔后移笔，维持掌根不动至少 300 ms。原触点不应产生新笔画、点击或按键。此时用另一只手操作，应能立即响应。抬起掌根再轻点原位置，应恢复正常输入。
5. 重复灭屏亮屏及待机唤醒，等待 `pending=0` 后重新书写。若发生触屏固件自动恢复，也检查开关和应答。验证普通手指在移笔后恢复，笔离开时状态不残留。保留各阶段的状态行与系统版本供后续比对。
6. 横屏、竖屏各测一轮。在访达中悬停应只移动指针，单次轻点未选中的文件应只选中一次，快速点两次才打开。拖动窗口标题栏后直接移笔离屏，再悬停时窗口应停止跟随。复查压感、掌触和侧键，记录是否出现漏点、单击变双击或抬笔后仍在拖动。

## 掌触与抬笔

参考 [OPPO 的掌触撤销修复](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/commit/d133ed13eaf062ae97fe843d17b2dbc786e4fbb9)，本板用 NT36532 原始触点编号处理。检测到有效在场笔样本后立即撤销手指输入，即便第一份笔 HID 报告提交失败。清除上一轮的单指、双指和四指双击候选，避免移笔后误拖动或缩放。

在场及最后一个有效在场样本后 150 ms 内出现的触点，如果持续存在，需等相应 ID 从有效触屏帧中消失才恢复。其他新 ID 可以直接操作。这依赖控制器维持同一次接触的编号。上报中断、固件重载或掌根自身产生不同编号的触点仍需平板验证。主机用例见 `Tb710fuTouchRoutingTests.cpp` 的 `penPalmContinuation`。
