# OP-TEE secure-storage-over-RPMB test (rehearsal)

Goal: drive a TA that stores data through OP-TEE with `CFG_RPMB_FS=y`
(ta/avb uses `TEE_STORAGE_PRIVATE_RPMB`) and observe the eMMC model's RPMB
being used.

What is needed (none of it is in the product rootfs today):
- `tee-supplicant` + `libteec` from optee_client (built here from tag 4.9.0
  with the aarch64 toolchain; `make ... CFG_TEE_SUPP_LOG_LEVEL=4
  build-tee-supplicant`), installed as `/usr/bin/tee-supplicant`,
  `/usr/lib64/libteec.so.2*`; default TA dir `/lib/optee_armtz`.
- the OP-TEE TAs from `optee_os` `out/arm-plat-rockchip/ta/*/*.ta`
  (avb 023f8f1a…, pkcs11, remoteproc, trusted_keys) in `/lib/optee_armtz/`.
- `rbtest` (rbtest.c): libteec client that opens the AVB TA and does
  WRITE/READ_ROLLBACK_INDEX + WRITE/READ_PERSIST_VALUE.
- `rbtest.sh`: minimal init script (`init=/rbtest.sh`, root mounted `ro`,
  `/tmp` on tmpfs) that mounts proc/sys/dev, starts tee-supplicant, runs
  rbtest and cats the logs to /dev/console.

Current blockers hit during the test (2026-12-30):
1. u-boot side: OP-TEE's RPMB probe-capability RPCs (22/23/24) are unknown to
   u-boot; u-boot DOES implement the legacy RPMB RPC (cmd 1,
   OpteeRpcCmdRpmb) but `OpteeClientSMC.c` discards the RPC callback result
   (`(void) OpteeRpcCallback(&ArmSmcArgs);`) — the "return from RPC" carries
   no result, so OP-TEE never sees TEE_ERROR_NOT_IMPLEMENTED and never falls
   back to the legacy path.  The AVB TA's storage call at boot therefore
   fails before Linux (no RPMB traffic; imgs/rpmb.bin unchanged).
2. Linux side: with the init-script route the supplicant starts and
   /dev/tee0, /dev/teepriv0, /dev/mmcblk0rpmb all exist, TEEC_InitializeContext
   succeeds, but long-running runs hit the pre-existing guest-side PM/rng
   stall (rk_rng/hwrng thread stuck in pm_runtime_resume → RCU stall) and
   intermittent sdhci "Timeout waiting for hardware interrupt" on multi-block
   ACMD23 transfers (also seen in earlier rw-rootfs logs).  The systemd boot of
   this rootfs does not reach multi-user in the rehearsal (jobs waiting for
   /dev/ttyFIQ0 and the a588 data/ramoops units).

Follow-up (2026-12-30, second pass) — where the supplicant test actually hangs:
- rng-off test dtb (mk-rngoff-dtb.sh) removes the RCU stalls caused by the
  rk_rng hwrng kthread blocking in an SCMI clock enable.
- With that dtb the first Linux-side TEE call is the hang: when tee-supplicant
  opens /dev/teepriv0, the kernel's optee_open() queues the optee_bus_scan
  workqueue (PTA_CMD_GET_DEVICES_SUPP); that kworker blocks forever inside the
  TEE call — serial shows "rcu: INFO: rcu_sched detected stalls" with
  "Workqueue: optee_bus_scan optee_bus_scan", "task:kworker/1:2 state:R",
  i.e. the vCPU is spinning inside the SMC to secure world (OP-TEE not
  returning).  The earlier kernel probes (optee_probe, PTA_CMD_GET_DEVICES at
  boot) had worked, so OP-TEE reacts before the supplicant's open.
- The intermittent sdhci "Timeout waiting for hardware interrupt" seen in
  some runs (CC|TC already set in the dump) is a separate symptom that shows
  up when a vCPU is stuck; not the direct cause of this hang.
- Not yet tried: booting Linux without the u-boot boot_android/vbootkey TEE
  calls (e.g. via the u-boot shell "run distro_bootcmd") to see whether the
  OP-TEE SUPP enumeration then works — this would tell whether the parked
  u-boot RPC-result bug is what leaves secure world wedged.

Follow-up (2026-12-30, third pass) — the Linux hang is a TF-A EL3 fault:
- Booted Linux from the u-boot shell with "run distro_bootcmd" (skipping
  boot_android/vbootkey, so u-boot makes no OP-TEE calls): the same hang
  (optee_bus_scan workqueue, RCU stall) still happens -> the parked u-boot
  RPC-result bug is NOT what wedges secure world for the Linux-side call.
- Sampled the vCPUs with the QEMU monitor/gdbstub at the hang:
    CPU#1 (the kworker doing the TEE call): PC=0x5e200
      (= TF-A bl31.elf sync_exception_sp_elx -> report_unhandled_exception),
      x0=0x32000004 (OPTEE_SMC_CALL_WITH_ARG), x1=0, x2=0x09200000
      (OP-TEE shmem arg), x3=0
    CPU#0: in the kernel (normal work)
  So TF-A BL31 takes an unhandled synchronous exception at EL3 while handling
  the OP-TEE SMC from the Linux kworker and the vCPU parks on the EL3 vector;
  the kernel then reports the RCU stall on that CPU.  The boot-time OP-TEE
  calls (optee probe) go through the same SPD fine, so something about this
  call path (kworker context / supplicant open) triggers the BL31 fault.
  Next: get ESR_EL3/FAR_EL3 (add TF-A crash logging or QEMU trace) to see the
  exception class, or check the RK TF-A build's OP-TEE SPD integration.

Follow-up (2026-12-30, fourth pass) — EL3 fault root-caused & fixed:
- `-d int` trace: the first SMC after boot from EL2 (kernel __arm_smccc_smc) is
  taken to the EL3 vector at 0x5e400, which faults: "Prefetch Abort ...
  ESR 0x21/0x86000005 ... FAR 0x5e400 ... ELR 0x5e400 ... to EL3 PC 0x5e200"
  (translation fault level 3 on the vector).  Cause: the source-built TF-A
  2.13 BL31 is bigger than the product's: its .bss/.xlat_table reach 0xdc000,
  but the preloader-atags ATF reservation is 0x40000..0xa0000.  The kernel
  therefore gets a RAM bank at 0xa0000..0x100000 and overwrites BL31's BSS
  (incl. the EL3 page tables); the next SMC then faults on the EL3 vector
  fetch and the vCPU parks on the vector (infinite prefetch-abort loop).
- Fix (rehearsal dtb): mkdtblean.py now adds a no-map reserved-memory node
  `bl31-tail@a0000` (0xa0000, 0x60000) so the kernel never uses that RAM.
  With it the supplicant test no longer hangs: tee-supplicant runs, the
  optee_bus_scan workqueue completes, rbtest starts, TEEC_InitializeContext
  succeeds.
- Next issue: TEEC_OpenSession on the AVB TA returns 0xFFFF000D
  (TEE_ERROR_BUSY).  The supplicant log shows OP-TEE sends RPC 0x16
  (RPMB probe reset) at the open, tee-supplicant 4.9.0 answers
  "Cmd [0x16] not supported" (it has no probe-capability RPCs), and OP-TEE
  then should fall back to the legacy RPMB RPC (cmd 1) - but the supplicant
  log shows no further request (no legacy RPC, no LOAD_TA) and the session
  open fails BUSY.  To investigate: OP-TEE's probe->legacy fallback, the
  user-TA load RPC (LOAD_TA) and the supplicant's legacy rpmb path (CID from
  /sys/class/mmc_host/mmc0/mmc0:0001/cid, /dev/mmcblk0rpmb ioctls).

Follow-up (2026-12-30, fifth pass) — supplicant RPC trace at the TA open:
- tee-supplicant was rebuilt with an RPC trace (supplicant-rpc-trace.patch,
  log level 4).  At TEEC_OpenSession on any TA the sequence is:
    RPC func=0x16 (OPTEE_RPC_CMD_RPMB_PROBE_RESET) -> "Cmd [0x16] not supported",
        ret=0xffff000a (NOT_SUPPORTED)
    RPC func=0x6 (SHM_ALLOC) ret=0
    RPC func=0x1 (OPTEE_MSG_RPC_CMD_RPMB, legacy) ret=0
    RPC func=0x7 (SHM_FREE) ret=0
  i.e. OP-TEE does fall back to the legacy RPMB RPC and the supplicant's
  legacy GET_DEV_INFO succeeds.  No LOAD_TA (0x0) request is ever sent.
  The open then returns 0xFFFF000D (TEE_ERROR_BUSY, origin TEE) for all four
  TAs (avb/pkcs11/remoteproc/trusted_keys) - OP-TEE's tee_ta_open_session()
  "deadlock avoided" path: tee_ta_try_set_busy(ctx) failed, the TA context is
  already busy.  Later opens only repeat the 0x16 probe (no SHM/legacy RPC).
  To investigate next: why the TA ctx is busy / why the TA load does not ask
  the supplicant (LOAD_TA RPC) - check OP-TEE's user_ta init/load path and the
  storage init that runs inside the open session.

Follow-up (2026-12-30, sixth pass) — OP-TEE trace, real cause of TEE_ERROR_BUSY:
- OP-TEE's trace was invisible because the rockchip platform's console is
  off by default (CFG_EARLY_CONSOLE=n).  Adding
  CFG_TEE_CORE_LOG_LEVEL=4 + CFG_EARLY_CONSOLE=y (base 0xfea00000, 115200)
  to the optee build makes D/TC / I/TC / E/TC lines appear on the serial.
- Trace showed the real chain:
    E/TC ... tee_fs_init_key_manager: Secure storage will not be available
    D/TC ... legacy_rpmb_init: Trying legacy RPMB init / Syncing device info
    D/TC ... rpmb_set_dev_info: RPMB size is 2*128 KB, CID fe014e4d4d4330344742c8f6552a6115
    D/TC ... legacy_rpmb_init: RPMB INIT: Deriving key
    E/TC ... legacy_rpmb_init: Deriving key failed with error 0xffff000d
  The platform overrides tee_otp_get_hw_unique_key() (platform_rk3588.c):
  the HUK is read from the OTP at word index 0x104 (4 words), and if empty
  it is generated from the secure TRNG (0xfe200000, not modelled) and then
  persisted into the OTP.  Empty OTP + unmodelled TRNG -> poll timeout ->
  TEE_ERROR_BUSY -> key derivation fails -> TA session open returns BUSY.
  (The earlier "HUK = zeros because CFG_INSECURE=y" assumption was wrong for
  this platform: the strong rockchip override wins.)
- Provisioned a HUK into the OTP (words 0x104..0x107, default
  00112233445566778899aabbccddeeff) and re-derived the RPMB key with the CID
  the OP-TEE/supplicant actually uses (the kernel sysfs CID
  fe014e4d4d4330344742c8f6552a6115): key = 396f7e66...4b0573
  (scripts/optee-rpmb-key.py now reads the OTP HUK and uses that CID).
- With that the OP-TEE key derivation works ("RPMB: Using generated key") and
  the legacy write-counter read RPC reaches the supplicant (RPC 0x1,
  cmd=0x0, "Req: 1 frame(s) of type 0x0002", rsp 512).  But the card model
  never sees the request (temporary RPMB-REQ/RES debug prints absent) and
  the supplicant gets a response frame with result 0x0007 (key not
  programmed): OP-TEE logs "Auth key not yet written" -> CFG_RPMB_WRITE_KEY
  unset -> session open fails with 0xF0100003 (STORAGE_NOT_AVAILABLE).
  Next: the kernel RPMB chardev (/dev/mmcblk0rpmb) ioctl path - the
  supplicant's DATA_REQ frames do not reach the card through the kernel.

Follow-up (2026-12-30, seventh pass) — RPMB_EMU default in tee-supplicant; real
RPMB path now reached:
- optee_client 4.9.0's tee-supplicant defaults to RPMB_EMU=1
  (tee-supplicant/Makefile: `RPMB_EMU ?= 1`): RPMB is EMULATED inside the
  supplicant (in-memory 2x128KB, a Micron test CID fe014e4d..., "key not
  programmed" 0x07, size 2*128KB).  That is why the card model never saw any
  request and the earlier CID/key were wrong.  Rebuild with RPMB_EMU=0
  (clean the tee-supplicant objects - the Makefile does not rebuild on the
  flag change):
    make ... O=/tmp/oc-build CFG_TEE_SUPP_LOG_LEVEL=4 RPMB_EMU=0 build-tee-supplicant
- With RPMB_EMU=0 the real path works: supplicant DATA_REQ -> /dev/mmcblk0rpmb
  -> kernel mmc rpmb chardev (CMD6 PART_CONFIG=3, CMD25 on part 3 with frame
  type 2 write-counter-read / type 3 WRITE / type 5 STATUS) -> the card model.
  The OP-TEE's RPMB writes reach the model now; with the key matching
  (HMAC(OTP HUK, card CID aa5859... masked) = 28a64e89...) the card accepts
  them (MAC ok, write counter 0 -> 2, one data block written).
- Current failure: TEEC_OpenSession returns 0xFFFF000E
  (TEE_ERROR_COMMUNICATION) after the OP-TEE's RPMB init writes; the OP-TEE
  likely gives up on the write-response verification (rpmb_dead).  Needs the
  verbose OP-TEE trace (CFG_TEE_CORE_LOG_LEVEL=4 + CFG_EARLY_CONSOLE=y) -
  note the verbose+early-console rebuild hung at the BL31/BL32 stage once
  this round (same flags worked earlier; re-check the CFG_EARLY_CONSOLE_*
  values).

Follow-up (2026-12-30, eighth pass) — model STATUS echo fix; RPMB FS works, TA
ELF load fails:
- The OP-TEE trace said "Unexpected block index" in its write-response
  verification: the model's RPMB STATUS response always echoed address 0.
  Fixed: the model now remembers the last request's address/block count
  (rpmb_last_addr/rpmb_last_cnt) and echoes them in the STATUS response.
- Result: OP-TEE logs "Found working RPMB device"; the RPMB FS is created and
  written over the model (write counter 0 -> 9, blocks 0/1/3) - OP-TEE secure
  storage over the eMMC RPMB model initialises and writes.
- Next blocker: the TA binary load.  The REE store asks tee-supplicant
  (LOAD_TA) and the TA file in /lib/optee_armtz is readable, but OP-TEE's ldelf
  rejects the ELF: "check_range:241 .dynstr/STRTAB 0x0 out of range" ->
  ldelf failed with res 0xffff0005 (TEE_ERROR_BAD_FORMAT) -> OpenSession
  0xffff0005.  Note the TA's .dynstr section is at 0x13a20 (sh_link of .dynsym
  = 7) and the section headers sit beyond the PT_LOAD segments.  Next: compare
  the ldelf's e64_save_symtab expectations with the built TA ELF (optee_os
  4.10 ldelf vs the ta/avb build) - or try the other TAs (pkcs11 etc.).

Follow-up (2026-12-30, ninth pass) — ldelf vs TA ELF, and a new "No space"
observation:
- Confirmed the real RPMB path values in the OP-TEE trace: CID aa5859...
  (card model CID), RPMB size 16*128 KB, key derived from the OTP HUK.
- TA load fails in OP-TEE's ldelf with
  "check_range:241 .dynstr/STRTAB 0x0 out of range" -> 0xffff0005
  (TEE_ERROR_BAD_FORMAT).  The built TA ELF (ta/avb/*.stripped.elf, the ELF
  inside the .ta) has .dynstr at 0x13a20 with .dynsym sh_link=7 and the
  section headers at the end of the file (e_shoff 0x156b8, 17 sections,
  image size 0x15af8); ldelf copies the section headers via
  sys_copy_from_ta_bin(handle, e_shoff) and then computes
  dynstr = shdr[str_idx].sh_addr + load_addr - the observed value was 0.
  Might be a TA/ldelf version mismatch (optee_os 4.10 ldelf vs the TA
  build/toolchain) or the ta-bin offset base.
- rbtest2 (open session on all four TAs: avb 023f8f1a, 80a4c275, f04a0fe7,
  fd02c9da): all return 0xFFFF0008 (ITEM_NOT_FOUND); tee-supplicant logs
  "failed to open the ta /lib/optee_armtz/<uuid>.ta TA-file" and the kernel
  prints an ext4 "No space for ..." message with comm=tee-supplicant.  Note
  the rootfs is mounted RO in the test image; the OP-TEE REE FS / TA version
  DB writes and the supplicant's FS go through it.  (An earlier run with
  rbtest did read the avb TA and reached ldelf, so the TA file itself is
  readable - the difference needs a closer look.)

Follow-up (2026-12-30, tenth pass) — the real blocker behind "TA not found" is an
ext4 directory-checksum problem in the test rootfs:
- With the TA directory checksums repaired (e2fsck -fyD) and a fresh RPMB
  state, the "Secure Storage TA" store lookup no longer returns 0xffff000f
  (TEE_ERROR_SECURITY, from the stale REE FS/RPMB hash) and falls through to
  the REE store - but tee-supplicant still fails to open the TA files:
    EXT4-fs warning (mmcblk0p4): ext4_dirblock_csum_verify:404: inode #28960:
    comm tee-supplicant: No space for directory leaf checksum.
    Please run e2fsck -D.
  and the kernel rejects the lookup (__ext4_find_entry checksum error).  The
  GUEST kernel therefore cannot read /lib/optee_armtz at all.
- e2fsck -fyD (host) run on the rootfs copy did not fix it, and recreating the
  directory on the host (new inode 28971) shows the same warning: the guest's
  ext4 sees invalid directory-block checksums on directories written through
  the host's loop mount.  (An earlier rbtest run did list the directory and
  read the TA file, so this may be a checksum-feature / host-ext4 edit
  interaction.)
- Also observed: with a RO rootfs the OP-TEE REE FS / TA version DB writes
  fail; a tmpfs fs-parent-path (tee-supplicant -f /tmp) works around that.
- Note the RPMB data area and the REE FS (the TEE's dirfile) are a matched
  pair: after changing the fs-parent-path the old RPMB hash no longer matches
  ("Secure Storage TA" lookup -> 0xffff000f SECURITY).  Reset the model's
  RPMB state together with the REE FS (scripts/optee-rpmb-key.py resets data
  and counter) before a fresh run.

Follow-up (2026-12-30, eleventh pass) — ext4 dir checksum deep dive:
- The test rootfs is ext4 with metadata_csum (block 4096, inode 256).  The
  /usr/lib/optee_armtz directory block (single 4096-byte block, inode 28971)
  does contain a valid checksum tail: at offset 4084
  "00 00 00 00 0c 00 00 de 83 57 95 8c" (det_reserved_zero1=0,
  det_rec_len=12, det_reserved_zero2=0, det_reserved_ft=0xde, checksum
  0x8c955783); the test image's rootfs_a contains the identical block (md5
  match with /tmp/rootfs-rb.img).
- The guest kernel's ext4 verify (fs/ext4/namei.c ext4_dirblock_csum_verify ->
  get_dirent_tail) nevertheless logs "No space for directory leaf checksum"
  for that inode, i.e. its tail lookup fails although the on-disk tail looks
  right; an earlier rbtest run (before the host-side edits/e2fsck) could list
  the directory and read the TA files.  The guest 5.10 vendor ext4 code path
  and the metadata_csum/i_csum_seed handling is the next thing to check -
  or avoid the guest reading host-edited ext4 directories altogether.

Follow-up (2026-12-30, twelfth pass) — directory read is back; ldelf dynstr issue
is the remaining blocker:
- After recreating /usr/lib/optee_armtz on the host and rerunning e2fsck, the
  GUEST can list the directory and read the TA files again ("ls" shows all
  four .ta files, "head" shows the HSTO header) and tee-supplicant serves the
  TA over LOAD_TA.  The earlier "No space for directory leaf checksum" was
  transient/host-edit related.
- The TA load now reaches ldelf and fails with
  "check_range:241 .dynstr/STRTAB 0x0 out of range" -> 0xffff0005
  (TEE_ERROR_BAD_FORMAT) again.  ldelf's e64_save_symtab takes
  shdr[dynsym].sh_link (7) and sets dynstr = shdr[7].sh_addr + load_addr; the
  observed pointer is 0.  The syscall argument order between ldelf/sys.c and
  the core (ldelf_syscall_copy_from_bin(dst, offs, n, handle)) is consistent,
  so suspect the copy_section_headers path / the ta-bin offset base
  (handle->offs vs e_shoff).

Follow-up (2026-12-30, thirteenth pass) — ldelf reads the TA's PT_DYNAMIC as
all zeros:
- Instrumented ldelf/ta_elf.c (temporarily, via the product optee
  do_compile.sh step; reverted): the failing check is in
  add_deps_from_segment(), not e64_save_symtab().  It calls
  read_dyn(elf, addr=0x14000, n) for the PT_DYNAMIC (memsz 0x110, 17
  entries) and gets tag=0/val=0 for every entry, so str_tab stays NULL and
  check_range() reports ".dynstr/STRTAB 0x0 out of range".
  load_addr is 0x4008a000, so the read address is 0x4009e000, i.e. the RW
  LOAD segment (offset 0x15000, vaddr 0x14000, filesz 0x5e4, memsz 0x7e98)
  is not populated where addr + load_addr points after populate_segments()
  (the dynamic section's real contents are 0x13a20/0x3a20...).
- This is the remaining blocker for loading the TA: the ldelf's segment
  population / address layout for this TA build (pad_begin/ASLR, offset base,
  or the map_zi + copy path) needs to be checked.  Standard optee build
  restored.

Follow-up (2026-12-30, fourteenth pass) — the RW segment is mapped where
expected but its content is zeros:
- Instrumented ldelf populate_segments/read_dyn: for the TA's RW LOAD segment
  (vaddr=0x14000, offset=0x15000, filesz=0x5e4, memsz=0x7e98) the ldelf maps
  va=0x4005f000 with load_addr=0x4004b000 (va = load_addr+vaddr as expected)
  and sys_copy_from_ta_bin(va, filesz, handle, offset) returns success, but
  read_dyn at addr+load_addr = 0x4005f000 sees tag=0 for all 17 PT_DYNAMIC
  entries - i.e. the segment content was not written to the mapped address
  (or the store returned zeros for offset 0x15000).
- Next: check the bin_handle/copy path for this TA (ldelf_syscall_copy_from_bin
  -> binh_copy_to -> ree_fs_ta_read with data_user; copy_to_user into the
  ldelf address space) and whether the ta-bin offset base (ELF start in .ta)
  matches the ldelf's ELF-relative offsets.

Follow-up (2026-12-30, fifteenth pass) — ta-bin read path values:
- Instrumented the core ta-bin path: binh_copy_to(offs=0x15000, b_offs=0x14da0,
  n=0x5e4, vu=0x400...000) then ree_fs_ta_read(offs=0x14fe8, len=0x260) (the
  skip) and ree_fs_ta_read(offs=0x15248, len=0x5e4, src=shm+0x15248,
  user=<ldelf va>, type=0x1 = SHDR_BOOTSTRAP_TA, not encrypted).
  So the store's source/offset base is right: the TA image starts at 0x248 in
  the .ta (shdr + bootstrap), the RW's PT_DYNAMIC is at image+0x15248, and the
  copy targets the ldelf's address which should equal load_addr + 0x14000.
  The DYNAMIC content still reads as zeros in ldelf's read_dyn, so the
  copy_to_user into the ldelf user context (or the ldelf's read address) is the
  remaining suspect.

Follow-up (2026-12-30, sixteenth pass) — END-TO-END SECURE STORAGE OVER RPMB:
- The ldelf TA load works once the TA file has been read from the guest
  first: the RW segment (PT_DYNAMIC) content is present (aftercopy readback
  [0]=0x00000004 DT_HASH ...), and the AVB TA loads and opens.
- rbtest (libteec client, AVB TA 023f8f1a-...):
    RBTEST: open session 0 (err 0x4)
    RBTEST: write rollback index=7 -> 0 (err 0x4)
    RBTEST: read rollback index -> 0 (err 0x4) value=7
    RBTEST: write persist value -> 0 (err 0x4)
    RBTEST: read persist value -> 0 (err 0x4) 'hello-from-optee-rpmb'
  i.e. the AVB TA's rollback index and persistent value are stored by OP-TEE
  in its RPMB-backed secure storage and read back through the eMMC RPMB model
  (model write counter advances; "Found working RPMB device" in the OP-TEE
  trace).
- The read persist value needed TEEC_MEMREF_TEMP_INOUT for the value param
  (the AVB TA checks for MEMREF_INOUT); rbtest.c was fixed accordingly.
- Reproduced twice.  Evidence: ../evidence/optee-rpmb-storage.log.
- Test init script: scripts/optee-rpmb-test/rbtest.sh (warm-up TA read,
  tee-supplicant -f /tmp, rbtest).
