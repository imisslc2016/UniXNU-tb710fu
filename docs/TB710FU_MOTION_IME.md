# TB710FU 四向旋转、触控连接与拼音输入法

## 控制板开销

控制板每轮仍同步全局、系统触控板和本应用三个偏好域。分别批读 4、15 和 8 个键。批量接口返回空指针才在该域退回逐键读取。通知和面板手动刷新仍即时生效，写入前仍检查四指和五指键的实际布局。

旋转前始终保留原屏幕方向和可见区域。控制板用自己的窗口坐标，忽略名单、非普通应用和无辅助功能权限的外部应用不枚举全屏窗口。可调整的外部窗口仍需先观察原位置。显示稳定后再次核对前台进程与权限，沿用原先的唯一标题匹配、窗口尺寸和屏幕范围规则。运行 `build-only.sh` 会验证 32 种权限和窗口分支，以及 16 种角度组合。

## 构建与独立测试

从仓库根目录运行。完整触控套件依赖见 [BUILD.md](../tools/tb710fu-touch-suite/BUILD.md)。下面的构建和测试不会向当前用户安装输入法，也不会注册或切换输入源。

```sh
suite=tools/tb710fu-touch-suite
out="$PWD/out/tb710fu-touch"
mkdir -p "$out/tests"
python3 tools/tb710fu_bootargs.py --check --extra tb710fu-als=1
c++ -std=c++17 -Wall -Wextra -Werror tests/tb710fu_motion_test.cpp -o "$out/tests/motion"
"$out/tests/motion"
bash "$suite/tests/ime_user_test.sh"
```

在配有 Xcode 的 Apple Silicon Mac 上，先设置 `RIME_PREFIX`、`RIME_ICE_DIR`。第一条命令已包含 HID 测试与输入法工具。已有旧版应用时，可单独执行第二条命令补齐安装工具。

```sh
bash "$suite/build-only.sh" "$out" --with-rime
bash "$suite/OPDInputMethod/build-user-tools.sh" "$out/OPDInputMethod"
xcrun --sdk macosx clang++ -arch arm64 -mmacosx-version-min=26.0 -std=c++17 -fobjc-arc -O2 \
    -Ipackage/Tb710fuInput -I"$suite/OPDUnlock" "$suite/tests/hid_control_host.mm" \
    -framework Cocoa -framework IOKit -framework Carbon -framework ApplicationServices \
    -o "$out/tests/hid-control"
"$out/tests/hid-control"
```

运动测试覆盖轴向、平放、数据过期、备用数据和订阅重试。HID 测试用模拟设备运行控制板的报告处理代码。输入法脚本测试在工作目录新建临时用户目录，模拟应用签名、TIS 与文件发布，退出时清理。它不验证真实的 Carbon 注册或系统授权。

## 传感器与显示

使用控制板手动选择角度或转动设备，才能验证动画。命令行切换模式不经过动画。内屏上的透明窗口在切换前收拢，旋转边框在新尺寸就绪后展开。窗口不接收输入，不截取桌面，也不申请录屏权限。桌面由系统在中点换向。开启「减少动态效果」或关闭控制板动画后直接换向。

动画期间新选的手动方向只保留最后一次。实机在 3200×2000、2×、120 Hz 下完成七次常规换向，再从 0° 快速请求 90°、180°、270°，观察到 90° 和 270°，未停在 180°。最后回到 0°，没有遗留遮罩。该测试只记录窗口和显示器元数据，不能据此推算画面帧率、流畅度或 IMU 的响应时间。

- 镜像需启用 `tb710fu-als=1`、ADSP，并提供本机的 `sensors.pack`。优先使用固件附加包，备用路径为 `/private/var/firmware/qcom/sm8650/xiaoxin/gt/sensors.pack`。上面的 `--check` 只验证启动参数，不修改镜像。旋转不依赖可选的 `tb710fu-gyro=1`。
- 驱动和应用共用 [Tb710fuMotionPolicy.h](../package/Tb710fuSensors/Tb710fuMotionPolicy.h)。按原板横屏为零度，重力主轴依次为 `+X → 0°`、`+Y → 90°`、`−X → 180°`、`−Y → 270°`。平放或倾斜过大时 `orientation` 返回 `-1`，保持当前显示方向。
- 重力 10 Hz、加速度 20 Hz。采样时间按 QRTR 收包时刻记录，并包含系统睡眠时间。超过一秒的向量返回 `unavailable`，重力不可用时才取加速度。连续三秒未收到事件则按流重发配置，重试间隔至少三秒。息屏、服务撤销、链路重连或 ADSP 报错会令旧向量失效。累计事件数保留用于排查。
- 打开控制板的自动旋转并解除方向锁定。每 0.3 秒采样，连续三次一致才确认新方向，两次自动旋转至少间隔两秒。
- 控制板旋转前会记录内屏逻辑尺寸、实际像素尺寸和刷新率。旋转后若系统将同尺寸模式降至 60 Hz，也会尝试恢复原刷新率。只在同一内屏、相同 1× 或 2× 像素倍率、宽高总误差不超过 4 pt 的模式中选择。刷新率误差不超过 0.5 Hz 视为匹配，原档缺失时选最接近的可用档，两端均不报 Hz 时按尺寸选择。配置仅在当前会话生效。

验证刷新率时先用 `opd-display-rotate status` 记录初始方向和 Hz。选一档高刷，使用控制板或 `opd-display-rotate 90 --api=sls --keep-scale` 旋转，再比较 `mode=` 中的点数、像素数和 Hz，最后转回原方向。接 DP 重复并核对外屏模式保持不变。主机测试 `tests/display_policy.c` 只验证选屏与模式选择，不能确认 WindowServer 或面板实际切换。

在平板本机验证以下只读信息。应看到 `started=1`、`pack=(st=0`、`sns=1` 以及亮屏时持续递增的加速度事件。测四个方向、平放、手动锁定、息屏十秒后唤醒，再接独立外屏重复一次。核对内屏四角触点、键盘命中区域以及外屏方向。若重力一路停更，单看历史事件数无法确认当前旋转可用。

```sh
sysctl -n kern.bootargs
sysctl -n kern.tb710fu_als_status
sysctl kern.tb710fu_gravity kern.tb710fu_accel kern.tb710fu_orientation
```

## 触控连接验收

`OPDHidBridge.mm` 分开维护控制设备、IORegistry 服务和通知令牌。当前桌面每两秒补试缺失的连接。Report 6 成功读取、解码并写回配置后才报告连接成功。Report 7 在串行队列发送，返回值表示是否入队。临时队列压力不应断开触控。停用时先发送抬键和清空键盘触摸区域，再关闭设备。

```sh
ioreg -r -c Tb710fuHidDevice -l | grep -E 'ProductID|Product"|Opd2515TouchMode|Opd2515GestureAction'
plutil -p /tmp/opd2515_control_state.json
```

检查控制设备 `27c6:9969` 和屏幕键盘 `17ef:0008`。控制中心状态新增 `hidConnected`、`gestureNotifications` 和 `keyboardReportError`。最后一项为最近的异步写入错误，零值也可能表示尚未发送。重启控制板应避免重放旧手势，四指双击后应及时反映模式切换。未接外设时，屏幕键盘自身不能阻止自动弹出。连接和移除实体键盘后复测。焦点检测与右缘通知依赖系统辅助功能权限，按 macOS 的提示单独配置。

## 当前用户安装与回滚

保留 `$out/OPDInputMethod` 中的 `OPDInputMethod.app`、`tb710fu-ime`、`ime-user-common.sh`、`install-user.sh` 和 `uninstall-user.sh` 在同一目录。平板无需 Xcode。在目标桌面用户的终端进入此目录执行，勿使用 `sudo`。控制板安装器不会自动安装输入法。

```sh
bash install-user.sh --check
bash install-user.sh --install
bash install-user.sh --status
```

默认不带参数仅检查。安装使用 `~/Library/Input Methods/OPDInputMethod.app`，遇到已有目标、同标识的应用、已注册的同名输入源或现存收据时停止。安装工具核验包、签名和雾凇词典，先暂存，再以独占重命名发布。收据保存在 `~/Library/Application Support/TB710FU-OPDInputMethod/identity`，记录设备号、文件号、所有者和签名 CDHash。

工具通过 Carbon 的 `TISRegisterInputSource` 和 `TISEnableInputSource` 注册并启用 OPD 拼音，不主动切换当前输入源，也不写入系统认证配置。成功标准是 `pinyin=enabled selectable=1`。系统尚未列出新输入源时，保留应用和收据，在「系统设置 → 键盘 → 输入源」中检查 OPD 拼音，必要时退出并重新登录，再执行 `bash install-user.sh --enable`。在文本编辑器中手动选择 OPD 拼音，检查虚拟键盘候选栏、翻页、上屏和中英文切换。

卸载前先切换到其他输入源。下面两步分别检查和执行。

```sh
bash uninstall-user.sh --check
bash uninstall-user.sh --remove
```

卸载复核收据和签名，禁用本次安装的拼音模式及父输入源，将匹配的应用移入废纸篓，保留 `~/Library/RimeOPD` 词库和用户配置。若发现应用被替换、输入源正在使用或禁用失败，工具保留应用及收据。若系统仍缓存旧输入源，退出并重新登录后再检查。不会重置其他输入源或结束用户进程。

## 已旋转桌面的可见范围

P26-2 的系统合成器在 90°、180° 和 270° 交付已转好的桌面，但把 3200×2000 的整屏目标变成 3068×1917。实测 0° 动态窗口两秒内直显约 50 帧，270° 相同窗口约 50 帧进入 CPU 转换。切换倍率也未恢复直显。背光恢复、画面持续更新、四边完整和零拷贝需要分别验证。

`hw.tb710fu_panel_fit` 默认为 1。只识别该内屏的特定缩进、零选项、原点完整源和三种 16∶10 尺寸，覆盖常规与分阶段提交。保留真正的子区域、其他转换和独立外屏。可在同一内核临时设为 0 做对照，复测完恢复为 1。

1. 读取 `sysctl -n hw.tb710fu_panel_status`。记录方向、倍率、`sw sh dw dh flags fit inset_requests inset_x inset_y` 和计数。
2. 在同一动态目标窗口依次测 0°、90°、180°、270°、0°。检查四边、菜单栏、Dock、四角命中、背光及 WindowServer 进程连续性。触控和显示须同时正确。
3. 只有运动期间 `direct` 或 `linear` 持续增长，且 `cpu8 cpu16 gpu8 gpu16` 等转换计数未增长时，才记录对应路径的直显表现。静止桌面、命令返回成功和模式文字均不足以判定。恢复原倍率、方向与自动旋转偏好。
