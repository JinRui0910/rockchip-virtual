# rk3588-qemu — RK3588 BootROM / secure-boot rehearsal machine

**English** | [简体中文](README.zh-CN.md)

A QEMU machine (`rk3588-reh`) that boots the vendor-tree **U-Boot SPL (source build)** exactly the way the silicon BootROM chain does:

> container load → fuse-gated verify → ATAG fabrication → SPL@0 → A/B misc → FIT load+hash → BL31 (TF-A, EL3) → OP-TEE → U-Boot proper

With the source-mode configuration it reaches U-Boot proper and then Linux userspace. This repository is the **rehearsal host for the DC-A588 secure-boot story**; **nothing here ever touches the real device fuses** — OTP and RPMB are model state files (`imgs/otp.bin`, `imgs/rpmb.bin`).

Base: upstream **QEMU v8.2.2** as a git submodule (`qemu/`); the complete QEMU delta is a 5-patch series in `patches/qemu/`.

## Status at a glance

| block | state | evidence |
| --- | --- | --- |
| BootROM fuse gate + OTPC | **done** — RSA-4096 QIDB verify, fuse enable byte, pubkey fingerprint, one-shot-OR fuse array, NS window, FSM, 5.10 nvmem | `scripts/secure-boot-demo.sh`, `evidence/otp-fuse-gate.log`, `evidence/otp-nvmem.log` |
| M1 — SPL cold boot | **done** | `scripts/run.sh` |
| M2 — source chain to U-Boot proper | **done** — SPL → BL31 2.13 → OP-TEE 4.10 → U-Boot 2017.09-kdev | `evidence/src-chain-no-pmu-error.log` |
| M3 — signed SPL/FIT chain (crown) | **done** — signed QIDB + signed FIT, six images verified, tamper rejected | `evidence/crown-full-chain.log`, `evidence/crown-tampered-reject.log` |
| E — eMMC boot → Linux userspace | **done** — `linuxdemo` 13/13 | `evidence/linux-boot.log` |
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
TYPER property, sdhci fixes + Auto-CMD23, eMMC/RPMB card model).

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

# QIDB container (BootROM input) from the source-mode SPL
python3 scripts/mkqidb.py -o imgs/qidb.bin -e "spl@0x0:$UBB/spl/u-boot-spl.bin"
#   signed variant: --sign keys/rehearsal-sign.pem --fingerprint-out keys/qidb-fp.bin

# eMMC image + GPT (uboot/misc/boot_a/rootfs_a/rootfs_b/boot_b/userdata)
python3 scripts/mkemmc.py -o imgs/emmc.img --idb imgs/qidb.bin \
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

## Repository layout

| path | contents |
| --- | --- |
| `hw/`, `include/` | authoritative machine (`rk3588_reh.c`) + OTPC model (`rockchip_otpc.c` / `.h`) |
| `qemu/` | git submodule: upstream QEMU v8.2.2 (pinned) + `qemu/build` (ignored) |
| `patches/qemu/` | the complete QEMU delta as a 5-patch series (machine, sOTP/OTPC, GIC-600 TYPER, sdhci fixes, eMMC/RPMB) + README / pc-bios stub list |
| `scripts/` | QIDB/eMMC image builders, demo runners, OTP/RPMB monitors, `burn-fuse.py`, `optee-rpmb-key.py`, `optee-rpmb-test/` kit, `qemu-prepare.sh` (apply the QEMU patch series) |
| `keys/` | rehearsal keys (`rehearsal-sign.pem`, `qidb-fp.bin`) — **rehearsal only** |
| `evidence/` | captured logs of the passing runs |
| `patches-suggested/` | source-fix patches validated in scratch builds (SPL↔BL31 slots / TEE FDT args, SPL early FDT relocation) |
| `docs/` | notes (PSCI core2+) + the chronological status log |
| `imgs/`, `logs/`, `qemu/` | generated / gitignored |

Machine options: `-M rk3588-reh,bootrom-idb=FILE,otp-file=FILE,rpmb-file=FILE,bl31-warmboot=ADDR,bl31-param-slot=on|off`.

## What the machine models

| block | where | fidelity |
| --- | --- | --- |
| BootROM logic | in-machine C (`patches/qemu/0001` → `hw/arm/rk3588_reh.c`) | fuse-gated container verify, ATAG fabrication, trampoline |
| OTPC (sOTP) | one `rk3588-otpc`: secure window @0xfe3a0000 + non-secure window @0xfecc0000 | FSM (AUTO_CTRL/AUTO_EN/INT_ST/DOUT0-7 burst/PDIN0) + 5.10 `rockchip-otp` nvmem; **one** shared 0x400-word one-shot-OR fuse array persisted to `otp-file`; NS window can only touch words 0x300..0x3FF |
| QIDB verify | SHA-256 + RSA-4096 e=65537 PKCS#1v1.5 | fuse enable byte word[8] low byte 0xff ⇒ signed-only; fingerprint vs words 0x270..0x277 |
| CRU PLL / CRU window | io shim @0xfd7c0000 | 9 PLL lock status words; stateful CRU window @0xfd7c0000 (gate-status mirror) for the vendor TEE clk path |
| SD/eMMC host | upstream generic-sdhci @0xfe2e0000 + `sd-card-mmc` | JEDEC eMMC (EXT_CSD, CMD6, Auto-CMD23), SPL+5.10 both attach; **RPMB partition**: CMD6 PARTITION_CONFIG routing, JEDEC frames with HMAC-SHA256, write counter, key programming, persistent `rpmb-file` |
| SD slot 0xfe2c0000 | catch-all sink | read-0 == empty slot (SPL logs like the board) |
| DW APB UART 0xfeb50000 | serial-mm (regshift2) + ext shim @+0x20 | USR(0x7c) idle bits for SPL DM putc |
| PMU IRAM | RAM @0xff100000 64K | BL31 sysram slice (`bl31_0xff100000.bin`, FIT atf-3) loads there |
| PMU status ack | SYSGRF 0xfd58c38c + PMU_BASE+0x8080 | auto-asserted nonboot-cpu-down handshake; PMU2_CPU_AUTO_PWR_CON wake hook (`bl31-warmboot`) |
| GICv3 | upstream `arm-gicv3` + `gic600-typer` property patch | GICD@0xfe600000, GICR@0xfe680000, LPI frames |
| TRNG_V1 | @0xfe378000 | VERSION=0x46BC, ISTAT.RAND_RDY, CTRL kick reseeds 8 RAND words from host entropy |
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
- **FIT components** (`uboot-ab.img`, source-mode ITS): uboot@0x200000, atf-1 (bl31)@0x40000, atf-2@0x5f000, atf-3@0xff100000, optee@0x08400000, fdt. SPL hashes with software sha256 (`CONFIG_SPL_FIT_HW_CRYPTO` off + `SPL_SHA256_SUPPORT` on); the vendor prebuilt MiniLoaderAll uses the hw crypto engine (crypto@fe370000, not modeled).

## QEMU upstream bugs fixed locally

1. **INT_STATUS DMA bit gated behind NISEN** — spec says status bits set unconditionally (enable only gates the signal line); u-boot polls INT_STATUS raw.
2. **SDMA multi-block page-boundary break** (aligned DMA addr) — the SYSAD reprogram path while TRANSFERRING_DATA was silently ignored → stream stalls forever.

Both patches are marked `RK3588-reh` inline in `qemu/hw/sd/sdhci.c` (patch `patches/qemu/0004-*.patch`).

## QIDB container (deliberate deviation)

Vendor LDR bit-format + vendor signing blobs were unavailable/undecoded on purpose — QIDB is our own clean container the in-machine BootROM understands; payload layout and fuse semantics mirror the real contract (`scripts/mkqidb.py` ↔ BootROM C byte-identical offsets). Documented as a fidelity gap, not a claim of vendor equivalence.

## Persistent state files

- `imgs/otp.bin` — 4 KiB OTP fuse array (0x400 LE u32 words); word[8] low byte 0xff = secure-boot enable, words 0x270..0x277 = QIDB pubkey fingerprint, words 0x300..0x3FF = non-secure area, word 0x104 = rehearsal HUK (RPMB key derivation).
- `imgs/rpmb.bin` — 512-byte header (`RPMBREH1`, BE version/data-size/write-counter/key_set, 32-byte auth key) + 2 MiB RPMB data area.

`scripts/otp-rpmb-monitor.py show --data 1` decodes them; `watch` prints live OTP/RPMB events with decoded diffs (samples in `evidence/otp-monitor.log`, `evidence/rpmb-monitor.log`).

## Secure boot: implemented vs. missing

### Implemented and verified

- BootROM fuse gate (RSA-4096 QIDB, enable byte, fingerprint) — gate matrix A–H.
- Signed SPL + signed FIT (RSA-2048, `SPL_FIT_SIGNATURE`, conf signature, 6 images `sha256 + OK`) → BL31 → OP-TEE → U-Boot proper; one-byte tamper rejected (M3 crown).
- OTP/OTPC model: secure/NS windows, one-shot-OR, FSM, 5.10 nvmem, `burn-fuse.py`, monitor.
- OP-TEE `CFG_RPMB_FS=y` + eMMC RPMB model + tee-supplicant (`RPMB_EMU=0`) + AVB TA secure storage E2E (rollback index, persist value).
- source-mode vbootkey fallback to the OP-TEE `rk_secure_boot` PTA (product patch `0001`).

### Missing / open

1. **Signed chain does not continue into Linux**: the E-chain image uses the unsigned source FIT; `boot.scr` loads `Image`/dtb via `ext4load`+`booti` without signature checks; the product default config has `SPL_FIT_SIGNATURE`/`FIT_SIGNATURE` off (demo keeps the shell); crown artifacts are archived (no build script) and the crown log stops at U-Boot proper ("No FIT image").
2. **Boot-time AVB / vbootkey over RPMB**: the u-boot TEE client drops the RPC result (`0002-...diff.pending` parked); with it OP-TEE takes the legacy RPMB path but the boot breaks (GPT invalid → fastboot). The GPT has no `vbmeta` partition, so the Android AVB flow is not exercised.
3. **HW crypto (crypto@fe370000) and keyladder/hdcp (0xfe37xxxx) not modeled**: the signed chain uses software RSA/SHA (`RSA_SOFTWARE_EXP`); vendor SPL uses the hw engine; vendor BL31 only tolerates keyladder/hdcp timeouts.
4. **Board BL31 leg**: source SPL + board BL31 stalls in the opteed SP-framework (needs the vendor MiniLoader SPL); the carried configuration is source SPL + source BL31.
5. **u-boot-side OTP/nvmem driver mismatch** (product note): `rockchip_otp` matches `rockchip,rk3588-otp` while the DTS has `secure-otp@fe3a0000 / rockchip,rk3588-secure-otp` and `CONFIG_ROCKCHIP_EFUSE` is off → `can't get otp device, ret=-19`.
6. **Productionization**: key management / real fuse-burn flow (rehearsal keys only); QIDB is our own container, not the vendor LDR format.
7. **Misc fidelity**: `scmi-smc` unhandled; sdhci/dwcmshc vendor quirks land in RAZ/WI.

## Fidelity notes

- `crypto@fe370000` (hw SHA engine) not modeled — vendor SPL uses it; rehearsal SPL uses SW.
- keyladder/hdcp not modeled (vendor BL31 timeouts tolerated).
- `scmi-smc` unhandled (clk goes via direct CRU).
- QIDB is a clean container of our own (documented deviation).
- sdhci host = generic-sdhci + SD/eMMC card model; dwcmshc vendor-reg quirks tolerated.

## More docs

- [`docs/STATUS-LOG.md`](docs/STATUS-LOG.md) — full chronological investigation log (English; newest first).
- [`docs/notes-psci-core2-plus.md`](docs/notes-psci-core2-plus.md) — PSCI bring-up beyond the first secondary (open thread).
- [`scripts/optee-rpmb-test/README.md`](scripts/optee-rpmb-test/README.md) — OP-TEE RPMB investigation + E2E test kit.
- [`patches-suggested/`](patches-suggested/) — source-fix patches validated in scratch builds.
