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
