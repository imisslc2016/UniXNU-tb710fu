# TB710FU 可选触摸键盘面板

这套布局供 macOS 的辅助功能键盘使用。数字页输入普通数字，验证仍由系统完成。不会设置独立 PIN、修改登录选项、读取输入或自动安装应用。

## 生成与检查

在仓库根使用 Python 3.11 或更新版本。输出目录需尚未创建。

```sh
python3 scripts/build-tb710fu-touch-panels.py --output out/keyboard
python3 scripts/build-tb710fu-touch-panels.py --pin-pad --output out/numeric
```

两份目录各有布局预览 `layout.svg` 和一个可解压的面板包。第一份为英文、大写、符号与数字四页，共 140 键。第二份增加大号数字主页，共 158 键。生成器检查几何、按键动作、跨页可达性与 ZIP 内容。压缩包内的空资源索引需保留。缺少它时，本机编辑器先后两次报告版本不兼容，单改格式版本未解决。

## 使用和回退

1. 解压后用「面板编辑器」打开独立的 `.asconfig` 副本。确认页数和布局。首次尝试只预览，不覆盖原有集合。
2. 如需使用，先从编辑器导出现有集合备份，再选择要导入的页面。切换主页也会影响桌面上手动打开的辅助功能键盘。保留系统键盘作为备用。
3. 在空白文本窗口试大小写、符号、退格和数字，再确认「系统」键能切回原版。要撤销时在编辑器中恢复原主页及原集合。

本机 macOS 27.3 的桌面输入、切页和备用入口通过。配合独立的控制板实验，主动锁屏时可用数字页输入并解锁。重启后已建立用户会话的锁屏曾出现无可见键盘，解锁后也可能需要手动关闭。面板本身不控制显示时机。未验证首次登录前的交互。

交互参考 [OPPO Pad Mini OPDUnlock 数字键盘](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/blob/4200d48fac1e9064a6a09f0dcbd024b4d8898b75/tools/tablet/OPDUnlock/Plugin/OPDPinPadView.swift)。本生成器独立生成 macOS 面板，未包含该项目的认证代码。
