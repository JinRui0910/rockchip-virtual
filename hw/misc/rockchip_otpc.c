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
 * Fuse aperture matches the vendor driver split:
 *   word 0x000..0x2FF  secure area (OTP_S), 0x300..0x3FF non-secure mirror
 *   (C driver adds RK3588_NO_SECURE_OFFSET=0x300 words; RK3588_MAX_BYTES=0x400).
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

#define TYPE_ROCKCHIP_OTPC "rk3588-otpc"
OBJECT_DECLARE_SIMPLE_TYPE(RockchipOtpcState, ROCKCHIP_OTPC)

#define RK_OTPC_WINDOW_SIZE   0x4000
#define RK_OTPC_WORD_IDX_MAX  0x400   /* words: 0x000-0x2FF S, 0x300-0x3FF NS */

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
    MemoryRegion iomem;

    uint32_t words[RK_OTPC_WORD_IDX_MAX];
    uint32_t ctrl;        /* latched AUTO_CTRL */
    uint32_t pdin;        /* program data input */
    uint32_t dout[8];     /* latched read outputs */
    uint32_t int_st;
    uint32_t intlog;      /* RD_DONE/WR_DONE; W1C */

    char *otp_file;       /* persistence path (optional) */
    bool loaded;
};

static void rk_otpc_persist(RockchipOtpcState *s)
{
    GString *path;
    if (!s->otp_file) {
        return;
    }
    path = g_string_new(s->otp_file);
    if (g_file_set_contents(s->otp_file, (const char *)s->words,
                            sizeof(s->words), NULL) == FALSE) {
        error_report("rk3588-otpc: cannot persist %s", path->str);
    }
    g_string_free(path, TRUE);
}

static void rk_otpc_kick(RockchipOtpcState *s)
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
        if (addr < RK_OTPC_WORD_IDX_MAX) {
            s->words[addr] |= s->pdin;
            s->int_st |= OTPC_INT_WR_DONE;
            rk_otpc_persist(s);
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "otpc: prog oob %u\n", addr);
            s->int_st |= OTPC_INT_WR_DONE; /* complete w/ nothing written */
        }
    } else {
        for (i = 0; i < n && addr + i < RK_OTPC_WORD_IDX_MAX; i++) {
            s->dout[i] = s->words[addr + i];
        }
        s->int_st |= OTPC_INT_RD_DONE;
    }
}

static uint64_t rk_otpc_read(void *opaque, hwaddr offset, unsigned size)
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
        if (s->intlog++ < 6) {
            error_report("otpc dbg: read INT_ST -> 0x%x (ctrl 0x%08x)",
                         s->int_st, s->ctrl);
        }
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
                          unsigned size)
{
    RockchipOtpcState *s = opaque;

    switch (offset) {
    case OTPC_AUTO_CTRL:
        s->ctrl = (uint32_t)val;
        error_report("otpc dbg: CTRL <= 0x%08x (sz %u)", (uint32_t)val, size);
        break;
    case OTPC_AUTO_EN:
        error_report("otpc dbg: EN <= %d ctrl=0x%08x", (int)(val & 1), s->ctrl);
        if (val & 1) {
            rk_otpc_kick(s);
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

static const MemoryRegionOps rk_otpc_ops = {
    .read = rk_otpc_read,
    .write = rk_otpc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rk_otpc_reset(DeviceState *dev)
{
    RockchipOtpcState *s = ROCKCHIP_OTPC(dev);
    if (!s->loaded) {
        s->loaded = true;
        if (s->otp_file && g_file_test(s->otp_file, G_FILE_TEST_EXISTS)) {
            if (g_file_get_contents(s->otp_file, NULL, NULL, NULL)) {
                /* re-read via mapped API to keep size safe */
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
    }
    s->ctrl = 0;
    s->pdin = 0;
    s->int_st = 0;
    memset(s->dout, 0, sizeof(s->dout));
}

static void rk_otpc_realize(DeviceState *dev, Error **errp)
{
    RockchipOtpcState *s = ROCKCHIP_OTPC(dev);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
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

    memory_region_init_io(&s->iomem, obj, &rk_otpc_ops, s,
                          TYPE_ROCKCHIP_OTPC, RK_OTPC_WINDOW_SIZE);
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
