/*
 * RK3588 OTP controller (OTPC) rehearsal device — see hw/misc/rockchip_otpc.c
 */
#ifndef HW_MISC_ROCKCHIP_OTPC_H
#define HW_MISC_ROCKCHIP_OTPC_H

#define TYPE_ROCKCHIP_OTPC "rk3588-otpc"

/* Both OTPC apertures (secure fe3a0000 / non-secure fecc0000) are two
 * memory regions of ONE device sharing one fuse array; the BootROM gate
 * obtains the array through this accessor (no stale per-reset copy). */
uint32_t *rk_otpc_get_words(void *opaque);

#endif /* HW_MISC_ROCKCHIP_OTPC_H */
