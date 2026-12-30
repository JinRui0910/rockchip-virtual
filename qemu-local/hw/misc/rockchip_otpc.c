/*
 * Rockchip RK3588 OTP controller (OTPC) emulation — "rk3588-reh" rehearsal.
 *
 * Register semantics are reconstructed from two real consumers in the
 * vendor u-boot-v2017 tree (see xuanniao-image-project docs/ and the
 * disassembled drivers/misc/rk3588-secure-otp.S in that tree):
 *
 *   read_byte  (C lines 62-94 in the .S debug info):
 *     AUTO_CTRL(0x04) = (word_idx << 16) | (burst << 8)   [burst=1 in SPL]
 *     dmb; AUTO_EN(0x08) = 1 (bit0) -> FSM kicks
 *     poll INT_ST(0x84) bit1 (RD_DONE), W1C by writing back
 *     dmb; DOUT0(0x20) latched word; byte extract at (off&3)*8
 *
 *   write_byte (C ~126-204): same AUTO_CTRL/AUTO_EN/INT_ST handshake with
 *     an additional op bit and PDIN(0x10) holding the word to program.
 *
 * The same FSM is used by the 5.10 kernel's drivers/nvmem/rockchip-otp.c
 * (rk3588_otp_read): AUTO_CTRL=(addr<<16)|(1<<8), AUTO_EN=1, poll
 * INT_ST bit1, read DOUT0; it addresses the non-secure window
 * (otp@fecc0000) with word index = nvmem_offset/4 + 0x300
 * (RK3588_NO_SECURE_OFFSET).
 *
 * Fuse aperture:
 *   word 0x000..0x2FF  secure area (OTP_S, window @fe3a0000)
 *   word 0x300..0x3FF  non-secure area (OTP_NS, window @fecc0000)
 * Both windows live on the SAME device and share ONE fuse array, so the
 * BootROM gate, the SPL's burn path (fe3a0000), the kernel nvmem view
 * (fecc0000) and the host burn tool (otp-file) always see the same
 * values, including within one boot.  The earlier code instantiated two
 * independent OTPC objects plus a BootROM copy loaded at reset; a fuse
 * burned by the SPL was then invisible to the kernel's nvmem driver
 * until the next QEMU run.
 *
 * Secure/non-secure filtering (mirrors the SoC's secure access check):
 *   - OTP_S window can read and program all words;
 *   - OTP_NS window can only read/program word 0x300..0x3FF.  Reads of
 *     the secure area return 0, programs there are dropped (the FSM still
 *     completes so a polling driver cannot hang).
 *
 * Program = one-shot OR into the word (bits only ever go 0->1), persisted to
 * an optional file so a reboot sees burned state — that is the whole point of
 * the rehearsal (fuse state must survive across qemu restarts).
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "hw/qdev-properties.h"
#include "qemu/cutils.h"
#include "hw/misc/rockchip_otpc.h"

#define TYPE_ROCKCHIP_OTPC "rk3588-otpc"
OBJECT_DECLARE_SIMPLE_TYPE(RockchipOtpcState, ROCKCHIP_OTPC)

#define RK_OTPC_WINDOW_SIZE   0x4000
#define RK_OTPC_WORD_IDX_MAX  0x400   /* words: 0x000-0x2FF S, 0x300-0x3FF NS */
#define RK_OTPC_NS_OFFSET     0x300   /* first NS word index */

/* register offsets (from disassembled SPL driver register touches) */
#define OTPC_AUTO_CTRL   0x04
#define OTPC_AUTO_EN     0x08
#define OTPC_PDIN0       0x10
#define OTPC_DOUT0       0x20   /* DOUT0..7 = 0x20..0x3C */
#define OTPC_INT_ST      0x84
#define OTPC_INT_RD_DONE 0x2    /* bit1, as seen in read poll `tbz x1,1` */
#define OTPC_INT_WR_DONE 0x1
#define OTPC_CTRL_OP_PROG 0x2   /* `orr w0,w0,2` in write path */

struct RockchipOtpcClass {
    SysBusDevice parent_obj;
};

struct RockchipOtpcState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;     /* secure window (sysbus region 0) */
    MemoryRegion iomem_ns;  /* non-secure window (sysbus region 1) */

    uint32_t words[RK_OTPC_WORD_IDX_MAX];
    uint32_t ctrl;        /* latched AUTO_CTRL */
    uint32_t pdin;        /* program data input */
    uint32_t dout[8];     /* latched read outputs */
    uint32_t int_st;

    char *otp_file;       /* persistence path (optional) */
    bool loaded;
};

/* Exported for the machine: the BootROM gate must read the SAME array the
 * device windows expose (no stale per-reset copy). */
uint32_t *rk_otpc_get_words(void *opaque)
{
    RockchipOtpcState *s = opaque;

    return s->words;
}

static void rk_otpc_persist(RockchipOtpcState *s)
{
    if (!s->otp_file || !s->otp_file[0]) {
        return;
    }
    if (g_file_set_contents(s->otp_file, (const char *)s->words,
                            sizeof(s->words), NULL) == FALSE) {
        error_report("rk3588-otpc: cannot persist %s", s->otp_file);
    }
}

/* is_ns: the access came through the fecc0000 (non-secure) window */
static bool rk_otpc_word_allowed(RockchipOtpcState *s, bool is_ns, uint32_t addr)
{
    if (addr >= RK_OTPC_WORD_IDX_MAX) {
        return false;
    }
    if (is_ns && addr < RK_OTPC_NS_OFFSET) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "otpc: NS access to secure fuse word 0x%x blocked\n", addr);
        return false;
    }
    return true;
}

static void rk_otpc_kick(RockchipOtpcState *s, bool is_ns)
{
    uint32_t addr = (s->ctrl >> 16) & 0xFFFF;
    uint32_t burst = (s->ctrl >> 8) & 0xFF;
    uint32_t op = s->ctrl & 0xFF;
    uint32_t i, n = burst ? burst : 1;

    if (n > 8) {
        n = 8;
    }
    if (op & OTPC_CTRL_OP_PROG) {
        /* program: one-shot OR, bits never return to 0 */
        if (rk_otpc_word_allowed(s, is_ns, addr)) {
            uint32_t old = s->words[addr];
            s->words[addr] |= s->pdin;
            if (s->words[addr] != old) {
                rk_otpc_persist(s);
            }
            s->int_st |= OTPC_INT_WR_DONE;
        } else {
            /* blocked secure access or out of range: complete the FSM with
             * nothing written (a polled driver must not hang). */
            s->int_st |= OTPC_INT_WR_DONE;
        }
    } else {
        for (i = 0; i < n; i++) {
            uint32_t a = addr + i;
            if (rk_otpc_word_allowed(s, is_ns, a)) {
                s->dout[i] = s->words[a];
            } else {
                s->dout[i] = 0;
            }
        }
        s->int_st |= OTPC_INT_RD_DONE;
    }
}

static uint64_t rk_otpc_read(void *opaque, hwaddr offset, unsigned size,
                             bool is_ns)
{
    RockchipOtpcState *s = opaque;

    switch (offset) {
    case OTPC_AUTO_CTRL:
        return s->ctrl;
    case OTPC_AUTO_EN:
        return 0; /* self-clearing kick */
    case OTPC_PDIN0:
        return s->pdin;
    case OTPC_INT_ST:
        return s->int_st;
    default:
        if (offset >= OTPC_DOUT0 && offset < OTPC_DOUT0 + 8 * 4) {
            return s->dout[(offset - OTPC_DOUT0) / 4];
        }
        /* vendor driver touches nothing else we know; return 0 like holes */
        qemu_log_mask(LOG_UNIMP, "otpc: read unimp off=0x%" HWADDR_PRIx "\n",
                      offset);
        return 0;
    }
}

static void rk_otpc_write(void *opaque, hwaddr offset, uint64_t val,
                          unsigned size, bool is_ns)
{
    RockchipOtpcState *s = opaque;

    switch (offset) {
    case OTPC_AUTO_CTRL:
        s->ctrl = (uint32_t)val;
        break;
    case OTPC_AUTO_EN:
        if (val & 1) {
            rk_otpc_kick(s, is_ns);
        }
        break;
    case OTPC_PDIN0:
        s->pdin = (uint32_t)val;
        break;
    case OTPC_INT_ST:
        s->int_st &= ~(uint32_t)val; /* W1C, as observed */
        break;
    default:
        if (offset >= OTPC_DOUT0 && offset < OTPC_DOUT0 + 8 * 4) {
            /* some flows may feed program data via the DOUT lane; harmless */
            s->pdin = (uint32_t)val;
            break;
        }
        qemu_log_mask(LOG_UNIMP, "otpc: write ignored off=0x%" HWADDR_PRIx
                      " val=0x%" PRIx64 "\n", offset, val);
        break;
    }
}

static uint64_t rk_otpc_read_s(void *opaque, hwaddr offset, unsigned size)
{
    return rk_otpc_read(opaque, offset, size, false);
}

static void rk_otpc_write_s(void *opaque, hwaddr offset, uint64_t val,
                            unsigned size)
{
    rk_otpc_write(opaque, offset, val, size, false);
}

static uint64_t rk_otpc_read_ns(void *opaque, hwaddr offset, unsigned size)
{
    return rk_otpc_read(opaque, offset, size, true);
}

static void rk_otpc_write_ns(void *opaque, hwaddr offset, uint64_t val,
                             unsigned size)
{
    rk_otpc_write(opaque, offset, val, size, true);
}

static const MemoryRegionOps rk_otpc_ops_s = {
    .read = rk_otpc_read_s,
    .write = rk_otpc_write_s,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps rk_otpc_ops_ns = {
    .read = rk_otpc_read_ns,
    .write = rk_otpc_write_ns,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* Load the persisted fuse array.  This MUST run at realize time, not only in
 * the device reset: the machine's BootROM reset handler is registered in
 * mc->init and therefore runs BEFORE the sysbus reset tree, so it reads the
 * fuse array (the fuse gate) before any device reset would have reloaded
 * the file.  Loading at realize guarantees the gate sees the burned state on
 * the very first boot. */
static void rk_otpc_load(RockchipOtpcState *s)
{
    if (s->loaded) {
        return;
    }
    s->loaded = true;
    if (s->otp_file && s->otp_file[0] &&
        g_file_test(s->otp_file, G_FILE_TEST_EXISTS)) {
        GMappedFile *mf = g_mapped_file_new(s->otp_file, FALSE, NULL);
        if (mf) {
            size_t len = g_mapped_file_get_length(mf);
            if (len > sizeof(s->words)) {
                len = sizeof(s->words);
            }
            memcpy(s->words, g_mapped_file_get_contents(mf), len);
            g_mapped_file_unref(mf);
        }
    }
}

static void rk_otpc_reset(DeviceState *dev)
{
    RockchipOtpcState *s = ROCKCHIP_OTPC(dev);
    rk_otpc_load(s);
    s->ctrl = 0;
    s->pdin = 0;
    s->int_st = 0;
    memset(s->dout, 0, sizeof(s->dout));
}

static void rk_otpc_realize(DeviceState *dev, Error **errp)
{
    RockchipOtpcState *s = ROCKCHIP_OTPC(dev);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem_ns);
    rk_otpc_load(s);
}

static Property rk_otpc_properties[] = {
    DEFINE_PROP_STRING("otp-file", RockchipOtpcState, otp_file),
    DEFINE_PROP_END_OF_LIST(),
};

static const VMStateDescription vmstate_rk_otpc = {
    .name = "rk3588-otpc",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(words, RockchipOtpcState, RK_OTPC_WORD_IDX_MAX),
        VMSTATE_END_OF_LIST()
    }
};

static void rk_otpc_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    device_class_set_props(dc, rk_otpc_properties);
    dc->reset = rk_otpc_reset;
    dc->realize = rk_otpc_realize;
    dc->vmsd = &vmstate_rk_otpc;
}

static void rk_otpc_instance_init(Object *obj)
{
    RockchipOtpcState *s = ROCKCHIP_OTPC(obj);

    memory_region_init_io(&s->iomem, obj, &rk_otpc_ops_s, s,
                          TYPE_ROCKCHIP_OTPC, RK_OTPC_WINDOW_SIZE);
    memory_region_init_io(&s->iomem_ns, obj, &rk_otpc_ops_ns, s,
                          TYPE_ROCKCHIP_OTPC "-ns", RK_OTPC_WINDOW_SIZE);
}

static const TypeInfo rk_otpc_info = {
    .name = TYPE_ROCKCHIP_OTPC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RockchipOtpcState),
    .instance_init = rk_otpc_instance_init,
    .class_init = rk_otpc_class_init,
};

static void rk_otpc_register_types(void)
{
    type_register_static(&rk_otpc_info);
}

type_init(rk_otpc_register_types)
