# QEMU patch series (rehearsal delta on top of upstream QEMU)

`qemu/` is a git submodule pinned to **upstream QEMU v8.2.2**
(`11aa0b1ff115b86160c4d37e7c37e6a6b13b77ea`).  Everything this project
changes in QEMU is in this directory as a 6-patch series:

| patch | content |
| --- | --- |
| `0001-hw-arm-add-rk3588-reh-...patch` | new `hw/arm/rk3588_reh.c` (BootROM/boot-chain rehearsal machine: vendor IDB parse + OTP_RSA_HASH + RSA-PSS verify; UART2 IRQ wired to GIC SPI 333) + its `hw/arm/Kconfig` / `hw/arm/meson.build` registration |
| `0002-hw-misc-add-Rockchip-RK3588-sOTP-...patch` | new `hw/misc/rockchip_otpc.c` + `include/hw/misc/rockchip_otpc.h` (sOTP/OTPC model; OTP_RSA_HASH words 0x270..0x277, enable byte word[8]) + registration |
| `0003-hw-intc-arm_gicv3-add-gic600-typer-...patch` | `arm-gicv3` `gic600-typer` property: sets `GICR_TYPER` "Last" in bit 4 (GIC-600 AE) for vendor BL31/SPL walks |
| `0004-hw-sd-sdhci-INT_STATUS-SDMA-fixes-and-Auto-CMD23-...patch` | sdhci: INT_STATUS ungated from NISEN, SDMA boundary resume, Auto-CMD23 (CMD23 argument-2 block count) |
| `0005-hw-sd-eMMC-card-protocol-model-and-RPMB-partition.patch` | `sd-card-mmc`: JEDEC eMMC protocol + RPMB partition (frames, HMAC-SHA256, write counter, key program, `rpmb-file` persistence) |
| `0006-hw-misc-add-Rockchip-RK3588-crypto-v2-hash-engine-mo.patch` | `hw/misc/rockchip_crypto.c`: crypto v2 hash engine @0xfe370000 (CRYPTO_HASH_CTL / DMA LLI / INT_ST / HASH_VALID / DOUT), SHA-256 streaming for the vendor SPL's `CONFIG_SPL_FIT_HW_CRYPTO` path |

Apply order is numeric; the series is applied by `scripts/qemu-prepare.sh`
(which resets the submodule working tree first), then QEMU is configured and
built normally (`qemu/build`, gitignored).

Patches are `git format-patch` output against v8.2.2: `git -C qemu am
../patches/qemu/*.patch` works too, or `git apply`.

Note: the series was generated against the *git* tree of v8.2.2
(`pc-bios` intact).  If you prefer the Ubuntu `+ds` tarball instead of the
submodule, its `pc-bios` strips the edk2 blobs — create empty stub files for
the names in `pc-bios-stublist.txt` before `configure`.
