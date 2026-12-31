# rk3588-qemu — RK3588 BootROM / secure-boot rehearsal machine

**English** | [简体中文](README.zh-CN.md)

A QEMU machine (`rk3588-reh`) that boots the vendor-tree **U-Boot SPL (source build)** exactly the way the silicon BootROM chain does:

> IDB load → fuse-gated verify → ATAG fabrication → SPL@0 → A/B misc → FIT load+hash → BL31 (TF-A, EL3) → OP-TEE → U-Boot proper

With the source-mode configuration it reaches U-Boot proper and then Linux userspace. This repository is the **rehearsal host for the DC-A588 secure-boot story**; **nothing here ever touches the real device fuses** — OTP and RPMB are model state files (`imgs/otp.bin`, `imgs/rpmb.bin`).

Base: upstream **QEMU v8.2.2** as a git submodule (`qemu/`); the complete QEMU delta is a 6-patch series in `patches/qemu/`.

## Status at a glance

| block | state | evidence |
| --- | --- | --- |
| BootROM fuse gate + OTPC | **done** — vendor IDB parse + RSA-PSS head verify, OTP_RSA_HASH = sha256(otp data), payload sha256 descriptors, fuse enable byte, one-shot-OR fuse array, NS window, FSM, 5.10 nvmem | `scripts/secure-boot-demo.sh`, `evidence/otp-fuse-gate-vendor.log`, `evidence/otp-nvmem.log` |
| M1 — SPL cold boot | **done** | `scripts/run.sh` |
| M2 — source chain to U-Boot proper | **done** — SPL → BL31 2.13 → OP-TEE 4.10 → U-Boot 2017.09-kdev | `evidence/src-chain-no-pmu-error.log` |
| M3 — signed SPL/FIT chain (crown) | **done** — signed vendor IDB + signed FIT, six images verified, tamper rejected | `evidence/crown-full-chain-vendor.log`, `evidence/crown-tampered-reject-vendor.log` |
| E — eMMC boot → Linux userspace | **done** — `linuxdemo` 13/13 | `evidence/linux-boot.log` |
| E — Linux console login | **done** — `a588 login:` on ttyFIQ0 accepts `root` / `cemos`; `Ctrl-A x` quits | `evidence/linux-login.log` |
| eMMC RPMB partition | **done** — `rpmbdemo` 17/17 | `evidence/rpmb-demo.log` |
| OP-TEE secure storage over RPMB | **done** — AVB TA rollback index + persist value E2E | `evidence/optee-rpmb-storage.log` |
| demos | **done** — `shelldemo` 11/11, `pscidemo` 7/7 | `evidence/shell-demo.log`, `evidence/psci-wake-demo.log` |

The secure-boot fuse is **off** in the checked-in model state (`imgs/otp.bin` word[8] = 0, fingerprint words empty); `scripts/secure-boot-demo.sh` burns and resets it. Word 0x104 carries the rehearsal HUK used by the RPMB key derivation.

## Quick start

### Prerequisites

- the `qemu/` git submodule (upstream QEMU v8.2.2; `git submodule update --init --depth 1 qemu`)
- the sibling product repo's build products (source-mode FIT, kernel, rootfs) under its `tmp/work/` — consumed by `scripts/mklinuxdemo.sh` and friends
- python3

### Build QEMU

`qemu/` is a git submodule pinned to upstream **QEMU v8.2.2**
(`11aa0b1ff115b86160c4d37e7c37e6a6b13b77ea`); all QEMU changes are the patch
series under `patches/qemu/` (rehearsal machine, sOTP/OTPC model, GIC-600
TYPER property, sdhci fixes + Auto-CMD23, eMMC/RPMB card model, crypto v2
hash engine).

```sh
git submodule update --init --depth 1 qemu   # fetch QEMU v8.2.2 (pinned)
bash scripts/qemu-prepare.sh                 # reset qemu/ + apply patches/qemu/*.patch
cd qemu
./configure --target-list=aarch64-softmmu --disable-docs --disable-gtk \
            --disable-sdl --disable-vnc --disable-werror --disable-capstone
cd ..
ninja -C qemu/build qemu-system-aarch64
```

Re-run `scripts/qemu-prepare.sh` after editing the patches: it resets tracked
files and removes files added by a previous run (`qemu/build` is untouched).
The patches are `git format-patch` output, so `git -C qemu am
../patches/qemu/*.patch` works too.  See `patches/qemu/README.md` for the
series; the Ubuntu `+ds` tarball can be used instead of the submodule, but its
`pc-bios` strips the edk2 blobs — create empty stubs from
`patches/qemu/pc-bios-stublist.txt` before `configure`.

After `qemu-prepare.sh` the submodule shows modified/untracked content (the
patches are applied in its working tree) — that is expected; `git -C qemu
checkout -- . && git -C qemu clean -fd -- hw include` restores the pristine
v8.2.2 tree without touching `qemu/build`.

### Build images

> Note: some scripts (e.g. `scripts/mklinuxdemo.sh`, `scripts/secure-boot-demo.sh`,
> `scripts/mkbootfs-demo.sh`) contain absolute workspace paths from the author's
> checkout — adjust them for your own tree.

```sh
UBB=../xuanniao-image-project/tmp/work/uboot/ubootbuild   # sibling product repo

# vendor IDB (idblock: RKNS head + FlashData/TPL + FlashBoot/SPL) from the
# source-mode SPL.  Uses the Firefly SDK rkbin tools (boot_merger + rk_sign_tool)
# just like the vendor SDK flow: boot_merger <ini> -> boot_merger idb -l -n ->
# rk_sign_tool sb --idb -> OTP_RSA_HASH = sha256(head[0x200..0x200+k+48]).
python3 scripts/mkidb.py --spl $UBB/spl/u-boot-spl.bin --out imgs/idb.bin
#   signed variant: --sign keys/rehearsal-sign.pem --hash-out keys/idb-fp.bin

# eMMC image + GPT (uboot/misc/boot_a/rootfs_a/rootfs_b/boot_b/userdata);
# the IDB is written at LBA64 (the real BootROM slot), so no bootrom-idb= needed
python3 scripts/mkemmc.py -o imgs/emmc.img --idb imgs/idb.bin \
        --uboot $UBB/abpack/uboot-ab-src.img

# E-chain image: boot_a ext4 (Image + lean dtb + boot.scr) + rootfs_a
bash scripts/mklinuxdemo.sh        # -> imgs/emmc-linux.img
```

### Run and demos

```sh
./scripts/run.sh                   # headless boot, serial to logs/boot.log
SERIAL=stdio ./scripts/run.sh      # interactive

python3 scripts/linuxdemo.py       # E-chain -> Linux userspace (13/13)
bash scripts/secure-boot-demo.sh   # secure-boot gate matrix A-H (model fuses)
python3 scripts/shelldemo.py       # shell + boot.scr from ext4 (11/11)
python3 scripts/pscidemo.py        # PSCI warm-boot wake demo (7/7)
python3 scripts/rpmbdemo.py        # eMMC RPMB protocol demo (17/17)
ls scripts/optee-rpmb-test/        # OP-TEE secure-storage-over-RPMB test kit
python3 scripts/otp-rpmb-monitor.py show --data 1   # decode otp.bin / rpmb.bin
```

`scripts/shelldemo.py` and `scripts/pscidemo.py` expect `imgs/emmc-demo.img`; `scripts/mkbootfs-demo.sh` rebuilds its `boot_a` payload (ext4 with `boot.scr`).

### Manual boot

The chain is image-driven: the machine only needs the eMMC drive. The BootROM
reads the vendor IDB at LBA64, SPL loads the FIT from the `uboot` partition, and
BL31 / OP-TEE / U-Boot / Linux follow automatically. To boot by hand:

```sh
# headless: serial -> logs/boot.log
./qemu/build/qemu-system-aarch64 \
  -M rk3588-reh,otp-file=imgs/otp.bin \
  -cpu cortex-a55 -smp 4 -m 2048 -nodefaults -display none \
  -serial file:logs/boot.log \
  -drive if=none,id=mmc,format=raw,file=imgs/emmc.img

# interactive: serial console + QEMU monitor on the terminal
./qemu/build/qemu-system-aarch64 \
  -M rk3588-reh,otp-file=imgs/otp.bin \
  -cpu cortex-a55 -smp 4 -m 2048 -nodefaults -display none \
  -serial mon:stdio \
  -drive if=none,id=mmc,format=raw,file=imgs/emmc.img
```

- Change `file=` to boot another image: `imgs/emmc-demo.img` ends at the U-Boot
  `=>` prompt; `imgs/emmc-linux.img` goes to Linux (add
  `bl31-warmboot=0xff100000` to `-M` and use `-m 2688` for that image).
- Without `bootrom-idb=`, the BootROM reads the IDB from LBA64. Adding
  `bootrom-idb=imgs/idb-signed.bin` to `-M` overrides it (try another IDB or
  signature without rebuilding the image).
- `-serial mon:stdio` multiplexes serial and monitor: Ctrl-A c switches to the
  monitor, Ctrl-A x quits QEMU, Ctrl-C goes to the guest. The mux escape letter
  is case-sensitive — it must be lower-case (`Ctrl-A x`, not `Ctrl-A X`), and
  the prefix is Ctrl-A (some terminals/multiplexers such as GNU screen use
  Ctrl-A as their own prefix; send a literal Ctrl-A with `Ctrl-A a` there).
  U-Boot runs with
  `bootdelay=0`, so interrupt autoboot by sending Ctrl-C repeatedly from
  reset; the `emmc-demo` image reaches `=>` anyway.
- Linux console: wait for `a588 login:` on the serial line. The rehearsal
  rootfs logs in as `root` with `IMAGE_ROOT_PASSWORD` from the product repo's
  `conf/site.local.conf` (currently `cemos`).
- The same knobs are available in `run.sh`:

```sh
MACHINE=rk3588-reh,otp-file=imgs/otp.bin,bl31-warmboot=0xff100000 \
MEM=2688 IMG=imgs/emmc-linux.img SERIAL=stdio ./scripts/run.sh
```

`MACHINE`, `IMG`, `MEM`, `SMP` and `SERIAL` (`file` or `stdio`) can be
overridden; `MACHINE` defaults to `rk3588-reh,otp-file=imgs/otp.bin`, `IMG` to
`imgs/emmc.img`. The image itself can be built by hand with `scripts/mkidb.py`
and `scripts/mkemmc.py` as shown above.

## Repository layout

| path | contents |
| --- | --- |
| `qemu/` | git submodule: upstream QEMU v8.2.2 (pinned) + `qemu/build` (ignored) |
| `patches/qemu/` | the complete QEMU delta as a 6-patch series (machine, sOTP/OTPC, GIC-600 TYPER, sdhci fixes, eMMC/RPMB, crypto hash engine) + README / pc-bios stub list |
| `scripts/` | IDB/eMMC image builders (`mkidb.py`, `mkemmc.py`), demo runners, OTP/RPMB monitors, `burn-fuse.py`, `optee-rpmb-key.py`, `optee-rpmb-test/` kit, `qemu-prepare.sh` (apply the QEMU patch series) |
| `keys/` | rehearsal keys (`rehearsal-sign.pem`, `idb-fp.bin` = vendor OTP_RSA_HASH) — **rehearsal only** |
| `evidence/` | captured logs of the passing runs |
| `patches-suggested/` | source-fix patches validated in scratch builds (SPL↔BL31 slots / TEE FDT args, SPL early FDT relocation) |
| `docs/` | notes (PSCI core2+) + the chronological status log |
| `imgs/`, `logs/`, `qemu/` | generated / gitignored |

Machine options: `-M rk3588-reh,bootrom-idb=FILE,otp-file=FILE,rpmb-file=FILE,bl31-warmboot=ADDR,bl31-param-slot=on|off`.  `bootrom-idb` takes a vendor IDB (idblock); with it unset the BootROM reads the IDB from the attached eMMC image at LBA64 (same slot as silicon).

## What the machine models

| block | where | fidelity |
| --- | --- | --- |
| BootROM logic | in-machine C (`patches/qemu/0001` → `hw/arm/rk3588_reh.c`) | vendor IDB (RKNS/RKSS) parse + OTP_RSA_HASH + RSA-PSS verify + payload sha256, ATAG fabrication, trampoline |
| OTPC (sOTP) | one `rk3588-otpc`: secure window @0xfe3a0000 + non-secure window @0xfecc0000 | FSM (AUTO_CTRL/AUTO_EN/INT_ST/DOUT0-7 burst/PDIN0) + 5.10 `rockchip-otp` nvmem; **one** shared 0x400-word one-shot-OR fuse array persisted to `otp-file`; NS window can only touch words 0x300..0x3FF |
| IDB verify | vendor head (2048 B): OTP_RSA_HASH = sha256(head+0x200, k+48) vs words 0x270..0x277; RSA-PSS (SHA-256, MGF1-SHA-256, sLen=32) over sha256(head[0..0x600]); payload sha256 descriptors (FlashData/FlashBoot) | fuse enable byte word[8] low byte 0xff ⇒ signed-only ("RKSS"); unsigned "RKNS" accepted only with the fuse off |
| CRU PLL / CRU window | io shim @0xfd7c0000 | 9 PLL lock status words; stateful CRU window @0xfd7c0000 (gate-status mirror) for the vendor TEE clk path |
| SD/eMMC host | upstream generic-sdhci @0xfe2e0000 + `sd-card-mmc` | JEDEC eMMC (EXT_CSD, CMD6, Auto-CMD23), SPL+5.10 both attach; **RPMB partition**: CMD6 PARTITION_CONFIG routing, JEDEC frames with HMAC-SHA256, write counter, key programming, persistent `rpmb-file` |
| SD slot 0xfe2c0000 | catch-all sink | read-0 == empty slot (SPL logs like the board) |
| DW APB UART 0xfeb50000 | serial-mm (regshift2) + ext shim @+0x20, IRQ -> GIC SPI 333 | USR(0x7c) idle bits for SPL DM putc; the fiq-debugger tty (ttyFIQ0, the board console) gets RX interrupts so login input works |
| PMU IRAM | RAM @0xff100000 64K | BL31 sysram slice (`bl31_0xff100000.bin`, FIT atf-3) loads there |
| PMU status ack | SYSGRF 0xfd58c38c + PMU_BASE+0x8080 | auto-asserted nonboot-cpu-down handshake; PMU2_CPU_AUTO_PWR_CON wake hook (`bl31-warmboot`) |
| GICv3 | upstream `arm-gicv3` + `gic600-typer` property patch | GICD@0xfe600000, GICR@0xfe680000, LPI frames |
| TRNG_V1 | @0xfe378000 | VERSION=0x46BC, ISTAT.RAND_RDY, CTRL kick reseeds 8 RAND words from host entropy |
| crypto v2 | `rk3588-crypto` @0xfe370000 | hash engine (HASH_CTL / DMA LLI START-RESTART / INT_ST / HASH_VALID / DOUT): SHA-256 streaming for the vendor SPL's `CONFIG_SPL_FIT_HW_CRYPTO` path; cipher/PKA/RNG engines not modelled |
| SARADC | stub @0xfec10000 | floating input returns full scale (no phantom download-key press) |
| PMU MCU etc. | not modeled | per standing decision: no user-facing MCU on this SoC |
| catch-all sink | 0x80000000–0xffffffff RAZ/WI, **priority -1** | holes only: real RAM + every modelled device |
| CPUs | 8× cortex-a55, `has_el3=true`, 1 onlined by reset, secondaries start-powered-off, pa-bits=48 | |

## Boot chain facts pinned from the vendor tree

- **SPL ELF**: PT_LOAD vaddr 0 filesz 0x3b6d0 + vaddr 0x3fe0000 memsz 0xa00 ⇒ SPL must be loaded at address 0 (`CONFIG_SPL_TEXT_BASE=0`).
- **BootROM** must deliver a live SP; the in-machine trampoline lives in the SPL bss-hole at 0x3fe0000 and rewrites word0 (guarded: only if it decodes as a branch). SP = 0x3fe0900.
- **ATAGS** live at 0x1FE000 (not 0x100).
- **A/B**: the `uboot` partition is shared; misc `AvbABData` @+2048 must match `tools/bootctrl.py`; SPL parses it ("A/B-slot: _a, successful: 0, tries-remain: 7").
- **OTP read path**: SPL's `.S` blob reads word 8 through the OTP_S device (`misc_otp_get_device(OTP_S=8)`, uclass MISC ioctl capability, CTRL=0x00080100 …) for `Verified-boot: 1`.
- **SPL→BL31 handoff**: repo-patched v2017 SPL `bl31_entry` builds TF-A param chain types 0x101/0x102/0x103 with sizes 88/24/48 at 0x3fe0010, jumps BL31 with x0 = param buffer.
- **FIT components** (`uboot-ab.img`, source-mode ITS): uboot@0x200000, atf-1 (bl31)@0x40000, atf-2@0x5f000, atf-3@0xff100000, optee@0x08400000, fdt. Two SPL builds are in play: the scratch (`SPL_FIT_HW_CRYPTO` off, software sha256) and the product ubootbuild one (`SPL_FIT_HW_CRYPTO` on, hash via the modelled `rk3588-crypto` block).
- **FIT data alignment**: the SPL's external-FIT-data path (Rockchip fork `spl_fit_image_load`) sizes its temporary buffer for the payload only while the block read is sector-rounded (payload + alignment overhead); with `SPL_FIT_HW_CRYPTO` the crypto driver's `crypto_hash_cache_alloc()` lands in that overflow and the hash covers heap garbage ("Bad hash").  With no u-boot fix in this tree, **every FIT image `data-position` must be 512-aligned** — the current abpack FIT does that at 0x400; `mkemmc.py` now refuses FITs with unaligned image data.

## QEMU upstream bugs fixed locally

1. **INT_STATUS DMA bit gated behind NISEN** — spec says status bits set unconditionally (enable only gates the signal line); u-boot polls INT_STATUS raw.
2. **SDMA multi-block page-boundary break** (aligned DMA addr) — the SYSAD reprogram path while TRANSFERRING_DATA was silently ignored → stream stalls forever.

Both patches are marked `RK3588-reh` inline in `qemu/hw/sd/sdhci.c` (patch `patches/qemu/0004-*.patch`).

## Vendor IDB (the Rockchip "new IDB") — modelled format

`qemu/`'s BootROM consumes the real vendor artifact: the **idblock** produced by
`boot_merger idb -l -n` from the loader and signed by `rk_sign_tool sb --idb`
(the bytes a real RK3588 reads from eMMC LBA64).  The layout and the
verification steps were reverse-engineered from the vendor tools/binaries and
cross-checked against the Firefly SDK secure-boot docs:

- head (2048 B): `RKNS` (unsigned) / `RKSS` (signed); flags @0x0c (bit4/bit5 =
  RSA-2048/4096); hash descriptors @0x78 (stride 0x58: start sector, sector
  count, index, sha256) for FlashData (TPL/DDR init) and FlashBoot (SPL);
  `n` (little-endian) @0x200, then `e` (65537), `c[16]`, 0x15 — the "otp
  data" whose SHA-256 is the OTP_RSA_HASH; signature @0x600 = RSASSA-PSS
  (`hard_sign_pss`) over SHA-256(head[0..0x600]) with sLen = 32.
- BootROM: verify with the fuse on: signature + OTP_RSA_HASH + every payload
  hash; fuse off: payload hashes only, unsigned `RKNS` boots; load FlashBoot
  (SPL) at 0 and start it.

Remaining fidelity gaps: the TPL/DDR-init stage (FlashData, `TPL_TEXT_BASE`
0xff001000) is hash-verified but not executed (rehearsal DRAM is
pre-initialised); the USB-download path (`sl --loader` on the `LDR ` loader —
its flash head is obfuscated) is not consumed — the BootROM model reads the
idblock; the hw crypto engine is not modelled (the rehearsal SPL uses the
software path).

## Persistent state files

- `imgs/otp.bin` — 4 KiB OTP fuse array (0x400 LE u32 words); word[8] low byte 0xff = secure-boot enable, words 0x270..0x277 = vendor OTP_RSA_HASH (sha256 of the IDB head "otp data"; `mkidb.py --hash-out` / `rk_sign_tool otp --hash`), words 0x300..0x3FF = non-secure area, word 0x104 = rehearsal HUK (RPMB key derivation).
- `imgs/rpmb.bin` — 512-byte header (`RPMBREH1`, BE version/data-size/write-counter/key_set, 32-byte auth key) + 2 MiB RPMB data area.

`scripts/otp-rpmb-monitor.py show --data 1` decodes them; `watch` prints live OTP/RPMB events with decoded diffs (samples in `evidence/otp-monitor.log`, `evidence/rpmb-monitor.log`).

## Secure boot: implemented vs. missing

### Implemented and verified

- BootROM fuse gate (vendor IDB: RSA-PSS head signature, OTP_RSA_HASH, payload sha256, enable byte) — gate matrix A–H.
- Signed SPL + signed FIT (RSA-2048, `SPL_FIT_SIGNATURE`, conf signature, 6 images `sha256 + OK`) → BL31 → OP-TEE → U-Boot proper; one-byte tamper rejected (M3 crown).
- OTP/OTPC model: secure/NS windows, one-shot-OR, FSM, 5.10 nvmem, `burn-fuse.py`, monitor.
- OP-TEE `CFG_RPMB_FS=y` + eMMC RPMB model + tee-supplicant (`RPMB_EMU=0`) + AVB TA secure storage E2E (rollback index, persist value).
- source-mode vbootkey fallback to the OP-TEE `rk_secure_boot` PTA (product patch `0001`).

### Missing / open

1. **Signed chain does not continue into Linux**: the E-chain image uses the unsigned source FIT; `boot.scr` loads `Image`/dtb via `ext4load`+`booti` without signature checks; the product default config has `SPL_FIT_SIGNATURE`/`FIT_SIGNATURE` off (demo keeps the shell); crown artifacts are archived (no build script) and the crown log stops at U-Boot proper ("No FIT image").
2. **Boot-time AVB / vbootkey over RPMB**: the u-boot TEE client drops the RPC result (`0002-...diff.pending` parked); with it OP-TEE takes the legacy RPMB path but the boot breaks (GPT invalid → fastboot). The GPT has no `vbmeta` partition, so the Android AVB flow is not exercised.
3. **keyladder/hdcp (0xfe37xxxx) not modeled** (vendor BL31 only tolerates their timeouts).  The crypto@fe370000 **hash** engine is modelled (SHA-256 for the SPL's `CONFIG_SPL_FIT_HW_CRYPTO` path); its cipher/PKA/RNG engines are not — the signed-FIT SPL build still uses the software RSA path.
4. **Board BL31 leg**: source SPL + board BL31 stalls in the opteed SP-framework (needs the vendor MiniLoader SPL); the carried configuration is source SPL + source BL31.
5. **u-boot-side OTP/nvmem driver mismatch** (product note): `rockchip_otp` matches `rockchip,rk3588-otp` while the DTS has `secure-otp@fe3a0000 / rockchip,rk3588-secure-otp` and `CONFIG_ROCKCHIP_EFUSE` is off → `can't get otp device, ret=-19`.
6. **Productionization**: key management / real fuse-burn flow (rehearsal keys only); the USB-download loader path (`sl --loader`/`LDR ` flash head) and the TPL/DDR-init stage are not modelled.
7. **Misc fidelity**: `scmi-smc` unhandled; sdhci/dwcmshc vendor quirks land in RAZ/WI.

## Fidelity notes

- `crypto@fe370000` hash engine modelled (SHA-256; vendor SPL `CONFIG_SPL_FIT_HW_CRYPTO`); cipher/PKA/RNG engines not modelled.
- keyladder/hdcp not modeled (vendor BL31 timeouts tolerated).
- `scmi-smc` unhandled (clk goes via direct CRU).
- IDB = vendor idblock (RKNS/RKSS) from eMMC LBA64 / `bootrom-idb=`; TPL/DDR-init execution and the USB loader path are not modelled.
- sdhci host = generic-sdhci + SD/eMMC card model; dwcmshc vendor-reg quirks tolerated.

## More docs

- [`docs/STATUS-LOG.md`](docs/STATUS-LOG.md) — full chronological investigation log (English; newest first).
- [`docs/notes-psci-core2-plus.md`](docs/notes-psci-core2-plus.md) — PSCI bring-up beyond the first secondary (open thread).
- [`scripts/optee-rpmb-test/README.md`](scripts/optee-rpmb-test/README.md) — OP-TEE RPMB investigation + E2E test kit.
- [`patches-suggested/`](patches-suggested/) — source-fix patches validated in scratch builds.
