# rk3588-qemu — RK3588 BootROM/OTP/secure-chain rehearsal machine

QEMU **8.2.2** (pristine Ubuntu-archive tarball, sha256 `5e692dd2…` — fetched from
`archive.ubuntu.com`, see build notes below) + a new machine `rk3588-reh` that boots the
vendor-tree **U-Boot SPL (source build)** exactly the way the silicon BootROM chain does:
container load → fuse-gated verify → ATAG fabrication → SPL@0 → A/B misc → FIT load+hash →
BL31 (TF-A 2.13 source build, EL3) → U-Boot proper.

This repo is the *rehearsal host* for the DC-A588 secure-boot story (M1/M2/M3 milestones).
Nothing in here ever touches the real device fuses.

```
qemu/            pristine 8.2.2 tree + our patches (build dir: qemu/build)
hw/ include/     repo-of-truth copies of the new machine/device sources
                 (cp into qemu/ before each ninja run — see scripts below)
scripts/         mkqidb.py  QIDB container builder (our stand-in for vendor LDR)
               mkemmc.py   sparse 8 GiB eMMC image w/ GPT+partitions per parameter.txt
               run.sh      boot invocation
imgs/ logs/      generated artifacts (gitignored)
```

## What the machine models

| block | where | fidelity |
|---|---|---|
| BootROM logic | in-machine C (hw/arm/rk3588_reh.c) | fuse-gated container verify, ATAG fabrication, trampoline |
| OTPC (sOTP) | `rk3588-otpc` @0xfe3a0000 | AUTO_CTRL/AUTO_EN/INT_ST/DOUT/PDIN FSM per `rk3588-secure-otp.S`; 0x400-word one-shot-OR array persisted to `otp-file` across resets |
| QIDB verify | SHA-256 + RSA-4096 e=65537 PKCS#1v1.5 | fuse enable byte word[8] low byte 0xff ⇒ signed-only; fingerprint vs words 0x270..0x277 |
| CRU PLL | io shim @0xfd7c0000 (0x5c000) | **only** the 9 PLL lock status words (con+0x18 bit15=1); everything else RAZ/WI — SPL clk driver has an unbounded lock-wait loop (clk_pll.c:502) |
| SD/eMMC host | upstream generic-sdhci @0xfe2e0000 + TYPE_SD_CARD | dwcmshc-class eMMC served as SD card; **two model fixes needed** (below) |
| SD slot 0xfe2c0000 | left in catch-all sink | read-0 == empty slot: SPL logs exactly like the board ("mmc_init: -110/-123") |
| DW APB UART 0xfeb50000 | serial-mm (regshift2) + ext shim @+0x20 | USR(0x7c) idle bits for SPL DM putc (ns16550.c polls DW private USR!) |
| PMU IRAM | RAM @0xff100000 64K | BL31 sysram slice "bl31_0xff100000.bin" loads there (FIT atf-3) |
| PMU MCU etc | not modeled | per standing decision: no user-facing MCU on this SoC |
| catch-all sink | 0x80000000–0xffffffff RAZ/WI | everything else (GRF/GIC/SFC/…) shadows last |
| CPUs | 8× cortex-a55, **has_el3=true**, 1 onlined by reset (BootROM releases primary only; secondaries `start-powered-off`), pa-bits=48 | |

## Boot chain facts pinned from the vendor tree (tmp/work uboot v2017)

* SPL ELF: PT_LOAD vaddr **0** filesz 0x3b6d0 + vaddr **0x3fe0000** memsz **0xa00**
  ⇒ SPL must be loaded **at address 0** (CONFIG_SPL_TEXT_BASE=0: link base == load base is
  what makes the absolute .data pointers valid). Running it from SRAM instead makes
  setup_pgtables() read mem_map *pointer* through a link-time value (0x334f8) → empty page
  tables → prefetch-abort storm on MMU enable. This was the root cause of the original
  "vendor SPL won't boot in QEMU" saga — **the vendor SPL is fine when placed as the vendor
  chain places it.**
* BootROM must deliver a live SP (save_boot_params pushes first). Since word0 at reset
  vector is SPL's own `b +4`, the in-machine trampoline lives in the SPL bss-hole at
  0x3fe0000 and rewrites word0 (guarded: only if it decodes as a branch). SP=0x3fe0900.
* ATAGS live at **0x1FE000** (rk_atags.h: SDRAM + 2M-8K window) — not 0x100.
* A/B: `uboot` partition is *shared* (0x4000 LBA); misc AvbABData @ +2048 must match
  `tools/bootctrl.py` byte-for-byte (the SPL parser accepted our seeded state: "A/B-slot: _a,
  successful: 0, tries-remain: 7").
* OTP read path: fit_misc → misc_otp_get_device(OTP_S=8) via UCLASS_MISC ioctl capability —
  the .S blob driver (uclass MISC id 36; ioctl IOCTL_REQ_CAPABILITY answers cap bit OTP_S=8) is the device;
  read_byte AUTO FSM sequence verified against model (CTRL=0x00080100 etc).
* SPL→BL31 handoff ABI (repo-patched v2017 SPL `bl31_entry`): builds TF-A param chain
  types **0x101/0x102/0x103** with sizes **88/24/48** at a scratch buffer (0x3fe0010),
  jumps bl31 with x0=param buffer — matches this repo's TF-A 2.13 build. SPL must be
  built with the abpack patches (they exist in tmp/work ubootbuild).
* FIT components (uboot-ab.img, source-mode ITS): uboot@0x200000, atf-1(bl31)@0x40000
  (firmware), atf-2@0x5f000, atf-3@0xff100000 (bl31 sysram 8K), optee@0x08400000, fdt.
  SPL hash path: with CONFIG_SPL_FIT_HW_CRYPTO off + SPL_SHA256_SUPPORT on → software
  sha256 verified all five (+OK). Vendor prebuilt MiniLoaderAll uses hw crypto engine
  (crypto@fe370000) — model still TODO (M3 signed chain).

## QEMU upstream bugs hit (fixed locally in qemu/hw/sd/sdhci.c)

1. INT_STATUS DMA bit was gated behind NISEN enable bit — spec says status bits set
   unconditionally (enable only gates the signal line). u-boot polls INT_STATUS raw →
   boundary never observed.
2. SDMA multi-block page-boundary break (aligned DMA addr) sets DMA_END but the SYSAD
   reprogram path (full 32-bit write while TRANSFERRING_DATA) was silently ignored →
   the stream stalls forever. u-boot's transfer wait loop (1e6 × udelay(10) with
   `continue` fast paths) then prints "Transfer data timeout". Both patches marked
   `RK3588-reh` inline.
   Symptom asymmetry proof: atf-1 (dst 0x40000, not 512K-aligned → no boundary split)
   always passed; uboot (dst 0x200000, exactly 512K-aligned) always died.

## QIDB container (deliberate deviation from vendor LDR)

Vendor LDR bit-format + vendor signing blobs were unavailable/undecoded on purpose —
QIDB is our own clean container the in-machine BootROM understands; payload layout and
fuse semantics mirror the real contract (see scripts/mkqidb.py ↔ bootrom C byte-identical
offsets). Documented as a fidelity gap, not a claim of vendor equivalence.

## Build & run

```
cd qemu && # one-time: meson -Dwarn_cflag… see git history; pc-bios edk2 stubs needed
ninja -C qemu/build qemu-system-aarch64
./scripts/run.sh           # logs/boot.log, stderr /tmp/q.err per the script
# rebuild loop after editing overlay:
cp hw/arm/rk3588_reh.c hw/misc/rockchip_otpc.c → qemu/ counterparts && ninja
```

Images: `python3 scripts/mkqidb.py -o imgs/qidb.bin -e "spl@0x0:<ubootbuild>/spl/u-boot-spl.bin"`
then `scripts/mkemmc.py --idb imgs/qidb.bin --uboot <abpack>/uboot-ab*.img`.
`uboot-ab-nooptee.img` variant (FIT minus optee node) exists to isolate the BL31↔BL32 leg;
with it, BL31 v2.13 banner appears and control hands to U-Boot proper (currently the chain
stops *inside* proper — see STATUS).

## STATUS (M-ladder)

* **M1 DONE**: SPL boots from cold reset on QEMU (board-identical early log lines,
  OTP read via FSM, Verified-boot:0 from fuse byte, A/B misc parse, GPT read, FIT load +
  **software sha256 all-OK**, jump via ATF).
* **M2 in progress**: BL31 (source 2.13, repo patches) cold-boots completely on EL3
  (banner ✓, params chain accepted ✓, next-entry prep + el3_exit reached, optee gets
  control via the param chain — with optee removed from the FIT, next_entry_info stays
  empty and bl31 parks at print_entry_point_info+16: the handoff machinery up to
  EL3-exit is proven). Open sub-problems, in priority order:
    1. optee leg (tee-raw.bin loaded @0x8400000 with bl31's shm at 0x84084000,
       16-thread CFG_CORE_* config from the repo's 441e7f7f optee build): after entry,
       EL3-side PC samples land in bl31 vector/handler regions and an OEM-namespace
       fast SMC 0xC4000020 is observed; no E/TC output ever reaches the console.
       Next move: gdb hbreak at 0x8400000, tee.elf symbolization inside 0x8400000+
       range, find where optee dies (device gap vs config), then model the gap.
    2. U-Boot proper banner after optee (never reached yet).
  Note on the FIT no-optee experiment: SPL's spl_invoke_atf fallback for a missing
  optee node returns garbage (entry_point_bl32_entry is never assigned when the find
  fails) — so 'optee removed' only isolates bl31's own path, it is not a valid
  full-chain configuration. optee stays in the chain; debug it directly.
  Note on bootrom trampoline: SPL's secondary-boot literal pool (word0 branch target
  table, SPL_STACK 0x3fe0000 & CPU-release literals) sits at image offsets 0x18-0x34;
  keep trampoline writes clear of guest literal pools (current hole at 0x3fe0000
  overlaps the SPL bss PT_LOAD but SPL writes it as bss afterwards — verified OK so
  far; re-check when reloc paths change).
* **M3 pending**: signed QIDB + fingerprint/enable fuse burn rehearsal (burn-fuse tool not
  written yet — will only ever write model otp-file), then BootROM refusal demo.

## Open fidelity notes

* crypto@fe370000 (hw SHA engine) not modeled — vendor SPL uses it; rehearsal SPL uses SW.
* sdhci host = generic-sdhci + SD card protocol (vendor real eMMC CMD6/EXT_CSD path);
  dwcmshc vendor-reg quirks land in sdhci RAZ/WI area so far tolerated.
* scmi-smc (arm,scmi-smc in spl dtb) unhandled: SMC traps… tolerated so far (clk goes via
  direct CRU in rk3588_clk_probe).
* GIC v3 not modeled yet (fe600000 in sink) — SPL tolerates, proper is the current suspect.
