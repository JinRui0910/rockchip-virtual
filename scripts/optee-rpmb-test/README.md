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
