# TB710FU 触控套件构建与交接

在装有完整 Xcode 和 macOS 26 或更新 SDK 的 Apple Silicon Mac 上，从仓库根目录运行。脚本使用独立输出目录，默认临时签名。指定 `OPD_CODESIGN_ID` 可沿用已有签名身份。重复构建会替换该输出目录中的同名应用。

```sh
suite=tools/tb710fu-touch-suite
bash "$suite/build-only.sh" "$PWD/out/tb710fu-touch"

# 完整测试需要 librime、雾凇拼音数据以及可访问 WindowServer 的图形会话
export RIME_PREFIX="$(brew --prefix librime)"
export RIME_ICE_DIR="/path/to/rime-ice"
bash "$suite/build-only.sh" "$PWD/out/tb710fu-touch" --with-rime --render
```

脚本只构建、签名并验证。它不连接平板，不安装应用，不修改登录服务、系统偏好或输入源。远程无图形会话时可只传 `--with-rime`，之后在图形会话补跑 `--render`。合并前记录 Xcode 版本、三方依赖版本和每项测试的实际输出。

| 产物 | 验证范围 |
| --- | --- |
| `OPDTouchControl/OPDTouchControl.app` | 包括控制中心扩展。校验 plist 和签名，宿主测试覆盖按键状态机、触摸坐标、双击、窗口几何和屏幕选择。 |
| `opd-display-rotate`、`opd-display-scale` | 只编译、签名。平板上用 `status`、`list` 查看可用模式。缩放保持当前刷新率，找不到匹配模式时退出。 |
| `OPDUnlock/` | 生成 PIN 与 3×3 图案插件、守护进程和 CLI。构建不注册授权机制，锁屏交互另需在已配置的平板上验证。 |
| `OPDInputMethod/OPDInputMethod.app` | `--with-rime` 打包 librime、依赖与词典。宿主测试使用包内动态库和独立临时用户目录，检查六组拼音、删字、翻页、提交、ASCII 切换及采样延时。预编译失败时查看 `OPDInputMethod/rime-deploy.log`。 |
| `tb710fu-check` | 只读验收工具。`--self-test` 检验解析和结果比对，`--expected-kernel` 使用 prelink 内层 UUID。用户态测试与内核实机启动应分开记录。 |
| `tests/audio-settings` | 默认模拟输出设备和异步路由，`--read-only` 枚举宿主机实际 CoreAudio 输出。切换内置扬声器、DP、USB-C 音频及热插拔需在平板验证。 |
| `tests/render/` | `--render` 通过 AppKit 离屏渲染验证候选栏、按键高亮、滑动及本地 IPC，使用模拟 HID 接收端。合成触点入口仅在测试编译时开启。 |

## 在平板上安装和回退控制中心

在已登录的平板桌面，以当前用户运行 `bash tools/tb710fu-controls/install.sh "$out/OPDTouchControl"`，其中 `$out` 是传到平板的构建输出目录。命令会切换当前用户的控制板服务，检查发布进程与扩展，再停用独立的旧控制板和自动旋转服务。只在确有旧系统辅助程序时需要管理员权限。输入法和解锁插件独立处理。

从菜单栏选择「完整面板…」，或执行 `open /Applications/OPDTouchControl.app`。硬件总览在「TB710FU 触控中心」内。面板关闭后，菜单栏服务继续运行，Dock 图标可以消失。不要直接打开构建副本。显式传给安装器的输出目录由调用者保管，完成核对后把平板上临时传入的副本移走。

升级前，安装器在 `~/Library/Application Support/OPDTouchControl/previous.*` 建立 ZIP 和原服务配置，先解包比对。新进程未就绪时自动恢复原件。手动回退可将对应的 `OPDTouchControl.zip` 用 `ditto -x -k` 解至空目录，验证 `codesign --verify --deep --strict` 后按同样方式安装该目录，并核对备份的启动项与原版本是否一致。不要把同名应用长期留在备份目录。无参数安装只清理本次创建的临时构建目录。

## 平板验收

1. 在系统设置与控制中心之间逐项核对三指拖移、三指查询、双指捏合、拖移锁定、角落辅助点按、页面导航、四指上下、四指左右、右缘通知、显示桌面及智能缩放。检查四指双击切换模式并测量实际延迟。偏好读写在 `OPDHidBridge.mm`，系统是否显示完整面板还取决于 HID 设备属性与内核实现。右缘通知通过辅助功能操作系统时钟按钮，需确认授权与当前系统的 AX 标识。
2. 同时触摸五点，验证连击、修饰键、6KRO 报告、悬浮迷你、竖屏全宽、终端快捷栏、长按空格二维光标、候选翻页及中英切换。同时按住六个不同字母，分别松开并观察报告，第七个键不得挤掉已按键。复测六键加四指切换、按住移出、弹窗打断与旋屏取消。中文候选需先启用打包的输入法。
3. 将外接屏设为主屏，分别放在内屏右侧和上方。验证内屏四方向自动旋转、锁定、键盘位置、双击输入框、显示比例和内外屏窗口。拔插和镜像时复测。屏幕判断共用 `TB710FUDisplay.h`，优先内置标志、LEN 产品标识与已知面板尺寸。无法唯一判断时跳过旋转与缩放，登录界面仍可使用主屏。旋转由 WindowServer 执行，宿主测试无法验证底层是否零拷贝。
4. 在已配置的登录界面检查 PIN、图案、旋转、休眠唤醒和常规登录回退。确认切换会话前键盘音频暂停。检查硬件监视器在前后摄状态字符串超过 256 字节时仍显示完整状态。

## 熄屏保持联网

控制中心的「熄屏联网」和设置的「熄屏保持联网」使用同一个当前用户开关 `TBKeepAwake`。打开后，应用通过系统电源断言阻止空闲睡眠，同时设置 `kern.tb710fu_no_sleep=1`，让短按电源键或合盖只熄屏。显示器仍按原超时关闭。关闭开关释放应用的断言，恢复电源键与合盖休眠。首次导入旧控制板设置时，已有偏好优先。应用不会修改系统 `pmset`，也不会开启远程登录。

需要在控制板启动前也保持空闲连接时，可先记录 `pmset -g custom` 的电池和接电两组值，再按设备所有者选择使用 `sudo pmset -a sleep 0`。保持 `displaysleep` 不变。这个独立的系统策略会增加熄屏待机耗电。恢复时分别使用 `sudo pmset -b sleep <原电池值>` 和 `sudo pmset -c sleep <原接电值>`，并关闭控制板开关。主动选择系统睡眠仍可能停用无线电。

验证时先退出临时 `caffeinate`，记录启动会话和时间，再执行 `pmset displaysleepnow` 并断开原 SSH。等待超过原空闲超时，通过新 SSH 连接确认同一次启动、`en0` 活跃，检查 `pmset -g log` 的熄屏后没有新的睡眠或亮屏事件。分别复测电池、接电、短按和合盖。不要用系统时钟差替代主机单调计时。

## 依赖与宿主隔离

键盘测试使用模拟 HID 和测试模式的合成指针，`preferences-host` 使用内存偏好存储。`--with-rime` 的安装测试只操作临时的模拟用户目录。构建机使用 librime 1.18.0 和 rime-ice `1b6b7d8f02889df9a7fb17e6597bcb4b3835c8f9`。Homebrew 依赖可能把实际最低系统版本提高到 27.2 或更高，发布前检查打包进应用的每个动态库。版本下限以包内最高值为准。

## 来源与许可

键盘、渲染及宿主测试基于 [OPPO Pad Mini macOS Release](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/tree/5df9c7a999d14a8d249f9095a1700f5584e7e70b) 的 `tools/tablet/OPDTouchControl/Keyboard` 和 `tests`，保留 BSD-2-Clause-Patent 标识。原版权声明和许可全文在 [LICENSE.OPPO](LICENSE.OPPO)，构建时随应用资源与输出目录复制。TB710FU 保留横屏原点、3200×2000 面板、原有窗口避让开关、硬件键盘及 IMU 接口。

音频输出界面参考 [OPPO c15a461](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/tree/c15a461978e069359381225f837eecbca5990d6c) 的音频设置交互。按本机 CoreAudio 枚举结果选择输出，未引入新的外接显示或音频驱动。

可选输入法依赖外部 [librime](https://github.com/rime/librime) 与 [rime-ice](https://github.com/iDvel/rime-ice)。本补丁不包含这两项的二进制或字典。分发自建输入法时须按实际版本一并提供 librime、雾凇拼音及传递依赖所要求的许可、声明和对应源码。
