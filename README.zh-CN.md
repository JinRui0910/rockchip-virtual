# rk3588-qemu — RK3588 BootROM / 安全启动排练机

[English](README.md) | **简体中文**

一台 QEMU 机器（`rk3588-reh`），以芯片 BootROM 的链路方式启动 vendor 树 **U-Boot SPL（源码构建）**：

> IDB 加载 → 熔丝门禁校验 → ATAG 构造 → SPL@0 → A/B misc → FIT 加载+哈希 → BL31（TF-A，EL3）→ OP-TEE → U-Boot proper

在 source 模式下可一路到 U-Boot proper，再到 Linux 用户态。本仓库是 **DC-A588 安全启动故事的排练主机**；**这里永远不会改真实设备的熔丝**——OTP 与 RPMB 都是模型状态文件（`imgs/otp.bin`、`imgs/rpmb.bin`）。

基线：上游 **QEMU v8.2.2**（git 子模块 `qemu/`）；全部 QEMU 改动以 6 个补丁的形式放在 `patches/qemu/`。

## 状态一览

| 模块 | 状态 | 证据 |
| --- | --- | --- |
| BootROM 熔丝门禁 + OTPC | **已完成**——vendor IDB 解析 + RSA-PSS 头验签、OTP_RSA_HASH = sha256(otp data)、payload sha256 描述符、熔丝使能字节、一次性 OR 熔丝数组、非安全窗口、FSM、5.10 nvmem | `scripts/secure-boot-demo.sh`、`evidence/otp-fuse-gate-vendor.log`、`evidence/otp-nvmem.log` |
| M1——SPL 冷启动 | **已完成** | `scripts/run.sh` |
| M2——源码链到 U-Boot proper | **已完成**——SPL → BL31 2.13 → OP-TEE 4.10 → U-Boot 2017.09-kdev | `evidence/src-chain-no-pmu-error.log` |
| M3——签名 SPL/FIT 链（crown） | **已完成**——签名 vendor IDB + 签名 FIT，6 个镜像校验通过，篡改被拒 | `evidence/crown-full-chain-vendor.log`、`evidence/crown-tampered-reject-vendor.log` |
| E——eMMC 启动 → Linux 用户态 | **已完成**——`linuxdemo` 13/13 | `evidence/linux-boot.log` |
| E——Linux 控制台登录 | **已完成**——ttyFIQ0 的 `a588 login:` 接受 `root` / `cemos` 登录；`Ctrl-A x` 退出 | `evidence/linux-login.log` |
| eMMC RPMB 分区 | **已完成**——`rpmbdemo` 17/17 | `evidence/rpmb-demo.log` |
| OP-TEE 经 RPMB 的安全存储 | **已完成**——AVB TA rollback index + persist value 端到端 | `evidence/optee-rpmb-storage.log` |
| 演示 | **已完成**——`shelldemo` 11/11、`pscidemo` 7/7 | `evidence/shell-demo.log`、`evidence/psci-wake-demo.log` |

当前入库的安全启动熔丝状态是**关闭**的（`imgs/otp.bin` 的 word[8] = 0、指纹字为空）；`scripts/secure-boot-demo.sh` 会按需烧写并在结束时复位。word 0x104 存放排练用的 HUK（供 RPMB 密钥派生）。

## 快速开始

### 前置条件

- `qemu/` git 子模块（上游 QEMU v8.2.2；`git submodule update --init --depth 1 qemu`）
- 同级产品仓 `tmp/work/` 下的构建产物（source 模式 FIT、内核、rootfs），由 `scripts/mklinuxdemo.sh` 等脚本使用
- python3

### 构建 QEMU

`qemu/` 是指向上游 **QEMU v8.2.2**
（`11aa0b1ff115b86160c4d37e7c37e6a6b13b77ea`）的 git 子模块；所有 QEMU 改动都在
`patches/qemu/` 的补丁系列里（排练机、sOTP/OTPC 模型、GIC-600 TYPER 属性、sdhci
修复 + Auto-CMD23、eMMC/RPMB 卡模型、crypto v2 hash 引擎）。

```sh
git submodule update --init --depth 1 qemu   # 拉取 QEMU v8.2.2（固定版本）
bash scripts/qemu-prepare.sh                 # 复位 qemu/ 并应用 patches/qemu/*.patch
cd qemu
./configure --target-list=aarch64-softmmu --disable-docs --disable-gtk \
            --disable-sdl --disable-vnc --disable-werror --disable-capstone
cd ..
ninja -C qemu/build qemu-system-aarch64
```

改了补丁后重新运行 `scripts/qemu-prepare.sh`：它会复位受跟踪文件并删除上次打补丁
产生的文件（`qemu/build` 不受影响）。补丁是 `git format-patch` 格式，也可以用
`git -C qemu am ../patches/qemu/*.patch`。系列说明见 `patches/qemu/README.md`；
也可以用 Ubuntu `+ds` tarball 代替子模块，但它的 `pc-bios` 去掉了 edk2 blob——
`configure` 前按 `patches/qemu/pc-bios-stublist.txt` 建空占位文件即可。

打完补丁后，子模块会显示 modified/untracked content（补丁打在它的工作树里）——
这是预期的；`git -C qemu checkout -- . && git -C qemu clean -fd -- hw include`
可以把 v8.2.2 树复位到干净状态而不动 `qemu/build`。

### 构建镜像

> 注意：部分脚本（如 `scripts/mklinuxdemo.sh`、`scripts/secure-boot-demo.sh`、
> `scripts/mkbootfs-demo.sh`）里含有作者工作区的绝对路径，请按自己的目录调整。

```sh
UBB=../xuanniao-image-project/tmp/work/uboot/ubootbuild   # 同级产品仓

# 用 source 模式的 SPL 生成 vendor IDB（idblock：RKNS 头 + FlashData/TPL +
# FlashBoot/SPL）。走 Firefly SDK rkbin 的 vendor 工具（boot_merger + rk_sign_tool）：
# boot_merger <ini> -> boot_merger idb -l -n -> rk_sign_tool sb --idb ->
# OTP_RSA_HASH = sha256(head[0x200..0x200+k+48])。
python3 scripts/mkidb.py --spl $UBB/spl/u-boot-spl.bin --out imgs/idb.bin
#   签名版本：--sign keys/rehearsal-sign.pem --hash-out keys/idb-fp.bin

# 生成带 GPT 的 eMMC 镜像（uboot/misc/boot_a/rootfs_a/rootfs_b/boot_b/userdata）；
# IDB 写在 LBA64（真实 BootROM 槽位），因此不需要 bootrom-idb=
python3 scripts/mkemmc.py -o imgs/emmc.img --idb imgs/idb.bin \
        --uboot $UBB/abpack/uboot-ab-src.img

# E 链镜像：boot_a 放 ext4（Image + 精简 dtb + boot.scr），rootfs_a 放根文件系统
bash scripts/mklinuxdemo.sh        # -> imgs/emmc-linux.img
```

### 运行与演示

```sh
./scripts/run.sh                   # 无头启动，串口输出到 logs/boot.log
SERIAL=stdio ./scripts/run.sh      # 交互式

python3 scripts/linuxdemo.py       # E 链 -> Linux 用户态（13/13）
bash scripts/secure-boot-demo.sh   # 安全启动门禁矩阵 A-H（模型熔丝）
python3 scripts/shelldemo.py       # shell + ext4 上的 boot.scr（11/11）
python3 scripts/pscidemo.py        # PSCI 暖启动唤醒演示（7/7）
python3 scripts/rpmbdemo.py        # eMMC RPMB 协议演示（17/17）
ls scripts/optee-rpmb-test/        # OP-TEE 经 RPMB 的安全存储测试套件
python3 scripts/otp-rpmb-monitor.py show --data 1   # 解码 otp.bin / rpmb.bin
```

`scripts/shelldemo.py` 与 `scripts/pscidemo.py` 需要 `imgs/emmc-demo.img`；`scripts/mkbootfs-demo.sh` 会重建它的 `boot_a` 载荷（含 `boot.scr` 的 ext4）。

### 手动启动

整条链由镜像驱动：机器只需要挂上 eMMC。BootROM 从 LBA64 读 vendor IDB，SPL 从 `uboot` 分区加载 FIT，之后 BL31 / OP-TEE / U-Boot / Linux 自动接力。手动启动就是直接起 QEMU：

```sh
# 无头：串口输出到 logs/boot.log
./qemu/build/qemu-system-aarch64 \
  -M rk3588-reh,otp-file=imgs/otp.bin \
  -cpu cortex-a55 -smp 4 -m 2048 -nodefaults -display none \
  -serial file:logs/boot.log \
  -drive if=none,id=mmc,format=raw,file=imgs/emmc.img

# 交互式：串口控制台 + QEMU monitor 接到当前终端
./qemu/build/qemu-system-aarch64 \
  -M rk3588-reh,otp-file=imgs/otp.bin \
  -cpu cortex-a55 -smp 4 -m 2048 -nodefaults -display none \
  -serial mon:stdio \
  -drive if=none,id=mmc,format=raw,file=imgs/emmc.img
```

- 换 `file=` 即可启动别的镜像：`imgs/emmc-demo.img` 最后停在 U-Boot `=>` 提示符；`imgs/emmc-linux.img` 会一路进 Linux（对这张镜像把 `-M` 加上 `bl31-warmboot=0xff100000` 并用 `-m 2688`）。
- 不写 `bootrom-idb=` 时 BootROM 读 LBA64 的 IDB；在 `-M` 里加 `bootrom-idb=imgs/idb-signed.bin` 可以覆盖（不用重建镜像就能试另一个 IDB 或签名）。
- `-serial mon:stdio` 是串口 + monitor 复用：Ctrl-A c 切 monitor，Ctrl-A x 退出 QEMU，Ctrl-C 发给 guest。mux 的转义字母**区分大小写**，必须是小写 `Ctrl-A x`（不是 `Ctrl-A X`）；前缀是 Ctrl-A（注意 GNU screen 本身把 Ctrl-A 当自己的前缀，在 screen 里要先按 `Ctrl-A a` 把字面 Ctrl-A 送进去，再按 x）。U-Boot 的 `bootdelay=0`，要打断自动启动就从上电起反复发 Ctrl-C；`emmc-demo` 这张镜像本身也会走到 `=>`。
- Linux 控制台：串口出现 `a588 login:` 后，用 `root` 登录，口令取产品仓库 `conf/site.local.conf` 的 `IMAGE_ROOT_PASSWORD`（当前为 `cemos`）。
- `run.sh` 也支持同样的参数：

```sh
MACHINE=rk3588-reh,otp-file=imgs/otp.bin,bl31-warmboot=0xff100000 \
MEM=2688 IMG=imgs/emmc-linux.img SERIAL=stdio ./scripts/run.sh
```

`MACHINE`、`IMG`、`MEM`、`SMP`、`SERIAL`（`file` 或 `stdio`）都可覆盖；默认 `MACHINE=rk3588-reh,otp-file=imgs/otp.bin`、`IMG=imgs/emmc.img`。镜像本身可以用上面的 `scripts/mkidb.py` + `scripts/mkemmc.py` 手工拼出来。

## 仓库布局

| 路径 | 内容 |
| --- | --- |
| `qemu/` | git 子模块：上游 QEMU v8.2.2（固定版本）+ `qemu/build`（已忽略） |
| `patches/qemu/` | 全部 QEMU 改动，6 个补丁的系列（机器、sOTP/OTPC、GIC-600 TYPER、sdhci 修复、eMMC/RPMB、crypto hash 引擎）+ README / pc-bios 占位清单 |
| `scripts/` | IDB/eMMC 镜像构建（`mkidb.py`、`mkemmc.py`）、演示运行器、OTP/RPMB 监视器、`burn-fuse.py`、`optee-rpmb-key.py`、`optee-rpmb-test/`、`qemu-prepare.sh`（应用 QEMU 补丁系列） |
| `keys/` | 排练密钥（`rehearsal-sign.pem`、`idb-fp.bin` = vendor OTP_RSA_HASH）——**仅排练用** |
| `evidence/` | 通过运行的抓取日志 |
| `patches-suggested/` | 在临时构建中验证过的源码修复补丁（SPL↔BL31 slots / TEE FDT args、SPL 早期 FDT 重定位） |
| `docs/` | 笔记（PSCI core2+）+ 按时间排序的状态日志 |
| `imgs/`、`logs/`、`qemu/` | 生成物 / 已 gitignore |

机器选项：`-M rk3588-reh,bootrom-idb=FILE,otp-file=FILE,rpmb-file=FILE,bl31-warmboot=ADDR,bl31-param-slot=on|off`。`bootrom-idb` 接收 vendor IDB（idblock）；不指定时 BootROM 从所挂 eMMC 镜像的 LBA64 读取 IDB（与真芯片同一槽位）。

## 机器建模内容

| 模块 | 位置 | 保真度 |
| --- | --- | --- |
| BootROM 逻辑 | 机器内 C（`patches/qemu/0001` → `hw/arm/rk3588_reh.c`） | vendor IDB（RKNS/RKSS）解析 + OTP_RSA_HASH + RSA-PSS 验签 + payload sha256、ATAG 构造、trampoline |
| OTPC（sOTP） | 一个 `rk3588-otpc`：安全窗口 @0xfe3a0000 + 非安全窗口 @0xfecc0000 | FSM（AUTO_CTRL/AUTO_EN/INT_ST/DOUT0-7 burst/PDIN0）+ 5.10 `rockchip-otp` nvmem；**一份**共享的 0x400 字一次性 OR 熔丝数组，持久化到 `otp-file`；非安全窗口只能访问字 0x300..0x3FF |
| IDB 校验 | vendor 头（2048 B）：OTP_RSA_HASH = sha256(head+0x200, k+48) 对比字 0x270..0x277；RSA-PSS（SHA-256、MGF1-SHA-256、sLen=32）对 sha256(head[0..0x600])；payload sha256 描述符（FlashData/FlashBoot） | 熔丝使能字节 word[8] 低字节 0xff ⇒ 仅签名（"RKSS"）；未签名 "RKNS" 只在熔丝关闭时放行 |
| CRU PLL / CRU 窗口 | io shim @0xfd7c0000 | 9 个 PLL 锁定状态字；带状态的 CRU 窗口 @0xfd7c0000（门控状态镜像），供 vendor TEE 时钟路径使用 |
| SD/eMMC 主机 | 上游 generic-sdhci @0xfe2e0000 + `sd-card-mmc` | JEDEC eMMC（EXT_CSD、CMD6、Auto-CMD23），SPL 和 5.10 内核都能挂载；**RPMB 分区**：CMD6 PARTITION_CONFIG 路由、带 HMAC-SHA256 的 JEDEC 帧、写计数器、密钥编程、持久化 `rpmb-file` |
| SD 插槽 0xfe2c0000 | catch-all sink | 读 0 == 空槽（SPL 日志与板子一致） |
| DW APB UART 0xfeb50000 | serial-mm（regshift2）+ 扩展 shim @+0x20，IRQ -> GIC SPI 333 | SPL DM putc 轮询的 USR(0x7c) 空闲位；fiq-debugger tty（ttyFIQ0，板级控制台）收到 RX 中断，登录输入可用 |
| PMU IRAM | RAM @0xff100000 64K | BL31 sysram 切片（`bl31_0xff100000.bin`，FIT atf-3）加载于此 |
| PMU 状态应答 | SYSGRF 0xfd58c38c + PMU_BASE+0x8080 | 自动应答的 nonboot-cpu-down 握手；PMU2_CPU_AUTO_PWR_CON 唤醒钩子（`bl31-warmboot`） |
| GICv3 | 上游 `arm-gicv3` + `gic600-typer` 属性补丁 | GICD@0xfe600000、GICR@0xfe680000、LPI 帧 |
| TRNG_V1 | @0xfe378000 | VERSION=0x46BC、ISTAT.RAND_RDY、CTRL 触发后用主机熵重播种 8 个 RAND 字 |
| crypto v2 | `rk3588-crypto` @0xfe370000 | hash 引擎（HASH_CTL / DMA LLI START-RESTART / INT_ST / HASH_VALID / DOUT）：为 vendor SPL 的 `CONFIG_SPL_FIT_HW_CRYPTO` 路径做 SHA-256 流式哈希；cipher/PKA/RNG 引擎未建模 |
| SARADC | 占位 @0xfec10000 | 悬空输入返回满量程（避免误报 download-key 按下） |
| PMU MCU 等 | 未建模 | 既有决定：本 SoC 不对用户暴露 MCU |
| catch-all sink | 0x80000000–0xffffffff RAZ/WI，**优先级 -1** | 只兜洞：真实 RAM + 所有已建模设备 |
| CPU | 8× cortex-a55，`has_el3=true`，复位仅释放 1 核，从核 start-powered-off，pa-bits=48 | |

## 从 vendor 树钉下来的启动链事实

- **SPL ELF**：PT_LOAD vaddr 0 filesz 0x3b6d0 + vaddr 0x3fe0000 memsz 0xa00 ⇒ SPL 必须加载到地址 0（`CONFIG_SPL_TEXT_BASE=0`）。
- **BootROM** 必须交出可用的 SP；机器内的 trampoline 位于 SPL bss 洞 0x3fe0000，重写 word0（仅当它解码为分支指令时才改）。SP = 0x3fe0900。
- **ATAGS** 位于 0x1FE000（不是 0x100）。
- **A/B**：`uboot` 分区共享；misc 的 `AvbABData`（+2048）必须与 `tools/bootctrl.py` 字节一致；SPL 能解析它（"A/B-slot: _a, successful: 0, tries-remain: 7"）。
- **OTP 读取路径**：SPL 的 `.S` blob 通过 OTP_S 设备读 word 8（`misc_otp_get_device(OTP_S=8)`、uclass MISC ioctl capability、CTRL=0x00080100 ……）来置 `Verified-boot: 1`。
- **SPL→BL31 交接**：仓库打补丁的 v2017 SPL `bl31_entry` 在 0x3fe0010 构造类型 0x101/0x102/0x103、大小 88/24/48 的 TF-A 参数链，x0 = 参数缓冲区跳 BL31。
- **FIT 组件**（`uboot-ab.img`，source 模式 ITS）：uboot@0x200000、atf-1（bl31）@0x40000、atf-2@0x5f000、atf-3@0xff100000、optee@0x08400000、fdt。这里有两版 SPL：scratch 版（`SPL_FIT_HW_CRYPTO` 关，软件 sha256）与产品 ubootbuild 版（`SPL_FIT_HW_CRYPTO` 开，走已建模的 `rk3588-crypto`）。
- **FIT 数据对齐**：SPL 的外部 FIT 数据路径（Rockchip fork `spl_fit_image_load`）临时缓冲只按 payload 长度分配，而块读是扇区向上取整（payload + 对齐开销）；`SPL_FIT_HW_CRYPTO` 开启时 crypto 驱动的 `crypto_hash_cache_alloc()` 正好落在溢出区，哈希就算到堆残值（"Bad hash"）。本树不改 u-boot，因此**每个 FIT 镜像的 `data-position` 必须 512 字节对齐**——当前 abpack FIT 按 0x400 对齐；`mkemmc.py` 现在会拒绝数据未对齐的 FIT。

## 本地修复的 QEMU 上游 bug

1. **INT_STATUS 的 DMA 位被 NISEN 门控**——按规范状态位应无条件置位（enable 只门控中断线）；u-boot 轮询的是原始 INT_STATUS。
2. **SDMA 跨页多块传输中断**（DMA 地址对齐时）——TRANSFERRING_DATA 期间重写 SYSAD 被静默忽略 → 传输流永远卡住。

两处补丁都在 `qemu/hw/sd/sdhci.c` 里以 `RK3588-reh` 标记（补丁 `patches/qemu/0004-*.patch`）。

## Vendor IDB（Rockchip "new IDB"）——已建模的格式

`qemu/` 里的 BootROM 现在消费的是真实 vendor 产物：由 `boot_merger idb -l -n`
从 loader 生成的 **idblock**、再由 `rk_sign_tool sb --idb` 签名（就是真实
RK3588 从 eMMC LBA64 读取的字节）。布局与校验步骤是从 vendor 工具/二进制逆向
出来的，并与 Firefly SDK 的 secure boot 文档交叉核对：

- 头（2048 B）：`RKNS`（未签名）/`RKSS`（已签名）；0x0c 标志（bit4/bit5 =
  RSA-2048/4096）；0x78 起哈希描述符（步长 0x58：起始扇区、扇区数、index、
  sha256），对应 FlashData（TPL/DDR init）与 FlashBoot（SPL）；0x200 起
  `n`（小端），随后 `e`（65537）、`c[16]`、0x15——这段"otp data"的 SHA-256
  即 OTP_RSA_HASH；0x600 起签名 = 对 SHA-256(head[0..0x600]) 的
  RSASSA-PSS（`hard_sign_pss`），sLen=32。
- BootROM：熔丝开启时校验签名 + OTP_RSA_HASH + 每个 payload 的 sha256；
  熔丝关闭时只校验 payload 哈希，未签名 `RKNS` 可启动；把 FlashBoot（SPL）
  加载到 0 并启动。

剩余保真度差距：TPL/DDR init 阶段（FlashData，`TPL_TEXT_BASE` 0xff001000）
只做哈希校验、不执行（排练 DRAM 是预置的）；USB 下载路径（`sl --loader`
作用在 `LDR ` loader 上——其 flash 头是混淆的）未被消费——BootROM 模型读的
是 idblock；hw crypto 的 hash 引擎已建模（SPL 的 FIT 哈希走它）；cipher/PKA/RNG 未建模。

## 持久化状态文件

- `imgs/otp.bin`——4 KiB OTP 熔丝数组（0x400 个小端 u32 字）；word[8] 低字节 0xff = 安全启动使能，字 0x270..0x277 = vendor OTP_RSA_HASH（IDB 头"otp data"的 sha256；`mkidb.py --hash-out` / `rk_sign_tool otp --hash`），字 0x300..0x3FF = 非安全区，word 0x104 = 排练 HUK（RPMB 密钥派生）。
- `imgs/rpmb.bin`——512 字节头（`RPMBREH1`、大端版本/数据大小/写计数器/key_set、32 字节认证密钥）+ 2 MiB RPMB 数据区。

`scripts/otp-rpmb-monitor.py show --data 1` 可解码；`watch` 实时打印 OTP/RPMB 事件与解码差异（样例见 `evidence/otp-monitor.log`、`evidence/rpmb-monitor.log`）。

## 安全启动：已实现 vs. 仍缺

### 已实现并验证

- BootROM 熔丝门禁（vendor IDB：RSA-PSS 头签名、OTP_RSA_HASH、payload sha256、使能字节）——门禁矩阵 A–H。
- 签名 SPL + 签名 FIT（RSA-2048、`SPL_FIT_SIGNATURE`、conf 签名、6 个镜像 `sha256 + OK`）→ BL31 → OP-TEE → U-Boot proper；篡改一字节被拒（M3 crown）。
- OTP/OTPC 模型：安全/非安全窗口、一次性 OR、FSM、5.10 nvmem、`burn-fuse.py`、监视器。
- OP-TEE `CFG_RPMB_FS=y` + eMMC RPMB 模型 + tee-supplicant（`RPMB_EMU=0`）+ AVB TA 安全存储端到端（rollback index、persist value）。
- source 模式 vbootkey 回退到 OP-TEE `rk_secure_boot` PTA（产品补丁 `0001`）。

### 仍缺 / 待办

1. **签名链没有接到 Linux**：E 链镜像用的是未签名 source FIT；`boot.scr` 用 `ext4load`+`booti` 加载 `Image`/dtb，没有签名校验；产品默认配置关闭 `SPL_FIT_SIGNATURE`/`FIT_SIGNATURE`（demo 要保留 shell）；crown 产物是归档件（无构建脚本），crown 日志止于 U-Boot proper（"No FIT image"）。
2. **启动期 AVB / vbootkey 走 RPMB**：u-boot 的 TEE client 丢失 RPC 结果（`0002-...diff.pending` 已停放）；打上后 OP-TEE 走 legacy RPMB 路径但启动随即坏掉（GPT 失效 → fastboot）。GPT 布局没有 `vbmeta` 分区，Android AVB 流程未启用。
3. **keyladder/hdcp（0xfe37xxxx）未建模**（vendor BL31 只是容忍其超时）。crypto@fe370000 的 **hash** 引擎已建模（SHA-256，供 SPL 的 `CONFIG_SPL_FIT_HW_CRYPTO` 路径）；cipher/PKA/RNG 引擎未建模——签 FIT 的 SPL 构建仍走软件 RSA。
4. **板厂 BL31 腿**：source SPL + 板厂 BL31 卡在 opteed SP-framework（需要 vendor MiniLoader SPL）；当前承载配置是 source SPL + source BL31。
5. **u-boot 侧 OTP/nvmem 驱动不匹配**（产品侧说明）：`rockchip_otp` 匹配 `rockchip,rk3588-otp`，而 DTS 是 `secure-otp@fe3a0000 / rockchip,rk3588-secure-otp` 且 `CONFIG_ROCKCHIP_EFUSE` 关闭 → `can't get otp device, ret=-19`。
6. **量产化**：密钥管理 / 真实烧写流程（目前只有排练密钥）；USB 下载 loader 路径（`sl --loader`/`LDR ` flash 头）与 TPL/DDR init 阶段未建模。
7. **杂项保真**：`scmi-smc` 未处理；sdhci/dwcmshc 的 vendor 寄存器 quirks 落在 RAZ/WI。

## 保真度注记

- `crypto@fe370000` hash 引擎已建模（SHA-256；vendor SPL `CONFIG_SPL_FIT_HW_CRYPTO`）；cipher/PKA/RNG 引擎未建模。
- keyladder/hdcp 未建模（容忍 vendor BL31 超时）。
- `scmi-smc` 未处理（时钟走直连 CRU）。
- IDB = vendor idblock（RKNS/RKSS），来自 eMMC LBA64 / `bootrom-idb=`；TPL/DDR init 执行与 USB loader 路径未建模。
- sdhci 主机 = generic-sdhci + SD/eMMC 卡模型；dwcmshc 的 vendor 寄存器 quirks 已容忍。

## 更多文档

- [`docs/STATUS-LOG.md`](docs/STATUS-LOG.md)——按时间排序的完整排查日志（英文；新的在前）。
- [`docs/notes-psci-core2-plus.md`](docs/notes-psci-core2-plus.md)——PSCI 从核（core2+）启动未结线。
- [`scripts/optee-rpmb-test/README.md`](scripts/optee-rpmb-test/README.md)——OP-TEE RPMB 排查与端到端测试套件。
- [`patches-suggested/`](patches-suggested/)——在临时构建中验证过的源码修复补丁。
