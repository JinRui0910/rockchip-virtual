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
               otp-rpmb-monitor.py  decode/watch the OTP + RPMB persistent files
imgs/ logs/      generated artifacts (gitignored)
```

## What the machine models

| block | where | fidelity |
|---|---|---|
| BootROM logic | in-machine C (hw/arm/rk3588_reh.c) | fuse-gated container verify, ATAG fabrication, trampoline |
| OTPC (sOTP) | ONE `rk3588-otpc`: secure window @0xfe3a0000 + non-secure window @0xfecc0000 | AUTO_CTRL/AUTO_EN/INT_ST/DOUT0-7(burst)/PDIN0 FSM per `rk3588-secure-otp.S` + 5.10 `rockchip-otp` nvmem; ONE shared 0x400-word one-shot-OR fuse array persisted to `otp-file` (BootROM gate + both windows see same-boot burns); NS window can only touch words 0x300..0x3FF (secure words read 0, programs dropped) |
| QIDB verify | SHA-256 + RSA-4096 e=65537 PKCS#1v1.5 | fuse enable byte word[8] low byte 0xff ⇒ signed-only; fingerprint vs words 0x270..0x277 |
| CRU PLL | io shim @0xfd7c0000 (0x5c000) | **only** the 9 PLL lock status words (con+0x18 bit15=1); everything else RAZ/WI — SPL clk driver has an unbounded lock-wait loop (clk_pll.c:502) |
| SD/eMMC host | upstream generic-sdhci @0xfe2e0000 + `sd-card-mmc` (qdev, MMC/JEDEC protocol via `sd_proto_mmc`) | eMMC card model: rejects the SD-init dialect (CMD8@idle/acmd41 → u-boot falls back to native CMD1), serves a JEDEC EXT_CSD (SEC_COUNT, REV/STRUCTURE/CARD_TYPE), CMD6 switch with access/index/value bit layout, Auto-CMD23 (`TRNMOD` ACMD23 → CMD23 with Argument-2 block count), and the RPMB partition (CMD6 PARTITION_CONFIG routing, JEDEC RPMB frame protocol with HMAC-SHA256, write counter, key programming, persistent state file `imgs/rpmb.bin`; details in the STATUS RPMB entry). Seeded CSD/EXT_CSD so both the v2017 vendor SPL and the 5.10 kernel attach |
| SD slot 0xfe2c0000 | left in catch-all sink | read-0 == empty slot: SPL logs exactly like the board ("mmc_init: -110/-123") |
| DW APB UART 0xfeb50000 | serial-mm (regshift2) + ext shim @+0x20 | USR(0x7c) idle bits for SPL DM putc (ns16550.c polls DW private USR!) |
| PMU IRAM | RAM @0xff100000 64K | BL31 sysram slice "bl31_0xff100000.bin" loads there (FIT atf-3) |
| PMU MCU etc | not modeled | per standing decision: no user-facing MCU on this SoC |
| catch-all sink | 0x80000000–0xffffffff RAZ/WI, **priority -1** | holes only: real RAM (up to -m 2688 = 0xa8000000) and every modelled device sit above it |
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

### Watching the two persistent files (learning tool)

`scripts/otp-rpmb-monitor.py` decodes and live-monitors the two host files the
machine keeps for its non-volatile state:

* `imgs/otp.bin` — 4 KiB OTP fuse array (0x400 LE u32 words; word[8] low byte
  0xff = secure-boot enable, words 0x270..0x277 = QIDB pubkey fingerprint,
  words 0x300..0x3FF = non-secure area)
* `imgs/rpmb.bin` — eMMC RPMB state: 512-byte header (`RPMBREH1`, BE
  version/data-size/write-counter/key_set, 32-byte auth key) + the 2 MiB RPMB
  data area (8192 × 256-byte blocks)

```
scripts/otp-rpmb-monitor.py show --data 1     # decode current content
scripts/otp-rpmb-monitor.py watch             # live events + decoded diffs
scripts/otp-rpmb-monitor.py watch --poll      # fallback if inotify is absent
```

How to read the watch output:

* `OPEN` / `ACCESS` / `CLOSE_NOWRITE` on a file = a process read it.  At QEMU
  start the model `mmap()`s `imgs/otp.bin` (OPEN + CLOSE_NOWRITE) and
  `read()`s `imgs/rpmb.bin` (OPEN + ACCESS + CLOSE_NOWRITE).
* `MODIFY` / `CLOSE_WRITE` on the file = in-place write (e.g. `burn-fuse.py`).
* directory `tmp-file <name>.XXXXXX` + `MOVED_TO <name>` = the atomic save
  used by the QEMU models: `g_file_set_contents()` writes a temp file and
  renames it over the target.  The monitor prints which fuse words / RPMB
  header fields / data blocks changed, and re-arms its file watch after the
  inode is replaced.
* the monitor detaches its own file watch while snapshotting, so its own
  reads are not reported.

Sample sessions are in `evidence/otp-monitor.log` and
`evidence/rpmb-monitor.log`.

## STATUS (M-ladder)

* **OP-TEE RPMB enabled (2026-12-30)**: the product OP-TEE build now carries
  `CFG_RPMB_FS=y` — `conf/bsp/rk3588.conf` has
  `OPTEE_EXTRA_MAKE ?= "CFG_WITH_LPAH=n CFG_RPMB_FS=y"` (other RPMB knobs stay
  at defaults: HUK-derived key — `CFG_INSECURE=y` + `CFG_CORE_HUK_SUBKEY_COMPAT=y`
  make it `HMAC-SHA256(0x00*16, CID[9]=CID[15]=0)`, `CFG_RPMB_WRITE_KEY=n`, and
  `CFG_REE_FS_INTEGRITY_RPMB` now defaults to y).  Build:
  `python3 -m builder -D ATF_MODE=source uboot` rebuilt `optee`
  (tee-raw.bin 511632 -> 528152 bytes), the source FIT
  (`tmp/work/uboot/deploy/uboot-ab.img`, copied to the rehearsal's
  `abpack/uboot-ab-src.img`) and `scripts/mklinuxdemo.sh` rebuilt
  `imgs/emmc-linux.img`.
  - 5.10's **optee driver** initialises against the new BL32:
    `optee: revision 4.10 (c8e4e1488f1297d9)` / `optee: initialized driver`.
    E-chain regression stays **13/13 PASS** (evidence/linux-boot.log).
  - the image already carries the **AVB TA** (`ta/avb`, UUID
    023f8f1a-292a-432b-8fc4-de8471358067) which uses
    `TEE_STORAGE_PRIVATE_RPMB`; with RPMB FS enabled u-boot's AVB/vbootkey TEE
    call makes OP-TEE attempt the RPMB probe RPC → u-boot's TEE client prints
    `TEEC: ...unsupported RPC CMD: cmd=0x16` (u-boot has no RPMB supplicant;
    Linux would need optee_client's `tee-supplicant` plus the TA files in
    `/lib/optee_armtz` — neither is in this rootfs).  Boot is unaffected.
  - **RPMB key provisioning**: `scripts/optee-rpmb-key.py` computes the
    OP-TEE-derived key from the rehearsal card's CID (sd-card-mmc CID
    `aa585951454d552101deadbeef00620d`, bytes 9/15 zeroed, HUK = 16 zero
    bytes) and writes it into the model's RPMB state file `imgs/rpmb.bin`
    (the "factory" key-programming step; real eMMC keys are write-once).
    Derived key `c16bcb29…6d6aff0f`; verified the card accepts an authenticated
    `mmc rpmb` write/read with it in u-boot (counter 0→1, data read back).
  - **supplicant / TA test kit** (`scripts/optee-rpmb-test/`): a libteec client
    (rbtest.c: AVB TA WRITE/READ_ROLLBACK_INDEX + PERSIST_VALUE) and a minimal
    init script (init=/rbtest.sh, root ro, /tmp on tmpfs) were built to drive
    OP-TEE secure storage over RPMB in Linux.  tee-supplicant (optee_client
    4.9.0) starts and /dev/tee0, /dev/teepriv0, /dev/mmcblk0rpmb all exist;
    TEEC_InitializeContext succeeds.  The run is blocked by: (a) rootfs has no
    supplicant/TAs (installed here from a local build into a rootfs copy), and
    (b) the pre-existing guest-side PM/rng stall (rk_rng/hwrng thread stuck in
    pm_runtime_resume -> RCU stall) plus intermittent sdhci "Timeout waiting
    for hardware interrupt" on multi-block ACMD23 transfers (also seen in the
    earlier rw-rootfs logs), which makes long Linux runs flaky; the systemd
    boot of this rootfs also never reaches multi-user in the rehearsal
    (waiting on /dev/ttyFIQ0 and the a588 data/ramoops units).  The u-boot side
    does have a legacy RPMB RPC handler (OpteeRpcCmdRpmb, CONFIG_SUPPORT_EMMC_RPMB)
    but its TEE client drops the RPC callback result in OpteeClientSMC.c, so
    OP-TEE never sees the unsupported probe RPC as TEE_ERROR_NOT_IMPLEMENTED
    and never falls back to the legacy path - the AVB TA's storage call at
    boot fails before Linux (no RPMB traffic, imgs/rpmb.bin unchanged).
  - **u-boot RPC result patch (tried, parked)**: OP-TEE reads the RPC CMD
    result from the shared arg's ret field (thread_rpc_cmd -> get_rpc_arg_res),
    but u-boot's OpteeRpcCallback only sets a local TeecResult for unsupported
    RPCs and never writes TeeSmc32Arg->ret (supported handlers such as
    OpteeRpcCmdRpmb do write it).  A one-line patch that sets
    `TeeSmc32Arg->ret = TeecResult` in the default branch is parked at
    `xuanniao-image-project/sources/uboot-v2017/patches/0002-optee-rpc-cmd-result-in-arg-ret.diff.pending`.
    With it OP-TEE no longer sees the unsupported probe RPC as success and
    takes the legacy RPMB path into u-boot's OpteeRpcCmdRpmb (GET_DEV_INFO +
    mmc rpmb frames, legacy path is implemented there), but the rehearsal boot
    then breaks right after the first TEE call: the GPT goes invalid
    ("GUID Partition Table Entry Array CRC is wrong", "Could not find misc
    partition") and the boot lands in fastboot instead of Linux.  Likely the
    RPMB partition switch in u-boot's RPMB RPC helper (init_rpmb/finish_rpmb,
    global temp_original_part) or the rk_avb A/B path that now runs; needs a
    u-boot/product follow-up.  Parked: the E-chain regression (linuxdemo 13/13)
    must stay green, so the patch is not applied.
  - **test-boot findings (rng-off dtb + sdhci timeouts)**: the RCU stalls seen
    in long runtime tests are the rk_rng/hwrng kthread stuck in
    pm_runtime_resume -> clk_bulk_prepare_enable: the rng node takes its clock
    from an SCMI clk and the rehearsal secure firmware has no SCMI clock
    server.  A test dtb with `rng@fe378000` disabled removes the stalls
    (scripts/optee-rpmb-test/mk-rngoff-dtb.sh).  The remaining Linux blocker
    is an intermittent sdhci "Timeout waiting for hardware interrupt" on
    multi-block kernel reads (CMD18 with ACMD23, 8..32 blocks): the register
    dump shows CC|TC already set, i.e. the model completed the transfer but
    the guest did not complete the request (IRQSTAT not cleared by an ISR).
    It shows up when a binary is exec'd from the rootfs (page-in readahead),
    e.g. /bin/sleep right after starting tee-supplicant.  Also happens with
    -smp 1 (the hang just moves to the next exec, no timeout dump).
  - **where the supplicant test actually hangs**: with the rng-off dtb the
    first Linux-side TEE call is the blocker.  Opening /dev/teepriv0 makes the
    kernel's optee_open() queue the optee_bus_scan workqueue
    (PTA_CMD_GET_DEVICES_SUPP); that kworker then blocks forever inside the
    TEE call (rcu stall dump: "Workqueue: optee_bus_scan optee_bus_scan",
    task:kworker/1:2 state:R) - the vCPU spins inside the SMC, OP-TEE never
    returns.  The earlier kernel-side TEE calls (optee_probe,
    PTA_CMD_GET_DEVICES) had worked, so secure world is responsive until the
    supplicant's open.  The sdhci timeouts (CC|TC set) are an intermittent
    separate symptom seen when a vCPU is stuck.  Next: try booting Linux
    without the u-boot boot_android/vbootkey TEE calls (u-boot shell
    "run distro_bootcmd") to check whether the parked u-boot RPC-result bug
    leaves secure world wedged for the SUPP enumeration.
  - **root cause of the Linux-side hang: a TF-A EL3 fault**: booting via the
    u-boot shell ("run distro_bootcmd", no u-boot OP-TEE calls) still hangs
    the same way, so the u-boot RPC bug is not the cause.  Sampling the vCPUs
    (QEMU monitor/gdbstub) during the hang shows CPU#1 at PC=0x5e200
    (bl31.elf: sync_exception_sp_elx -> report_unhandled_exception) with
    x0=0x32000004 (OPTEE_SMC_CALL_WITH_ARG), x2=0x09200000 (the OP-TEE shmem
    arg) - i.e. TF-A BL31 takes an unhandled synchronous exception at EL3 while
    handling the Linux kworker's OP-TEE call (optee_bus_scan /
    PTA_CMD_GET_DEVICES_SUPP) and parks that vCPU.  Boot-time OP-TEE calls
    (optee probe) pass the same SPD, so the trigger is specific to this call.
    Need ESR_EL3/FAR_EL3 (TF-A crash logging or QEMU trace) or a look at the
    RK TF-A OP-TEE SPD integration to go further.
  - **EL3 fault root-caused and fixed (rehearsal dtb)**: `-d int` shows the
    first post-boot SMC (kernel __arm_smccc_smc) taken to the EL3 vector at
    0x5e400, which faults with a level-3 translation fault ("Prefetch Abort",
    ESR 0x86000005, FAR=ELR=0x5e400, retaken at 0x5e200).  The source-built
    TF-A 2.13 BL31 has BSS/xlat tables up to 0xdc000 but the preloader-atags
    ATF reservation is only 0x40000..0xa0000, so the kernel's RAM bank at
    0xa0000..0x100000 overwrites the BL31 BSS (including the EL3 page tables)
    and the next SMC cannot fetch the EL3 vector.  `mkdtblean.py` now adds a
    no-map reserved-memory node `bl31-tail@a0000` (0xa0000, 0x60000); with it
    the Linux-side TEE calls complete (tee-supplicant runs, optee_bus_scan
    completes, rbtest starts, TEEC_InitializeContext succeeds).
  - **next: TA open session BUSY**: TEEC_OpenSession on the AVB TA returns
    0xFFFF000D (TEE_ERROR_BUSY) right after OP-TEE's RPMB probe RPC (cmd 0x16)
    is rejected by tee-supplicant 4.9.0 ("Cmd [0x16] not supported"); no
    legacy RPMB RPC (cmd 1) and no LOAD_TA request appear in the supplicant
    log.  The EL3 fix was verified with the E-chain regression (linuxdemo
    13/13) after rebuilding imgs/emmc-linux.img.
  - **supplicant RPC trace**: at the TA open OP-TEE sends 0x16 (RPMB probe
    reset) -> NOT_SUPPORTED -> SHM_ALLOC (0x6) -> legacy RPMB RPC (0x1,
    ret=0) -> SHM_FREE (0x7); the legacy fallback works and the supplicant's
    legacy GET_DEV_INFO succeeds.  No LOAD_TA (0x0) request is sent.  Every
    TEEC_OpenSession (all four TAs) then returns 0xFFFF000D (TEE_ERROR_BUSY,
    TEE origin): OP-TEE's tee_ta_open_session "deadlock avoided" path because
    the TA context is already busy.  Next: why the TA ctx is busy / why the
    TA load never asks the supplicant for the TA binary.
  - **OP-TEE trace (CFG_EARLY_CONSOLE=y) - real cause of the BUSY**: the
    rockchip platform console is off by default, so earlier verbose OP-TEE
    builds printed nothing.  With CFG_TEE_CORE_LOG_LEVEL=4 +
    CFG_EARLY_CONSOLE=y the trace shows the chain: the platform's strong
    `tee_otp_get_hw_unique_key()` (platform_rk3588.c) reads the HUK from the
    **OTP at word 0x104** and, if empty, generates one with the secure TRNG
    (0xfe200000, unmodelled here) and persists it.  An empty OTP -> TRNG poll
    timeout -> TEE_ERROR_BUSY in `RPMB INIT: Deriving key` -> TA session open
    BUSY.  So the earlier CFG_INSECURE=y HUK=0 assumption was wrong for this
    platform.  `scripts/optee-rpmb-key.py` now reads/provisions the OTP HUK
    (0x104..0x107, default 00112233...eeff) and derives with the CID the
    OP-TEE/supplicant actually sees (kernel sysfs
    fe014e4d4d4330344742c8f6552a6115, not the sd model's aa5859...).
  - **next: kernel RPMB chardev path**: with the HUK provisioned, the OP-TEE
    derives the key ("RPMB: Using generated key") and sends the legacy
    write-counter read (RPC 0x1, cmd=0x0, frame type 0x0002) to
    tee-supplicant, but the card model never sees the request and the
    supplicant gets a response frame with result 0x0007 (key not programmed)
    -> OP-TEE "Auth key not yet written" -> CFG_RPMB_WRITE_KEY unset ->
    session open fails with 0xF0100003 (STORAGE_NOT_AVAILABLE).  Need to
    find what the kernel's /dev/mmcblk0rpmb char device does with the
    ioctl frames.  (The OP-TEE verbose/console build was a test variation;
    the product tmp build and FIT were restored to the standard config.)
  - **tee-supplicant RPMB_EMU=1 was the hidden blocker**: optee_client
    4.9.0's tee-supplicant *defaults* to `RPMB_EMU=1` (Makefile
    `RPMB_EMU ?= 1`), emulating RPMB in memory with a Micron test CID
    fe014e4d... ("key not programmed" 0x07, 2*128KB) - so the card model never
    saw anything and the "CID fe014e4d..." / "key 396f7e66..." were from the
    emulator.  Rebuilding with `RPMB_EMU=0` (clean the tee-supplicant objects
    first) gives the real path: DATA_REQ -> /dev/mmcblk0rpmb -> kernel RPMB
    chardev (CMD6 part=3, CMD25 part=3 frames type 2/3/5) -> the model.
    The OP-TEE's RPMB writes now reach the model; with the key from
    HMAC(OTP HUK, card CID aa5859... masked) = 28a64e89... the card accepts
    them (MAC ok, counter 0->2, a block written).  Remaining: the TA session
    open returns 0xFFFF000E (TEE_ERROR_COMMUNICATION) after the init writes -
    likely the OP-TEE's write-response verification retries/rpmb_dead; needs
    the verbose OP-TEE trace again (the verbose+early-console rebuild hung at
    BL31/BL32 once this round - re-check the CFG_EARLY_CONSOLE_* values).
    `scripts/optee-rpmb-key.py` default CID is the card model's again.
  - **model STATUS echo fix -> OP-TEE RPMB FS works**: the OP-TEE trace said
    "Unexpected block index" in its write-response verification (the model's
    STATUS response always echoed address 0).  `qemu-local/hw/sd/sd.c` now
    remembers the last request's address/count and echoes them.  Result:
    "Found working RPMB device"; the RPMB FS is created and written over the
    model (counter 0->9, blocks 0/1/3).
  - **next: TA ELF load in ldelf**: tee-supplicant serves LOAD_TA and the TA
    file in /lib/optee_armtz is readable, but OP-TEE's ldelf rejects the ELF
    ("check_range:241 .dynstr/STRTAB 0x0 out of range" -> 0xffff0005
    TEE_ERROR_BAD_FORMAT).  The TA's .dynstr is at 0x13a20 (dynsym sh_link 7)
    and the section headers sit beyond the PT_LOAD segments.  Next: compare
    ldelf's e64_save_symtab with the built ta/avb ELF, or try the other TAs.
  - **ldelf/TA-ELF analysis + rbtest2 diagnostic**: with the real RPMB path
    the OP-TEE trace shows the correct CID aa5859..., RPMB size 16*128 KB and
    the key derived from the OTP HUK.  The TA load fails in ldelf
    ("check_range:241 .dynstr/STRTAB 0x0 out of range" -> 0xffff0005
    BAD_FORMAT); the built avb TA's .dynstr is at 0x13a20 (dynsym sh_link 7),
    the section headers are at the end of the file (e_shoff 0x156b8, 17
    sections, image 0x15af8) and ldelf computes dynstr = shdr[idx].sh_addr +
    load_addr, which came out 0.  Opening all four TAs (rbtest2) returns
    0xFFFF0008 (ITEM_NOT_FOUND): tee-supplicant "failed to open the ta
    /lib/optee_armtz/<uuid>.ta TA-file" plus a kernel ext4 "No space" message
    with comm=tee-supplicant (the test rootfs is mounted ro; the OP-TEE REE
    FS / TA version DB and supplicant FS writes go through it).  An earlier
    rbtest run did read the avb TA and reached ldelf, so the file itself is
    readable - the difference needs a closer look.
  - **ext4 directory checksum is the real "TA not found" blocker**: after
    e2fsck -fyD + fresh RPMB, the "Secure Storage TA" lookup no longer returns
    0xffff000f (SECURITY - stale REE FS hash) and falls through to the REE
    store, but the guest kernel rejects the directory lookup:
    "EXT4-fs warning ... inode #28960: comm tee-supplicant: No space for
    directory leaf checksum" (__ext4_find_entry checksum error).  A recreated
    directory (new inode) shows the same: directories written through the
    host loop mount have invalid checksums for the guest ext4.  Workarounds:
    keep the host's edits minimal or build the TA directory in the rootfs
    build; and a tmpfs fs-parent for tee-supplicant (`-f /tmp`) lets the REE
    FS work with a RO rootfs.  Note the RPMB data and the REE FS hash are a
    matched pair - reset the model RPMB (optee-rpmb-key.py) with the REE FS.
  - **ext4 dir-checksum deep dive**: the test rootfs is ext4 with
    metadata_csum; the /lib/optee_armtz block does have a valid checksum tail
    at offset 4084 (00 00 00 00 0c 00 00 de 83 57 95 8c) and the image's
    rootfs_a has the identical block, yet the guest ext4 still logs "No space
    for directory leaf checksum" for that inode (its get_dirent_tail fails).
    The earlier rbtest run (before host edits/e2fsck) could read the
    directory.  Next: check the vendor 5.10 ext4 checksum/metadata_csum_seed
    handling, or avoid guest reads of host-edited ext4 directories.
  - **directory read is back**: after recreating /usr/lib/optee_armtz on the
    host + e2fsck the guest lists the directory and reads the TA files again;
    tee-supplicant serves the TA over LOAD_TA and ldelf fails with the same
    "check_range:241 .dynstr/STRTAB 0x0 out of range" -> 0xffff0005.  The
    ldelf/core copy syscall argument order is consistent; suspect
    copy_section_headers / the ta-bin offset base (handle->offs vs e_shoff).
  - **ldelf reads PT_DYNAMIC as zeros**: instrumented ldelf shows the failing
    check is in add_deps_from_segment(): read_dyn(elf, 0x14000, n) on the
    PT_DYNAMIC (memsz 0x110, 17 entries) returns tag=0/val=0, so str_tab stays
    NULL -> check_range ".dynstr/STRTAB 0x0".  load_addr=0x4008a000 so it reads
    0x4009e000 (the RW LOAD segment: offset 0x15000, vaddr 0x14000, filesz
    0x5e4, memsz 0x7e98) which isn't populated at addr+load_addr after
    populate_segments().  Remaining blocker: the ldelf segment population /
    address layout for this TA (pad_begin/ASLR, offset base, map_zi+copy).
  - **RW segment mapped at the right address but zero content**: ldelf
    populates the RW LOAD segment at va=0x4005f000 (= load_addr 0x4004b000 +
    vaddr 0x14000), sys_copy_from_ta_bin(va, filesz=0x5e4, handle,
    offset=0x15000) succeeds, yet read_dyn at the same address sees tag=0 for
    all 17 PT_DYNAMIC entries.  Next: bin_handle/copy path
    (ldelf_syscall_copy_from_bin -> binh_copy_to -> ree_fs_ta_read with
    data_user / copy_to_user) and the ta-bin offset base.
  - **ta-bin read path values are right**: binh_copy_to(0x15000, b_offs
    0x14da0, n 0x5e4) -> ree_fs_ta_read(offs 0x15248, len 0x5e4,
    src=shm+0x15248, user=<ldelf va>, type 0x1 SHDR_BOOTSTRAP_TA) - the TA
    image starts at 0x248 in the .ta and the RW PT_DYNAMIC is at image+0x15248.
    The dynamic still reads zeros in ldelf, so the copy_to_user into the ldelf
    user context (or the ldelf's read address) is the remaining suspect.
  - **E2E secure storage over RPMB works**: after a guest-side read of the TA
    file (warm-up; the supplicant then serves the TA with the RW segment
    populated) the AVB TA loads and opens; rbtest:
    write rollback index=7 -> 0, read -> 7; write persist value -> 0, read ->
    'hello-from-optee-rpmb'.  OP-TEE stores both in its RPMB-backed secure
    storage through our eMMC RPMB model (write counter advances, "Found
    working RPMB device").  rbtest.c needed TEEC_MEMREF_TEMP_INOUT for the
    read persist value param (the AVB TA checks for INOUT).  Evidence:
    evidence/optee-rpmb-storage.log; test script: scripts/optee-rpmb-test/
    rbtest.sh (warm-up read + tee-supplicant -f /tmp + rbtest).
  - **rehearsal boot-flow fix**: rebuilding u-boot restored the stock product
    bootcmd (evb_rk3588.h -> `RKIMG_BOOTCOMMAND`: boot_android; boot_fit;
    bootrkp; run distro_bootcmd) — the earlier rehearsal-private
    `bootcmd=mmc dev 0; ext4load …; source …` is gone.  Instead
    `scripts/mkemmc.py` now sets the GPT legacy-BIOS-bootable attribute (bit 2)
    on `boot_a`, so distro_bootcmd's `part list mmc 0 -bootable` finds boot_a
    and runs its `/boot.scr` ("Found U-Boot script /boot.scr").  The E chain
    now boots with the stock u-boot build.  (imgs/emmc-demo.img still holds
    the earlier rehearsal u-boot, so shelldemo/pscidemo are unchanged.)
* **eMMC RPMB partition (2026-12-30)**: `sd-card-mmc` now exposes a real JEDEC
  RPMB partition:
  - EXT_CSD[160]=0x01 (PARTITIONING_SUPPORT so PARTITION_ACCESS switching is
    accepted), [166]=0x14 (WR_REL_PARAM en|rpmb-rel-wr), [168]=0x10
    (RPMB_SIZE_MULT → 2 MiB).  The 5.10 kernel registers the part and creates
    `/dev/mmcblk0rpmb` ("mmcblk0rpmb: mmc0:0001 QEMU! partition 3 2.00 MiB,
    chardev (236:0)"; linuxdemo check `rpmb chardev`); u-boot `mmc rpmb`
    works too.
  - CMD6 index 179 (PART_CONFIG) bits[2:0] select the active partition
    (0 user / 3 rpmb); CMD18/CMD25 data commands route to the RPMB protocol
    when access==3; CMD23's reliable-write bit (bit31) is masked before the
    block count is latched (u-boot and 5.10 send it for RPMB writes).
  - protocol: KEY (0x0001, one-time; key in the frame mac field),
    WRITE_COUNTER (0x0002), AUTH_DATA_WRITE (0x0003: HMAC-SHA256 verified over
    the 284-byte verify area of every frame against the mac in the last frame,
    write counter checked, address range checked, counter++ and data stored on
    success), AUTH_DATA_READ (0x0004), RESULT_READ (0x0005).  Responses carry
    the write counter and a MAC (last frame); results 0x01..0x07 match the
    kernel/optee constants.  u-boot quirk: its read request leaves
    block_count=0 and gives the count only via CMD23/CMD18 → the model defers
    the read response until the read starts.
  - persistence: 512-byte header (magic "RPMBREH1", data size, write counter,
    key_set, key) + data area in `rpmb-file` (machine property `rpmb-file`,
    default `imgs/rpmb.bin`), saved on key programming and each successful
    write → key/counter/data survive QEMU runs like real non-volatile RPMB.
  - demo: `scripts/rpmbdemo.py` **17/17 PASS** (evidence/rpmb-demo.log):
    u-boot shell programs the key, reads counter 0, authenticated write,
    counter 1, authenticated read-back (u-boot verifies the MAC and the data),
    wrong-key write → "Authentication failure" with counter unchanged,
    wrong-key read → "MAC error", and the host-side state file carries
    key/counter/data.
  - consumers: OP-TEE secure storage (CFG_RPMB_FS) and u-boot AVB rollback
    consume `/dev/mmcblk0rpmb` / the same frames; in this product build
    `CFG_RPMB_FS=n` (optee conf.mk) and `CONFIG_ANDROID_AVB_ROLLBACK_INDEX` is
    not set — product config choices, the model device is ready for them.
* **OTP/fuse model completed (2026-12-30)**:
  - **one fuse store**: the machine now instantiates ONE `rk3588-otpc` with two
    sysbus apertures — secure OTP_S @0xfe3a0000 and non-secure OTP_NS
    @0xfecc0000 — sharing one 0x400-word fuse array; the BootROM gate reads
    that array via `rk_otpc_get_words()`.  Earlier the machine had two
    independent OTPC objects plus a BootROM copy loaded at reset, so a fuse
    burned by the SPL through fe3a0000 was invisible to the kernel nvmem view
    (fecc0000) and to the BootROM copy until the next QEMU run.
  - **load-order fix**: the fuse file is now loaded at *realize*, not only in
    the device reset — the machine's BootROM reset handler is registered in
    `mc->init` and therefore runs BEFORE the sysbus reset tree, so the gate
    would otherwise always see zeros.  Verified: with word[8]=0xff burned an
    unsigned QIDB is REFUSED ("fuse enabled: unsigned QIDB rejected"); the
    signed QIDB boots the SPL with `Verified-boot: 1`.
  - **non-secure window semantics**: fecc0000 can only read/program words
    0x300..0x3FF; NS reads of the secure area return 0 and NS programs there
    are dropped (the FSM still completes so a polling driver cannot hang).
  - **FSM**: AUTO_CTRL (addr<<16 | burst<<8 | op), AUTO_EN (kick), PDIN0
    program data, DOUT0..7 read lanes (burst up to 8), INT_ST W1C (bit0
    WR_DONE, bit1 RD_DONE); program = one-shot OR + immediate persist to
    `otp-file`.
  - **consumers**: the 5.10 `rockchip-otp` nvmem driver reads via fecc0000 and
    `rockchip-cpuinfo` prints SoC/Serial from the OTP cells — burning NS words
    with `scripts/burn-fuse.py --word 0x301=0x11223344 ...` makes those values
    appear in the kernel log (evidence/otp-nvmem.log); the v2017 SPL's `.S`
    blob still reads word 8 (secure window) for `Verified-boot: 1`.
  - **guest-side product note** (not a model gap): u-boot proper's
    `rockchip_otp` driver matches only "rockchip,rk3588-otp" while its DTS has
    `secure-otp@fe3a0000 / rockchip,rk3588-secure-otp` (and
    CONFIG_ROCKCHIP_EFUSE is off) → "can't get otp device, ret=-19",
    "rockchip_set_serialno: could not find efuse/otp device".
* **M1 DONE**: SPL boots from cold reset (OTP FSM read, fuse gate, A/B misc, GPT,
  FIT load + sw-sha all OK, jump via ATF).
* **E-stage DONE (2026-12-30): eMMC boot → Linux userspace**: `scripts/linuxdemo.py`
  13/13 PASS (evidence/linux-boot.log): qidb-patched SPL → source FIT (uboot-ab)
  → BL31/OP-TEE → U-Boot proper → `boot.scr` from ext4 boot_a → `booti` Image +
  lean-2cpu dtb → `mmcblk0: mmc0:0001 QEMU! 8.00 GiB` + p1..p7 → ext4 root on
  mmcblk0p4 → `Run /sbin/init as init process`.  Run: `-smp 2 -m 2688`
  (the model's SPL heap lives at 0xa0002000; 2688 MiB backs it).
  Model-side root causes fixed on the way (all in the machine/SD model, guest
  trees untouched):
  - **catch-all sink shadowed RAM > 2 GiB**: sink @0x80000000 was added at the
    same priority *after* rk-ddr, so with `-m 2688` everything at/above 2 GiB
    was RAZ/WI (SPL heap, U-Boot proper bd/sysmem, later page tables) →
    "DRAM: 0 Bytes", `Failed to allocate 0x4608... below 0xa8000000`, initcall
    -12.  Sink is now priority -1 (still answers every hole).
  - **eMMC card model (sd-card-mmc, qemu/hw/sd/sd.c; tracked copy in
    qemu-local/hw/sd/sd.c)**: ext_csd seed was missing/wrong field offsets —
    EXT_CSD_REV@192=6, EXT_CSD_STRUCTURE@194=2 (3 made the 5.10 kernel reject
    the card: "unrecognised EXT_CSD structure version 3"), CARD_TYPE@196=3
    (u-boot `mmc_change_freq` needs it or mmc_init -22), HS_TIMING@185 via
    CMD6; SEC_COUNT@212 LE; CSD cmdclass (bytes 4/5 = 0x4f/0x59) must include
    CCC_BLOCK_READ or mmc_blk_probe returns -ENODEV and mmc_test claims the
    card (no mmcblk0).  CMD6 arg layout access[25:24]/index[23:16]/
    value[15:8]; index 180 (ERASE_GROUP_DEF) is left 0 because the v2017
    vendor SPL re-reads SEC_COUNT into capacity_user without the ×512
    byte conversion (unit bug) and then fails the 8 GiB GPT geometry.
    BootROM ATAGs also carry ATAG_ATF_MEM + ATAG_TOS_MEM (flags=1) so
    U-Boot's bidram reserves ATF/OP-TEE instead of legacy zero probing.
  - **mkemmc.py protective MBR**: 0xEE record had 0xEE in the start-LBA field
    and the size at a stray offset; Linux `is_pmbr_valid()` requires
    starting_lba==1 and the GPT was then ignored → no partitions.  Fixed
    (start_lba=1, size=total-1).
  - **boot_a recipe** (`scripts/mklinuxdemo.sh`): bootargs `cpuidle.off=1 rw`;
    dtb is the lean 2-cpu one (`scripts/mkdtblean.py`: drops cpu@200..700,
    disables GPU/USB/PCIe/SATA/TSADC/VOP/RGA/..., drops chosen/bootargs —
    vendor booti appends it, which re-added console=ttyFIQ0 (double console =
    interleaved evidence log) and `rw`).
  - **sdhci Auto-CMD23 (rw rootfs writes)**: the 5.10 dwcmshc driver sets
    host->flags AUTO_CMD23 and relies on the controller to prepend CMD23
    (`mrq->sbc`, block count in the Argument-2/SDMA register) before every
    multi-block CMD18/CMD25, then sends NO CMD12 (a block-counted eMMC returns
    to transfer state itself).  The QEMU model dropped the ACMD23 transfer-mode
    bit (mask 0x37) and never implemented Auto-CMD23, and the MMC proto had no
    CMD23 handler (`sd_cmd_SET_BLOCK_COUNT` also refused it on the SD spec_version
    gate) — so after each write the card stayed in receivingdata, the next data
    command was rejected (`MMCCMD 25 receivingdata ... r -2`), and rw rootfs
    writes failed with `blk_update_request: I/O error, dev mmcblk0 ... WRITE` /
    `EXT4-fs error`.  Model now keeps bits 0x08 (TRNMOD mask 0x3F), sends CMD23
    with `sdmasysad` (Argument-2) before data commands when ACMD23 is set, and
    accepts CMD23 on the MMC proto (multi_blk_cnt).  rw rootfs mount + systemd
    writes are clean (no Buffer I/O errors).  Files: qemu/hw/sd/sdhci.c,
    sdhci-internal.h, sd.c (tracked copies in qemu-local/hw/sd/).
  - **kernel scratch**: the 5.10.226-kdev Image is built from the unpatched
    vendor tree.  The model's PMU status reads default to 0xFFFFFFFF (domain
    "powered up") with WO PMU2_CPU_AUTO_PWR_CON(n) reading 0, so the vendor
    rockchip pm_domains driver never hits its panic_on_set_domain/idle path —
    the former `patches-suggested/0004-kernel-pm-domains-panic-to-eio.diff`
    workaround is retired (the model covers it).
  - **pscidemo**: wake demo now uses the same `bl31-warmboot=0xff100000`
    (pmu_cpuson_entrypoint in the FIT atf-3 sysram slice) as the Linux chain;
    a manual AUTO_PWR_CON write wakes CPU#1 there with no PSCI state pending
    (the demo asserts the new 0xff100000.. vector range).
* **PMU power-status acks (2026-12-30, C-item quick win)**: tf-a
  `rockchip_nonboot_cpus_off()` (2.13 source AND the board 2.3 blob — the
  register contract is identical) polls SYSGRF 0xfd58c38c (big-CPU WFE
  status, expects 0xf0 mask) then PMU_BASE+0x8080 (cluster status, expects
  0xfe = all nonboot cpus down) after driving the SRAM@0xff000004/8
  mailbox + sev(). Behind the sink both reads were 0 -> every chain printed
  `nonboot cpus status(0) error!`. The machine now stubs both status words
  as auto-asserted (the nonboot cores are genuinely powered-off via
  start-powered-off, which is exactly the end state the handshake drives
  to). ERROR line is gone on both chains (evidence/src-chain-no-pmu-error
  .log); BL31 continues identically otherwise.
  C-2 wake hook (2026-12-31): the model now implements the power-on side
  too.  tf-a `cpus_power_domain_on()` writes PMU2_CPU_AUTO_PWR_CON(i) =
  PMU_BASE+0x8010+i*4 in set/clear-mask form; the wake tell is bit3
  (core_pm_sft_wakeup_en) set in BOTH halves: `(v & 0x00080008) ==
  0x00080008` (power-off mask-0x3 writes at boot correctly never fire --
  live-traced: boot performs 0x00030001 clears only).  On a real wake the
  model calls `arm_set_cpu_on()` (target/arm/arm-powerctl.c, same API the
  virt machine's PSCI device uses) starting that hart at EL3 on the new
  `bl31-warmboot` machine property (default 0 = hook disabled = zero
  behavior change; source tf-a 2.13: 0x50000 = `platform_cpu_warmboot`
  per nm bl31.elf).  The rk warmboot asm then reads cpuson_flags /
  cpuson_entry_point and, with no pending PSCI state, parks the hart in
  its WFE loop (TCG nops WFE -- parked harts are harmless), which is
  exactly what an unclaimed wake does on silicon.
  Demo: `scripts/pscidemo.py` 7/7 PASS (evidence/psci-wake-demo.log):
  pre-state only CPU#0 running; shell issues a real guest-side
  `mw 0xfd8d8014 0x00080008`; post-state CPU#1 [running] pc=0x50030
  (warmboot prologue) while CPU#2/#3 stay off and CPU#0 stays alive.
  Note: raw gdb `set *(int*)0xfd...` writes do NOT reach the device while
  proper's MMU is on -- guest-side access (or VA-mapped write) is the
  correct test path.  Remaining for full PSCI CPU_ON: a guest client
  that drives bl31's SMC service so cpuson state is populated before the
  wake (Linux bring-up E exercises exactly this).
* **Interactive shell + boot.scr-from-ext4 demo (2026-12-30)**:
  `scripts/mkbootfs-demo.sh` builds a legacy-script image (boot.scr) plus
  payload into a 16MB ext4 and drops it into the boot_a GPT partition
  (LBA 0x8000) of `imgs/emmc-demo.img`; `scripts/shelldemo.py` boots the
  source chain with the console on a QEMU `unix:` chardev socket,
  interrupts autoboot, and asserts 11 markers end-to-end (banner,
  optee api line, `=>` shell, `mmc part` shows boot_a, ext4 boot.scr
  load, script auto-execution via `run bootcmd`, ext4ls hello.txt,
  md payload ascii, END marker, env integrity).  All 11 PASS
  (evidence/shell-demo.log).  Findings this demo surfaced about the
  vendor fork (product notes, not model bugs):
  1. SARADC phantom key: `rockchip_dnl_key_pressed()` treats ADC value
     0..30 as "download key pressed"; with no saradc model the catch-all
     sink read 0, so EVERY chain reported `download key pressed...
     entering recovery mode` + recovery boot mode noise.  Fixed in the
     machine: stub device at 0xfec10000 (rk3588 saradc0; NOT 0xfe110000)
     whose data registers read 0xFFF (floating input = full scale).
  2. Vendor CLI policy: `CONFIG_FIT_SIGNATURE` (proper-side) `select`s
     `CONSOLE_DISABLE_CLI`, and `AVB_VBMETA_PUBLIC_KEY_VALIDATE` does
     too — with verified boot on, this fork deliberately has NO shell
     (`cli_loop` is an empty stub, then `panic("No CLI available")`).
     The demo config keeps proper-side FIT_SIGNATURE off to keep the
     shell; the crown signed chain (archived artifacts) is the
     shell-less production posture.
  3. `autoboot_command()` runs `autoboot_command_fail_handle()`
     UNCONDITIONALLY after bootcmd returns (rc not checked): the rk
     policy is that bootcmd must boot the kernel or never return;
     returning means `reset` (A/B bootable) or fastusb.  Rehearsal
     consequence: script-style bootcmds reset-loop unless run from the
     shell (`run bootcmd` does not invoke fail_handle).
  4. `CONFIG_IMAGE_FORMAT_LEGACY` is not defined by any rk header, so
     `source` never accepted boot.scr in this fork (vendor flow uses
     the rkimg loader).  Demo scratch defines it in evb_rk3588.h.
  5. Header trap: `evb_rk3588.h` re-#defines `CONFIG_BOOTCOMMAND`
     (from `RKIMG_BOOTCOMMAND`) AFTER including rk3588_common.h —
     overrides put in the common header are silently lost; demo
     bootcmd lives in evb_rk3588.h.
  6. Model input pathing: the 16550 model has a 16-byte rx fifo; burst
     writes from a socket driver overrun it mid-output (observed
     "ext4ls" arriving as "4ls"); shelldemo.py types in 6B chunks.
  Also `CONFIG_BOOTDELAY=1` default was not honored until the stale
  scratch build artifacts were fully rebuilt (BOOTDELAY env is compiled
  default-env; runtime bootdelay=0 before that was the M-era binary).
* **Vendor board-BL31 leg, deep progress (2026-12-29)**:
  - SPL-side cold-boot stash patch now lands BOTH downstream slots
    (repo tf-a 2.13-rk .bss slot 0x000c84e8 and blob-atf bss hole
      load_base+0x3ee80); params pointer comes from SPL's own symbols
      so it is immune to SPL layout drift (the qemu-machine bootrom-time
      guess became redundant and stays only for binary-SPL rehearsals).
    Live-verified on the board BL31: rockchip_cpu_reset_early restore
    path now delivers valid v1 bl31_params (version byte 1, ep pointers)
    into bl31_params_parse_helper -> ep32 {pc=0x8400000, spsr=0x3c5}.
  - TEE flavor detection + FDT args: board OP-TEE 3.13 generation binds
    drivers via FDT (rng@fe378000 node in the FIT fdt.bin); SPL now
    hands fdt/size as BL32 entry args arg0/arg1 when (and only when)
    the loaded tee image carries the fdt-driver marker (older in-tree
    tees take zeroed args and die on an FDT pointer -- verified both).
  - New device models driven by this: stateful CRU window (0xfd7c0000,
    gate-status mirror at enable+0x400 -- vendor TEE clk enable waits
    on it) and TRNG_V1 at 0xfe378000 (VERSION=0x46BC, ISTAT.RAND_RDY,
    CTRL kick reseeds 8 RAND words from host entropy; contract mirrored
    from drivers/rng/rockchip_rng.c TRNG_V1 half).
  - Honest stall: board BL31's opteed_std SP-framework keeps el3_exit's
    el1_entry from an sp image descriptor its SPL-time loader is
    expected to pre-populate (measured elr source = 0x71520 inside
    bl31 .bss, not derivable from atf-1 alone; vendor bl31 never
    compares the OPTE magic anywhere in the blob, so tee-header
    synthesis is NOT the contract). Reaching that layer byte-identical
    needs the vendor MiniLoader SPL itself. Source-mode remains the
    carried configuration; product conclusion: board prebuilt BL31
    pairs only with the vendor loader chain, source SPL+tf-a with
    source-mode -- the rehearsal now proves both halves independently.
  - Regression: M1 artifacts chain and patched-SPL source chain both
    boot to U-Boot proper main_loop (2026-12-29 runs).
  - Patch file: patches-suggested/0002-spl_atf-bl31-slots-tee-fdt-args.diff
    (scratch-validated; apply via repo uboot component patches if the
    product decides source-SPL must boot board atf blobs).
* **M3 signed-SPL/FIT end-to-end — CROWNED (2026-12-30)**: fuse-ON model
  (`burn-fuse --enable-secure-boot --fingerprint-from keys/qidb-fp.bin`) +
  RSA-4096-signed QIDB (`mkqidb --sign`, SPL built with
  `SPL_FIT_SIGNATURE/SPL_HASH_SUPPORT/FIT_SIGNATURE=y`) +
  RSA-2048-signed FIT (`mkimage -f <its> -E -p 0x1000 -k keysfit -K
  spl/u-boot-spl.dtb`, then `fdtput /signature/key-fit required=conf` and
  relink `cat spl/u-boot-spl-nodtb.bin spl/u-boot-spl.dtb`) boot the whole
  chain: bootrom fingerprint gate -> `Verified-boot: 1` -> conf signature
  `sha256,rsa2048:fit+` (software MPA, `RSA_SOFTWARE_EXP=y`; the PKA hw path
  needs no model) -> all six images `sha256(...) + OK` -> BL31 -> OP-TEE
  (`optee api revision: 2.0`) -> U-Boot proper autoboot
  (evidence/crown-full-chain.log). Flipping one byte inside the u-boot
  payload span: `sha256 Bad hash ... error!` + reset loop, proper never
  runs (evidence/crown-tampered-reject.log). Both G/H cases added to
  scripts/secure-boot-demo.sh.
  Two root causes found and product-fixed while getting there:
  1. SPL image tail (its embedded dtb) overlaps the FIT components' link
     load addresses (atf-1 at 0x40000). v2017 SPL keeps live
     device-model name/property pointers INTO that dtb string block, and
     `fit_image_verify_required_sigs` dereferences `gd->fdt_blob` AFTER
     component loads — keys vanished ("No RSA key found") and mmc devices
     "not found" mid-verify. Vendor on-chip SPL (<256KB) dodges this by
     layout luck only. Fix: relocate the SPL's own fdt to the free window
     0x00080000 immediately after `fdtdec_setup()` and before any DM bind
     (patches-suggested/0003-spl-early-fdt-relocation.diff).
  2. (Earlier crash, 2026-12-28) no longer reproduces on clean
     `SPL_MAX_SIZE=0x100000` builds — it was mid-mutation tree state, not
     the .S/C handoff contract previously suspected.
  Analysis trap recorded: `mkimage -K`'s dtb header uses the old pre-1.4
  libfdt field order (version/last_comp/boot_cpuid BEFORE size_dt_*) —
  that matches THIS tree's own scripts/dtc/libfdt; it is not corruption
  and must not be "fixed" to modern order (doing so bricks SPL early init).
* **Vendor board-BL31 leg, deep progress (2026-12-29)**:* **Vendor board-BL31 leg, deep progress (2026-12-29)**:
  - SPL-side cold-boot stash patch now lands BOTH downstream slots
    (repo tf-a 2.13-rk .bss slot 0x000c84e8 and blob-atf bss hole
      load_base+0x3ee80); params pointer comes from SPL's own symbols
      so it is immune to SPL layout drift (the qemu-machine bootrom-time
      guess became redundant and stays only for binary-SPL rehearsals).
    Live-verified on the board BL31: rockchip_cpu_reset_early restore
    path now delivers valid v1 bl31_params (version byte 1, ep pointers)
    into bl31_params_parse_helper -> ep32 {pc=0x8400000, spsr=0x3c5}.
  - TEE flavor detection + FDT args: board OP-TEE 3.13 generation binds
    drivers via FDT (rng@fe378000 node in the FIT fdt.bin); SPL now
    hands fdt/size as BL32 entry args arg0/arg1 when (and only when)
    the loaded tee image carries the fdt-driver marker (older in-tree
    tees take zeroed args and die on an FDT pointer -- verified both).
  - New device models driven by this: stateful CRU window (0xfd7c0000,
    gate-status mirror at enable+0x400 -- vendor TEE clk enable waits
    on it) and TRNG_V1 at 0xfe378000 (VERSION=0x46BC, ISTAT.RAND_RDY,
    CTRL kick reseeds 8 RAND words from host entropy; contract mirrored
    from drivers/rng/rockchip_rng.c TRNG_V1 half).
  - Honest stall: board BL31's opteed_std SP-framework keeps el3_exit's
    el1_entry from an sp image descriptor its SPL-time loader is
    expected to pre-populate (measured elr source = 0x71520 inside
    bl31 .bss, not derivable from atf-1 alone; vendor bl31 never
    compares the OPTE magic anywhere in the blob, so tee-header
    synthesis is NOT the contract). Reaching that layer byte-identical
    needs the vendor MiniLoader SPL itself. Source-mode remains the
    carried configuration; product conclusion: board prebuilt BL31
    pairs only with the vendor loader chain, source SPL+tf-a with
    source-mode -- the rehearsal now proves both halves independently.
  - Regression: M1 artifacts chain and patched-SPL source chain both
    boot to U-Boot proper main_loop (2026-12-29 runs).
  - Patch file: patches-suggested/0002-spl_atf-bl31-slots-tee-fdt-args.diff
    (scratch-validated; apply via repo uboot component patches if the
    product decides source-SPL must boot board atf blobs).
* **M3 signed-FIT attempt (2026-12-28, open item — honest status)**:
  enabling CONFIG_SPL_FIT_SIGNATURE in a scratch uboot build exposed a
  deep source/vendor divergence: the vendor SPL boot handoff (_main
  fragments with hand-placed literals, gd == sp == early-malloc region at
  0x3f5fe30, reloc accounting) breaks when the config changes: the
  signed-build SPL takes a poison SP (0x80000002241102 = malloc'd FIT
  header | flags) inside board_init_r — the first fault is in an error
  printf path, i.e. the vendor .S/C gd-offset contract assumes the vendor
  build's exact layout. Reproducing signed SPL boot from source mode
  requires SPL-side patches aligning that contract (next product item;
  NOT required for the working unsigned rehearsal chain, which remains
  green in CI: bootrom gates + SPL->BL31->TEE->U-Boot all pass).
  Useful knowledge harvested from the attempt (product-ready):
    - mkimage -k requires CONFIG_FIT_SIGNATURE (host gate) AND ITS
      `sign-images = "firmware","loadables"` inside the signature node
      (default list is kernel/fdt only -> silent -ENOMSG otherwise);
    - `mkimage -K <dtb>` writes the rk key node (rsa,modulus /
      rsa,exponent-BN / rsa,np / rsa,c / r-squared + hash@np and hash@c
      pin subnodes) — this fork's sign-tools are rk-native;
    - keydest nodes lack `required = "conf"` out of the box — without it
      fit_config_verify_required_sigs SILENTLY SKIPS verification
      (fdtput required="conf" is mandatory);
    - SPL_FIT_SIGNATURE also forces SPL_HASH_SUPPORT (progressive lookup)
      and grows .bss past the vendor CONFIG_SPL_STACK margin;
    - rk SPL reads OTP word[8] (0x20) + pins pubkey hash at words
      0x270..0x277 (byte 0x9C0) = exactly our model layout; enrollment
      path (fuse unset) auto-burns sha256(n||e||np) via the OTPC write
      FSM our device model already implements.
* **M3 gates LIVE (2026-12-28, `scripts/secure-boot-demo.sh`)**: full
  matrix verified against the in-machine BootROM RSA-4096 (fixed-size
  bignum modexp) + fuse fingerprint (sha256(n||e||c) vs OTP words
  0x270..0x277 = byte offset 0x9C0, vendor secure-region layout):
    unsigned+fuse-off -> boots; fuse-on+unsigned -> REFUSED;
    fuse-on+wrong-fp -> REFUSED; fuse-on+signed -> BootROM PASSES, SPL
    reads word[8] via real OTPC FSM and flips to `Verified-boot: 1`,
    then SPL's own policy refuses our unsigned uboot FIT
    ("Verified-boot requires CONFIG_SPL_FIT_SIGNATURE enabled") and
    enters the board reset loop — faithful vendor behavior.
    One bit flipped in the hashed span -> REFUSED (RSA).
  RSA-side bug found and fixed here: PKCS#1 decode separator offset
  (512-1-19-32), python tri-test localized it.
  **PRODUCT FINDING (critical for the repo)**: source-mode SPL builds
  (CONFIG_SPL_FIT_SIGNATURE unset) + burned secure-boot fuse =
  unbootable reset loop. Any fuse rehearsal on real silicon MUST ship a
  signed uboot FIT first: enable CONFIG(_SPL)_FIT_SIGNATURE, sign the ITS
  (mkimage -k/-K, x509 keypair), embed the pubkey /signature node in the
  SPL dtb, re-sign QIDB (SPL bytes change). Patch 0001 already wires the
  upstream OP-TEE rk_secure_boot PTA (0x5cfa57f6… GET_INFO{enabled,
  simulation, hash[32]}) as the source-mode vboot-key fallback — the
  signed-FIT step must reconcile with that hash path.
* **M2 DONE (source chain boots end-to-end, 2026-12-28)**:
  `SPL -> BL31 v2.13 -> OP-TEE 4.10 ("optee api revision: 2.0") -> U-Boot
  2017.09-kdev proper (Model line, DRAM 2 GiB, relocation, mmc@fe2e0000:0,
  PartType EFI, A/B parsed, distro_bootcmd scan in main_loop)`.
  Three machine-side unlocks got us here, all root-caused from first
  principles this round:
    1. GICv3 real device (below) — fixes vendor-BL31 gic probe fault;
    2. **bl31 .bss param-stash handshake**: this RK-fork BL31's
       rockchip_cpu_reset_early runs BEFORE bl31's own zeromem and, since
       its .data flag (atf-2 bin+0x210c -> VA 0x6110c) initializes to 1,
       cold boot always takes the "restore" branch: {x20,x21,x22,x23} =
       4 qwords at bl31 .bss slot [bl31-link 0xc84e8] — the vendor MiniLoader
       SPL binary pre-fills that slot (params@0x3fe0010, fdt@0x34d3e8,
       aux 0x180/0x180).  Our source SPL does not (u-boot spl_atf.c never
       heard of it) -> x20=0 -> params parse walked SPL text as garbage ->
       ep globals poisoned -> dead ERET.  The machine now pre-fills the slot
       (machine property `bl31-param-slot=on|off`, on by default; off
       reproduces the failure for regression).  PRODUCT FOLLOW-UP (repo):
       proper home = uboot-component patch (sources/uboot-v2017/patches)
       making spl_atf.c honor the handshake; also note vendor BL31 v1.3
       implements the same handshake in C with its own slot addresses
       (~0x6a000/0x7c000 region) — vendor-chain exit still stalls there
       (partial; source chain is the rehearsal's carried configuration);
    3. catch-all sink widening + PMU IRAM (earlier) remain prerequisite.
  Remaining chain niceties (not blocking M2): optee console silent (E/TC
  absent — optee works, just no uart output observed), PMU pcpu-powerdown
  handshake warnings ("nonboot cpus status" ERROR non-fatal), proper's
  `rockchip_set_serialno: could not find efuse/otp device` (M3 nvmem work).
* Older GICv3 status note (kept for history):
  - Machine now instantiates upstream `arm-gicv3` (GICD@0xfe600000, GICR frames
    @0xfe680000, LPI frames 0x20000, security_extn) + `gic600-typer` property
    patch (GIC-600 AE puts redistributor "Last" in TYPER bit4 — vendor BL31/SPL
    walk uses bit4; QEMU only sets bit3). BL31 GIC init now passes cleanly
    ("GICv3 without legacy support detected / driver initialized in EL3").
  - Board-identical component set now packaged as `uboot-ab-board.img`
    (vendor prebuilt atf-1/atf-2/atf-3/optee from rockdev uboot.img +
    repo-source u-boot.bin/dtb, `ubootfit.py extract` + contract gate + our
    mkemmc): vendor BL31 v1.3-fork runs its FULL platform init in QEMU
    (hdcp/keyladder timeouts benign, GIC OK, PMU domain warnings benign,
    "BL31: Initializing BL32" reached).
  - Remaining gap: BL31 cold-boot exit ERET target wrong (el3_exit ctx elr
    slot holds bss-area pointer 0x71520, not tee pc 0x8400000). Root area is
    the **SPL<->BL31 param-handoff ABI**, and it is a genuine product gap:
      * vendor BL31 (126KB→actually 0x30dbc-bin prebuilt) expects its own
        downstream param flavor; repo-source v2017 SPL marshals the flat
        v1.3 `bl31_params` (verified: h{type,ver,size}, pc@+8, spsr32@+16)
        which the prebuilt fork apparently re-derives bl32 entry via its
        opteed os-params path differently.
      * source-mode BL31 (upstream 2.13, repo patch series) parses the flat
        chain fine (helper memcpy OK) but its opteed v2 service then
        clobbers the bl32 ep globals with its own SP-context bookkeeping and
        next_image_type ends 1/ep-0 => exit lands nowhere. NOTE: the repo's
        own docs already say source-mode uboot-ab.img was never board-tested;
        QEMU rehearsal confirms both legs of that source chain are broken.
    Next moves (evidence-driven): objdump vendor atf-1.bin opteed init/ep-read
    offsets; write uboot-side patch making SPL emit exactly what the board
    vendor BL31 consumes (board chain is the fidelity target since the tee
    blob there is the real one); then M3 (signed FIT + keyladder semantics —
    note vendor BL31 already probes `keyladder`/hdcp at 0xfe37xxxx sinks:
    that is the crypto/efuse-adjacent block M3 must model).
  - Side notes recorded this session:
      * source 2.13 bl31: `zeromem` only cleans (not zeros) at that entrypoint
        site — earlier "bss wipe after main" theory was wrong;
      * vendor BL31 tolerates missing display/hdcp/keyladder/PMU regs as
        timeout+warning paths (sink-friendly);
      * our SPL's bl31_entry is `bl2_plat_get_bl31_params` inlined
        (arch-neutral spl_atf.c v2017) — flat layout, standard for the tree.

## Open fidelity notes

* crypto@fe370000 (hw SHA engine) not modeled — vendor SPL uses it; rehearsal SPL uses SW.
* sdhci host = generic-sdhci + SD card protocol (vendor real eMMC CMD6/EXT_CSD path);
  dwcmshc vendor-reg quirks land in sdhci RAZ/WI area so far tolerated.
* scmi-smc (arm,scmi-smc in spl dtb) unhandled: SMC traps… tolerated so far (clk goes via
  direct CRU in rk3588_clk_probe).
* GIC v3 not modeled yet (fe600000 in sink) — SPL tolerates, proper is the current suspect.
