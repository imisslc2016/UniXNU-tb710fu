# TB710FU 引导器与内核页大小

先从已安装 `boot.img` 的构建记录确定 DarwinBoot 版本和实际使用的 `DarwinBoot.c`。同一机型、内存容量或 UEFI 菜单都不能确定加载对齐。板仓锁中的解析器只检查内核文件，可能与启动固件中的代码不同。UEFI 交接后黑屏且无内核 CDC 时，先排除下表中的组合。

| 已编译的 XNU | 原 2 MiB 对齐 | 32 MiB 对齐 |
| --- | --- | --- |
| `PGSHIFT=12`（4 KiB） | 满足对齐要求 | 满足对齐要求 |
| `PGSHIFT=14`（16 KiB） | 不兼容 | 满足对齐要求 |

上游 [DarwinBoot 65b337aa](https://github.com/UniXNU/DarwinBoot/commit/65b337aa6589121f6cea8305eef38aaa5d839146) 使用 32 MiB 对齐。保留旧 2 MiB 固件时，兼容构建要配套修改两项。移除 `CONFIG_XNU_EXTRA_CFLAGS` 中的 `-DXNU_ARM64_16K_PAGES=1`，同时设 `CONFIG_XNU_NATIVE_CS_HASH_CACHE=y`。上游 [e17e79c](https://github.com/limingerf/UniXNU-tb710fu/commit/e17e79c5b748db4b41fd9a1120c506dea29fd866) 为 16 KiB 内核同时改过这两项。4 KiB 内核要先校验 16 KiB CodeDirectory 块，再为各 4 KiB 子页派生哈希。缺少支持会在 `cs_validate_codedirectory` 的页大小检查返回 `EBADEXEC`，影响早期用户进程启动。原生编译和预链接均用新的输出目录。不要沿用另一页大小生成的对象、头文件或原生归档。

在设备仓库根目录指定本次原生构建的输出和固件记录中的源码。板级配置可能覆盖前面的默认值。同时核对最后生效的配置、生成的汇编常量、`ubc_subr.c` 的实际编译参数和引导器的 `BLOCK_SIZE`。核对结果输出到标准输出，保留到本地构建记录中。

```sh
: "${DARWINBOOT_SOURCE:?path to the carrier DarwinBootPkg/Driver/DarwinBoot.c}"
work=$(cat .work/resolved-work.txt)
obj="$work/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
python3 tools/tb710fu_boot_layout.py --config "$work/.config" \
    --assym "$obj/osfmk/DEVELOPMENT/assym.s" \
    --ubc-command "$obj/bsd/DEVELOPMENT/ubc_subr.o.json" \
    --driver "$DARWINBOOT_SOURCE"
python3 "$work/tree/scripts/check-code-signing-granules.py"
```

将结果和对应的 `boot.img`、内核 SHA-256 一起保存。第一条命令校验四份输入的约定，不能从签名二进制反推其源码，也不验证 ADT、设备内存表或实际启动。第二条命令编译已打补丁的 XNU 页大小检查并遍历八种组合，不覆盖完整签名加载和硬件启动。没有同次编译的输出时，重新构建后检查。Mach-O 段对齐、预链接映射页和代码签名页均不能替代 `PGSHIFT`。
