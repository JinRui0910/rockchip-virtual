/*
 * rk3588-reh: RK3588 boot-chain rehearsal machine.
 *
 * Why: run the REAL vendor-tree SPL (including its pre-compiled OTPC asm
 * blob driver) against an emulated SoC whose irreversible pieces (OTP fuse
 * array, boot policy) live in a persisted host file. Signing/provisioning
 * flows can then be rehearsed with zero risk to boards. See README.md.
 *
 * Fidelity stance (deliberate, documented in README):
 *  - Guest binaries (SPL/U-Boot/ATF/OP-TEE): unmodified vendor build.
 *  - BootROM: C in this file; real control flow (container -> verify per
 *    fuse policy -> load -> jump), container format is QIDB (ours), not
 *    the vendor's closed LDR bit-format.
 *  - DDR blob: replaced by the exact atags table the real blob leaves for
 *    SPL (arch/arm/mach-rockchip/param.c consumers), so SPL sees DRAM.
 *  - Unmodeled blocks (CRU/GRF/GIC/SFC/dw-mmc slot/...) hit a catch-all
 *    register sink that reads 0 — empirically SPL tolerates this, e.g. an
 *    empty SD slot behind the sink behaves exactly like the board's
 *    "mmc_init: -123".
 *  - OTPC: register-accurate to drivers/misc/rk3588-secure-otp.S
 *    (AUTO_CTRL/AUTO_EN/INT_ST/DOUT + W1C), one-shot-OR programming,
 *    persisted to file. See hw/misc/rockchip_otpc.c.
 *  - SHA-256 constants here were derived from cube roots of primes and
 *    cross-checked against python hashlib (see repo dev-notes); identical
 *    to the vendor host-tool table.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"
#include "hw/boards.h"
#include "cpu.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/sd/sdhci.h"
#include "hw/sd/sd.h"
#include "hw/char/serial.h"
#include "hw/misc/rockchip_otpc.h"
#include "target/arm/arm-powerctl.h"
#include "hw/intc/arm_gicv3_common.h"
#include "qapi/qmp/qlist.h"
#include "sysemu/reset.h"
#include "sysemu/blockdev.h"
#include "sysemu/block-backend.h"
#include "sysemu/sysemu.h"
#include "chardev/char.h"
#include "hw/qdev-properties.h"
#include "qapi/visitor.h"
#include "qom/object.h"

/* ------------------------------------------------------------------ */
/* register sink                                                       */
/* ------------------------------------------------------------------ */

static uint64_t sink_read(void *op, hwaddr off, unsigned sz)
{
    return 0;
}

static void sink_write(void *op, hwaddr off, uint64_t v, unsigned sz)
{
}

static void sink_irq(void *opaque, int n, int level)
{
}

static const MemoryRegionOps sink_ops = {
    .read = sink_read,
    .write = sink_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

/* ------------------------------------------------------------------ */
/* SHA-256 (derived table, hashlib-verified)                           */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t h[8];
    uint64_t lenbits;
    uint8_t buf[64];
    size_t buflen;
} Sha256;

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(Sha256 *ctx, const uint8_t *p)
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h, t1, t2;
    int i;

    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = ctx->h[0]; b = ctx->h[1]; c = ctx->h[2]; d = ctx->h[3];
    e = ctx->h[4]; f = ctx->h[5]; g = ctx->h[6]; h = ctx->h[7];
    for (i = 0; i < 64; i++) {
        uint32_t S1 = ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        t1 = h + S1 + ch + sha256_k[i] + w[i];
        uint32_t S0 = ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->h[0] += a; ctx->h[1] += b; ctx->h[2] += c; ctx->h[3] += d;
    ctx->h[4] += e; ctx->h[5] += f; ctx->h[6] += g; ctx->h[7] += h;
}

static void sha256_init(Sha256 *c)
{
    c->h[0] = 0x6a09e667; c->h[1] = 0xbb67ae85;
    c->h[2] = 0x3c6ef372; c->h[3] = 0xa54ff53a;
    c->h[4] = 0x510e527f; c->h[5] = 0x9b05688c;
    c->h[6] = 0x1f83d9ab; c->h[7] = 0x5be0cd19;
    c->lenbits = 0;
    c->buflen = 0;
}

static void sha256_update(Sha256 *c, const void *data, size_t len)
{
    const uint8_t *p = data;

    c->lenbits += (uint64_t)len * 8;
    if (c->buflen) {
        size_t need = 64 - c->buflen;
        if (len < need) {
            memcpy(c->buf + c->buflen, p, len);
            c->buflen += len;
            return;
        }
        memcpy(c->buf + c->buflen, p, need);
        sha256_block(c, c->buf);
        c->buflen = 0;
        p += need;
        len -= need;
    }
    while (len >= 64) {
        sha256_block(c, p);
        p += 64;
        len -= 64;
    }
    if (len) {
        memcpy(c->buf, p, len);
        c->buflen = len;
    }
}

static void sha256_final(Sha256 *c, uint8_t out[32])
{
    uint64_t lb = c->lenbits;
    uint8_t pad = 0x80;
    size_t rem = (119 - (size_t)(lb / 8)) % 64;
    uint8_t zeros[72] = { 0 };
    uint8_t lenbe[8];
    int i;

    sha256_update(c, &pad, 1);
    for (i = 0; i < 8; i++) {
        lenbe[i] = (uint8_t)(lb >> (56 - 8 * i));
    }
    sha256_update(c, zeros, rem);
    sha256_update(c, lenbe, 8);
    for (i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)c->h[i];
    }
}

/* ------------------------------------------------------------------ */
/* RSA-4096 verify (e = 65537), fixed-size bignum                      */
/* ------------------------------------------------------------------ */

#define BN_WORDS 64 /* 64 * 64-bit limbs = 4096 bits */

typedef struct {
    uint64_t d[BN_WORDS]; /* little-endian limbs */
} Bn;

static int bn_cmp(const Bn *a, const Bn *b)
{
    int i;

    for (i = BN_WORDS - 1; i >= 0; i--) {
        if (a->d[i] != b->d[i]) {
            return a->d[i] < b->d[i] ? -1 : 1;
        }
    }
    return 0;
}

static void bn_zero(Bn *r)
{
    memset(r->d, 0, sizeof(r->d));
}

static int bn_add(Bn *r, const Bn *a, const Bn *b)
{
    unsigned __int128 carry = 0;
    int i;

    for (i = 0; i < BN_WORDS; i++) {
        carry += (unsigned __int128)a->d[i] + b->d[i];
        r->d[i] = (uint64_t)carry;
        carry >>= 64;
    }
    return (int)carry;
}

static int bn_sub(Bn *r, const Bn *a, const Bn *b)
{
    uint64_t borrow = 0;
    int i;

    for (i = 0; i < BN_WORDS; i++) {
        uint64_t t = a->d[i] - b->d[i];
        uint64_t b1 = (a->d[i] < b->d[i]) ? 1 : 0;
        uint64_t t2 = t - borrow;
        uint64_t b2 = (t < borrow) ? 1 : 0;
        r->d[i] = t2;
        borrow = b1 | b2;
    }
    return (int)borrow;
}

static void bn_addmod(Bn *r, const Bn *a, const Bn *b, const Bn *m)
{
    int carry = bn_add(r, a, b);

    if (carry || bn_cmp(r, m) >= 0) {
        bn_sub(r, r, m);
    }
}

static void bn_mulmod(Bn *r, const Bn *a, const Bn *b, const Bn *m)
{
    Bn acc, aa;
    int bit;

    bn_zero(&acc);
    aa = *a;
    for (bit = 0; bit < BN_WORDS * 64; bit++) {
        if ((b->d[bit >> 6] >> (bit & 63)) & 1) {
            bn_addmod(&acc, &acc, &aa, m);
        }
        bn_addmod(&aa, &aa, &aa, m);
    }
    *r = acc;
}

static void bn_powmod_e65537(Bn *r, const Bn *a, const Bn *m)
{
    Bn base = *a, acc;
    uint64_t e = 65537;

    bn_zero(&acc);
    acc.d[0] = 1;
    while (e) {
        if (e & 1) {
            bn_mulmod(&acc, &acc, &base, m);
        }
        e >>= 1;
        if (e) {
            bn_mulmod(&base, &base, &base, m);
        }
    }
    *r = acc;
}

/* PKCS#1 v1.5 EMSA decode + digest compare for a 512-byte modulus */
static bool pkcs1_v15_check_sha256(const Bn *m, const uint8_t *digest)
{
    static const uint8_t di[] = {
        0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
        0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20
    };
    uint8_t em[512];
    size_t i, k;

    memset(em, 0, sizeof(em));
    for (i = 0; i < BN_WORDS; i++) {
        uint64_t limb = m->d[i];
        size_t base = sizeof(em) - 8 * i - 8; /* BE position of limb i */
        int j;
        for (j = 0; j < 8; j++) {
            em[base + j] = (uint8_t)(limb >> (56 - 8 * j));
        }
    }
    if (em[0] != 0x00 || em[1] != 0x01) {
        return false;
    }
    /* EMSA: 00 01 FF* 00 || DI(19) || digest(32) => sep at 512-1-19-32 */
    k = sizeof(em) - 1 - sizeof(di) - 32; /* position of the 0x00 separator */
    for (i = 2; i < k; i++) {
        if (em[i] != 0xff) {
            return false;
        }
    }
    if (em[k] != 0x00 || memcmp(em + k + 1, di, sizeof(di)) != 0) {
        return false;
    }
    return memcmp(em + k + 1 + sizeof(di), digest, 32) == 0;
}

/* ------------------------------------------------------------------ */
/* QIDB container                                                      */
/* ------------------------------------------------------------------ */
/*
 * Layout (all integers big-endian):
 *   0x00 'QIDB' | version u32 = 1 | entry_count u32 | flags u32
 *   entries[24B]: load_addr u32 | size u32 | rsv u32 | name[12]
 *   pub_len u32 = 516 | sig_len u32 = 512
 *   n[512] | e[4] | sig[512]
 *   payloads concatenated (entry order)
 * Signature input: whole file with the sig[512] field zeroed.
 * Public-key fingerprint (QIDB spec; mirrors RK N/E/C word widths from
 * CONFIG_RSA_N_SIZE=0x200 / RSA_E_SIZE=0x10 / RSA_C_SIZE=0x20, e stored
 * right-justified, c all-zero because QIDB carries no CRT factor):
 *   SHA256( n[512] || e[16] || c[32] )   compared to OTP words 0x270..7
 * Fuse gate: OTP byte 0x20 (word idx 8 low byte) == 0xff -> signed-only.
 */

#define QIDB_MAGIC     0x51494442u /* 'QIDB' */
#define QIDB_FLAG_SIGNED 0x1u
#define QIDB_N_OFF(t)  ((t) + 8)          /* after pub_len/sig_len words */
#define QIDB_FIXED     (8 + 512 + 4 + 512) /* pub_len..sig = 1028 bytes */

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

/*
 * Returns entry0 load_addr on success, -1 + reason on refusal.
 * Also writes a 128-byte digest info (unused for now) — keep lean.
 */
static int64_t qidb_load_and_verify(uint8_t *img, size_t len,
                                const uint32_t *otp_words,
                                bool fuse_enabled,
                                char *reason, size_t rlen)
{
    uint32_t ver, ec, flags, pub_len, sig_len, i;
    size_t table_end, puboff, payload;
    Bn n, sig, rec;

    if (len < 16 || be32(img) != QIDB_MAGIC) {
        snprintf(reason, rlen, "bad QIDB magic");
        return -1;
    }
    ver = be32(img + 4);
    ec = be32(img + 8);
    flags = be32(img + 12);
    if (ver != 1) {
        snprintf(reason, rlen, "QIDB version %u unsupported", ver);
        return -1;
    }
    if (ec > 64) {
        snprintf(reason, rlen, "entry_count insane");
        return -1;
    }
    table_end = 16 + (size_t)ec * 24;
    if (len < table_end + QIDB_FIXED) {
        snprintf(reason, rlen, "QIDB truncated (hdr)");
        return -1;
    }
    pub_len = be32(img + table_end);
    sig_len = be32(img + table_end + 4);
    puboff = table_end + 8;
    if (pub_len != 516 || sig_len != 512) {
        snprintf(reason, rlen, "QIDB pub/sig lengths unexpected");
        return -1;
    }
    payload = puboff + 512 + 4 + 512;

    if (fuse_enabled) {
        if (!(flags & QIDB_FLAG_SIGNED)) {
            snprintf(reason, rlen, "fuse enabled: unsigned QIDB rejected");
            return -1;
        }
        /* 1) public key fingerprint vs fuse (byte 0x9C0, LE-in-word bytes) */
        {
            Sha256 c;
            uint8_t dig[32], buf[512 + 16 + 32];
            memset(buf, 0, sizeof(buf));
            memcpy(buf, img + puboff, 512);
            /* e right-justified in 16-byte slot */
            memcpy(buf + 512 + 12, img + puboff + 512, 4);
            /* c = 32 zero bytes already */
            sha256_init(&c);
            sha256_update(&c, buf, sizeof(buf));
            sha256_final(&c, dig);
            for (i = 0; i < 8; i++) {
                uint32_t fw = otp_words[0x270 + i];
                uint8_t fwb[4];
                fwb[0] = (uint8_t)fw;
                fwb[1] = (uint8_t)(fw >> 8);
                fwb[2] = (uint8_t)(fw >> 16);
                fwb[3] = (uint8_t)(fw >> 24);
                if (memcmp(dig + i * 4, fwb, 4) != 0) {
                    snprintf(reason, rlen,
                             "pubkey fingerprint != fuse OTP_RSA_HASH");
                    return -1;
                }
            }
        }
        /* 2) RSA-PKCS1.5 verify over sig with sig field zeroed */
        bn_zero(&n);
        bn_zero(&sig);
        for (i = 0; i < 512; i++) {
            int lim = (511 - i) >> 3;
            int sh = ((511 - i) & 7) * 8;
            n.d[lim] |= (uint64_t)img[puboff + i] << sh;
            sig.d[lim] |= (uint64_t)img[puboff + 516 + i] << sh;
        }
        {
            uint8_t *copy = g_memdup2(img, len);
            Sha256 c;
            uint8_t dig[32];
            memset(copy + puboff + 516, 0, 512);
            sha256_init(&c);
            sha256_update(&c, copy, len);
            sha256_final(&c, dig);
            g_free(copy);
            bn_powmod_e65537(&rec, &sig, &n);
            if (!pkcs1_v15_check_sha256(&rec, dig)) {
                snprintf(reason, rlen, "RSA signature verification failed");
                return -1;
            }
        }
    }

    /* load payloads */
    for (i = 0; i < ec; i++) {
        const uint8_t *ent = img + 16 + (size_t)i * 24;
        uint32_t la = be32(ent), sz = be32(ent + 4);
        if (payload + sz > len) {
            snprintf(reason, rlen, "entry %u out of range", i);
            return -1;
        }
        address_space_write(&address_space_memory, la, MEMTXATTRS_UNSPECIFIED,
                            img + payload, sz);
        payload += sz;
    }
    return (int64_t)be32(img + 16); /* entry0 load_addr */
}

/* ------------------------------------------------------------------ */
/* atags (exactly what the real ddr blob leaves; consumers in param.c) */
/* ------------------------------------------------------------------ */

#define ATAGS_BASE   0x1fe000 /* ATAGS_PHYS_BASE = SDRAM_BASE + (SZ_2M - ATAGS_SIZE);
 * the vendor parameter.txt "ATAG: 0x00200800" and rk_atags.h agree on this
 * reserved window just below the U-Boot proper TEXT_BASE. */
#define ATAG_CORE_M  0x54410001u
#define ATAG_SERIAL  0x54410050u
#define ATAG_BOOTDEV 0x54410051u
#define ATAG_DDR_MEM 0x54410052u
#define ATAG_TOS_MEM 0x54410053u
#define ATAG_ATF_MEM 0x54410055u
#define BOOT_TYPE_EMMC 2   /* (1 << 1) per rk_atags.h */

typedef struct QEMU_PACKED {
    uint32_t size;  /* words, header included */
    uint32_t magic;
} TagHdr;

typedef struct QEMU_PACKED {
    uint32_t flags, pagesize, rootdev;
} TagCore;

typedef struct QEMU_PACKED {
    uint32_t version, enable;
    uint64_t addr;
    uint32_t baudrate, m_mode, id;
    uint32_t reserved[2];
    uint32_t hash;
} TagSerial;

typedef struct QEMU_PACKED {
    uint32_t version, devtype, devnum, mode, sdupdate;
    uint32_t reserved[6];
    uint32_t hash;
} TagBootdev;

typedef struct QEMU_PACKED {
    uint32_t count, version;
    uint64_t bank[20];
    uint32_t flags;
    uint32_t data[2];
    uint32_t hash;
} TagDdrMem;

/* tag_atf_mem / tag_tos_mem per rk_atags.h; the real BROM emits both, and
 * U-Boot proper's board_bidram_reserve() consumes them instead of the
 * legacy zero-filled ddr-param sniffing, which leaves lmb reserved.cnt=0
 * and zeroes every bi_dram bank ("DRAM: 0 Bytes" -> sysmem -12). */
typedef struct QEMU_PACKED {
    uint32_t version;
    uint64_t phy_addr;
    uint32_t size;
    uint32_t flags;
    uint32_t reserved[2];
    uint32_t hash;
} TagAtfMem;

typedef struct QEMU_PACKED {
    uint32_t version;
    struct QEMU_PACKED {
        char name[8];
        uint64_t phy_addr;
        uint32_t size;
        uint32_t flags;
    } tee_mem, drm_mem;
    uint64_t reserved[7];
    uint32_t reserved1;
    uint32_t hash;
} TagTosMem;

static size_t put_tag(uint8_t *tbl, size_t pos, uint32_t magic,
                      const void *payload, size_t pb)
{
    TagHdr h = { (uint32_t)((pb + 8) / 4), magic };

    assert((pb % 4) == 0);
    memcpy(tbl + pos, &h, sizeof(h));
    memcpy(tbl + pos + 8, payload, pb);
    return pos + 8 + pb;
}

static void fabricate_atags(hwaddr ram_size)
{
    static uint8_t tbl[2048];
    size_t pos = 0;
    TagCore core = { 1, 4096, 0 };
    TagSerial serial = { 0 };
    TagBootdev bootdev = { 0 };
    TagDdrMem ddr = { 0 };
    TagAtfMem atf = { 0 };
    TagTosMem tos = { 0 };
    TagHdr end = { 0, 0 };

    memset(tbl, 0, sizeof(tbl));
    serial.enable = 1;
    serial.addr = 0xfeb50000ULL;
    serial.baudrate = 1500000;
    serial.id = 2;
    bootdev.devtype = BOOT_TYPE_EMMC;
    bootdev.devnum = 0;
    ddr.count = 1;
    ddr.bank[0] = 0;
    ddr.bank[1] = ram_size;
    /* bl31 lives at 0x40000 (atf-1..atf-3 span 0x40000..0x6c000 plus the
     * 0xff100000 warmboot slot, but param_parse_atf_mem enforces the
     * 0-1MB sanity window, so keep the tag inside it, like real BROM). */
    atf.phy_addr = 0x40000;
    atf.size = 0x60000;
    memcpy(tos.tee_mem.name, "optee", 6);
    tos.tee_mem.phy_addr = 0x08400000;   /* optee load address in the FIT */
    tos.tee_mem.size = 0x1000000;        /* 16 MiB, typical tee-ram carve */
    tos.tee_mem.flags = 1;               /* param_parse_optee_mem() requires 1 */

    pos = put_tag(tbl, pos, ATAG_CORE_M, &core, sizeof(core));
    pos = put_tag(tbl, pos, ATAG_DDR_MEM, &ddr, sizeof(ddr));
    pos = put_tag(tbl, pos, ATAG_ATF_MEM, &atf, sizeof(atf));
    pos = put_tag(tbl, pos, ATAG_TOS_MEM, &tos, sizeof(tos));
    pos = put_tag(tbl, pos, ATAG_SERIAL, &serial, sizeof(serial));
    pos = put_tag(tbl, pos, ATAG_BOOTDEV, &bootdev, sizeof(bootdev));
    memcpy(tbl + pos, &end, sizeof(end));
    pos += sizeof(end);

    address_space_write(&address_space_memory, ATAGS_BASE, MEMTXATTRS_UNSPECIFIED,
                        tbl, pos);
}

/* ------------------------------------------------------------------ */
/* machine                                                             */
/* ------------------------------------------------------------------ */

typedef struct RK3588RehMachineState {
    MachineState parent_obj;
    MemoryRegion *sink_mr;
    char *bootrom_idb;   /* host path: QIDB container */
    char *otp_file;      /* host path: persisted fuse array */
    char *rpmb_file;     /* host path: persisted eMMC RPMB state */
    /* The fuse array is owned by the rk3588-otpc device (one device, two
     * apertures, one array).  The BootROM gate reads the same storage the
     * SPL burn path and the kernel nvmem view use. */
    uint32_t *otp_words;
    bool fuse_enabled;
    bool bl31_param_slot;  /* vendor-SPL <-> BL31 .bss stash handshake (see reset fn) */
    ARMCPU *cpus[8];
    int ncpus;
    uint64_t bl31_warmboot; /* PSCI wake entry VA (0 = disabled); source
                             * tf-a 2.13 build: platform_cpu_warmboot is
                             * 0x50000 (nm bl31.elf) */
} RK3588RehMachineState;

DECLARE_INSTANCE_CHECKER(RK3588RehMachineState, RK3588_REH_MACHINE,
                         MACHINE_TYPE_NAME("rk3588-reh"))

static void rk3588_reh_bootrom_reset(void *opaque)
{
    RK3588RehMachineState *m = opaque;
    MachineState *ms = MACHINE(m);
    char reason[160] = "no container (bare blob mode)";
    int64_t entry_pc = -1;

    /* the otpc device loaded the persisted fuse array at reset; read the
     * shared storage (no private copy -> same-boot burns are visible) */
    m->fuse_enabled = (m->otp_words[8] & 0xff) == 0xff;
    fabricate_atags(ms->ram_size);

    /*
     * Vendor-SPL <-> downstream-BL31 binary handshake (verified 2026-12-28:
     * with this in place the FULL source chain SPL -> BL31 2.13 -> OP-TEE
     * 4.10 ("optee api revision: 2.0") -> U-Boot proper main_loop boots in
     * QEMU).
     * The RK3588 downstream BL31 fork depends on: rockchip_cpu_reset_early
     * (runs BEFORE bl31's own zeromem) reads {params,fdt,aux0,aux1} from
     * bl31 .bss slot 0xc84e8 (survives SPL reloads; vendor SPL pre-fills it) when its .data flag (0x6110c, init 1 in
     * atf-2 segment) is set and CRU/PMU 0xfd587010 bit4 is 0.  The vendor
     * MiniLoader SPL embeds those pointers there; our source SPL does not.
     * The values mirror bl31_entry's own staging: params buffer @0x3fe0010
     * (SPL bss hole), fdt @0x34d3e8 (FIT fdt load addr in our emmc layout),
     * x2=x3=0x180 (memset size).  Proper fix belongs in the uboot component
     * (a patch making spl_atf.c pre-fill the slot); until then the machine
     * carries the protocol on its face, gated by bl31-param-slot=on.
     */
    {
        struct { __le64 v[4]; } __attribute__((packed)) buf;
        if (!m->bl31_param_slot) {
            goto slot_done;
        }
        buf.v[0] = cpu_to_le64(0x3fe0010ULL);
        buf.v[1] = cpu_to_le64(0x34d3e8ULL);
        buf.v[2] = cpu_to_le64(0x180ULL);
        buf.v[3] = cpu_to_le64(0x180ULL);
        address_space_write(&address_space_memory, 0x000c84e8ULL,
                            MEMTXATTRS_UNSPECIFIED, &buf, sizeof(buf));
        /*
         * Same protocol one level down: the vendor MiniLoader/idb glue
         * pre-fills the SPL's own .bss stash slot {params, fit_hdr_ptr,
         * flags, fit_addr} before jumping into SPL (relocate-code reads it
         * back; the SPL image links this slot at .bss +0x34a48 => PA
         * 0x444e8 for the SPL_FIT_SIGNATURE scratch build).  Without it
         * SPL's relocate path dereferences the 0x80000002241102 poison.
         */
        buf.v[0] = cpu_to_le64(0x3fe0010ULL);
        buf.v[1] = cpu_to_le64(0ULL);
        buf.v[2] = cpu_to_le64(0ULL);
        buf.v[3] = cpu_to_le64(0x80000000ULL);
        if (getenv("REH_SPL_SLOT")) {
            address_space_write(&address_space_memory,
                strtoull(getenv("REH_SPL_SLOT"), NULL, 0),
                MEMTXATTRS_UNSPECIFIED, &buf, sizeof(buf));
        }
slot_done:
        ;
    }


    if (m->bootrom_idb) {
        char *buf = NULL;
        gsize len = 0;
        if (g_file_get_contents(m->bootrom_idb, &buf, &len, NULL)) {
            entry_pc = qidb_load_and_verify((uint8_t *)buf, len,
                                            m->otp_words,
                                            m->fuse_enabled,
                                            reason, sizeof(reason));
            g_free(buf);
        } else {
            snprintf(reason, sizeof(reason), "cannot read %s",
                     m->bootrom_idb);
        }
    } else {
        entry_pc = 0xff001000; /* assume blob pre-loaded at SRAM entry */
    }

    if (entry_pc < 0) {
        uint32_t spin = cpu_to_le32(0x14000000); /* b . */
        error_report("rk3588-reh bootrom: REFUSED loader (%s)", reason);
        address_space_write(&address_space_memory, 0x0, MEMTXATTRS_UNSPECIFIED,
                            &spin, sizeof(spin));
        return;
    }
    /*
     * BootROM must hand SPL a live SP: the first C call (save_boot_params)
     * pushes before SPL sets up its own stack. The vendor SPL links and
     * loads at address 0 (CONFIG_SPL_TEXT_BASE==0 — base==load keeps the
     * absolute .data pointers valid), so its first instruction word IS
     * the reset vector. We rewrite that word (originally a plain `b`)
     * to jump into a trampoline planted in the SPL's own reserved stack
     * hole (link-map PT_LOAD vaddr 0x3fe0000 filesz 0), set SP there,
     * and re-enter the original branch chain at +4.
     */
    if (entry_pc == 0) {
        const hwaddr tramp = 0x03fe0000ULL;
        const hwaddr sp_at = tramp + 0x900;   /* inside the 0xa00 hole */
        uint32_t words[5];
        uint32_t patch0;

        words[0] = cpu_to_le32(0xD2800001u | (((sp_at) & 0xffffu) << 5));
        words[1] = cpu_to_le32(0xF2A00001u | ((((sp_at) >> 16) & 0xffffu) << 5));
        words[2] = cpu_to_le32(0x9100003Fu); /* add sp, x1, #0 */
        /* b back to original chain at 0x4 from tramp+0xc */
        words[3] = cpu_to_le32(0x14000000u |
                               (((4 - (tramp + 12)) >> 2) & 0x03ffffffu));
        words[4] = cpu_to_le32(0x14000000u); /* b . (unreachable guard) */
        address_space_write(&address_space_memory, tramp,
                            MEMTXATTRS_UNSPECIFIED, words, 5 * sizeof(uint32_t));
        /* Rewrite the reset vector (vendor SPL word0 is `b +4`; the
         * adjacent boot-param literals at 0x18-0x24 are untouched).
         * If it ever is not a branch, refuse rather than corrupt. */
        {
            uint32_t w0 = 0;
            address_space_rw(&address_space_memory, 0,
                             MEMTXATTRS_UNSPECIFIED, (uint8_t *)&w0,
                             sizeof(w0), false);
            w0 = le32_to_cpu(w0);
            if ((w0 & 0xfc000000u) == 0x14000000u) {
                patch0 = cpu_to_le32(0x14000000u |
                                     (((tramp - 0) >> 2) & 0x03ffffffu));
                address_space_write(&address_space_memory, 0,
                                    MEMTXATTRS_UNSPECIFIED, &patch0,
                                    sizeof(patch0));
            } else {
                error_report("rk3588-reh bootrom: reset word0=0x%08x is not"
                             " a b-insn; leaving image untouched", w0);
            }
        }
    } else {
        uint32_t code[8];
        int n = 0;
        uint32_t pc = (uint32_t)entry_pc;
        uint32_t sp = 0x03fe0000u;

#define EMIT_ADR(reg, val)                                        \
        do {                                                      \
            code[n++] = cpu_to_le32(0xD2800000u |                 \
                                    (((val) & 0xffffu) << 5) |    \
                                    (reg));                       \
            if (((val) >> 16) & 0xffffu) {                        \
                code[n++] = cpu_to_le32(0xF2A00000u |             \
                                        ((((val) >> 16) &         \
                                          0xffffu) << 5) | (reg));\
            }                                                     \
        } while (0)

        EMIT_ADR(0, pc);
        EMIT_ADR(1, sp);
        code[n++] = cpu_to_le32(0x9100003Fu); /* add sp, x1, #0 */
        code[n++] = cpu_to_le32(0xD61F0000u); /* br x0 */
        code[n++] = cpu_to_le32(0x14000000u); /* b . */
#undef EMIT_ADR
        address_space_write(&address_space_memory, 0, MEMTXATTRS_UNSPECIFIED,
                            code, n * sizeof(code[0]));
    }
    error_report("rk3588-reh bootrom: entry=0x%x fuse_enable=%d",
                 (unsigned)entry_pc, (int)m->fuse_enabled);
}

/*
 * CRU pseudo-device: the SPL clk driver (drivers/clk/rockchip/clk_pll.c,
 * rockchip_pll_set_rate) ends PLL programming with an UNBOUNDED wait:
 *   readl(base + con_offset + 0x18) & RK3588_PLLCON6_LOCK_STATUS (BIT(15))
 * Silicon reports lock right after power-up; a zero sink deadlocks SPL.
 * Model only PLL status words (offsets resolved from the placid table in
 * drivers/clk/rockchip/clk_rk3588.c via asm/arch-rockchip/cru_rk3588.h
 * sub-block bases: B0 0x50000, B1 0x52020, L 0x58040, V0 0x160,
 * AU 0x180, C 0x1A0, G 0x1C0, N 0x1E0, P 0x8200); rest is RAZ/WI.
 */
/*
 * Stateful upgrade (M3b, 2026-12-29): OP-TEE's rk_trng.c gates the TRNG
 * through the CRU clock chain (enable -> poll "status mirror" at
 * enable+0x400). Silicon reports a gate's status bit after programming
 * it; plain RAZ made the clock enable time out, so the version register
 * was never even read ("wrong trng version, actual = 00000000" with no
 * sink hit). Keep written CRU words, mirror gate status reads from the
 * matching enable word, and keep the PLL lock special-cases.
 */
static uint32_t *cru_state;        /* window 0xfd7c0000, 0x5c000 bytes */
static bool cru_state_ready;

static uint32_t cru_get(hwaddr off)
{
    if (!cru_state_ready) {
        cru_state = g_new0(uint32_t, 0x5c000 / 4);
        cru_state_ready = true;
    }
    return (off < 0x5c000) ? cru_state[off / 4] : 0;
}

static uint64_t cru_read(void *op, hwaddr off, unsigned sz)
{
    static int trace_budget = 60;
    uint64_t trace_val;
    static const hwaddr cons[] = {
        0x50000, 0x52020, 0x58040,
        0x160, 0x180, 0x1a0, 0x1c0, 0x1e0,
        0x8200,
    };
    size_t i;

    for (i = 0; i < ARRAY_SIZE(cons); i++) {
        if (off == cons[i] + 0x18) {
            trace_val = 0x00008000; /* bit15: PLL locked */
            goto traced;
        }
    }
    /* gate status mirror: driver enabled at E, polls E+0x400 */
    if (off >= 0x400 && off < 0x400 + 0x54000 && (off & 3) == 0) {
        uint32_t en = cru_get(off - 0x400);
        uint32_t self = cru_get(off);
        trace_val = (uint64_t)(self | en);
        goto traced;
    }
    trace_val = (off < 0x5c000 && (off & 3) == 0) ? cru_get(off) : 0;
traced:
    if (trace_budget > 0 && getenv("REH_CRU_TRACE")) {
        trace_budget--;
        error_report("cru-read  off %05x -> %08x", (uint32_t)off,
                     (uint32_t)trace_val);
    }
    return trace_val;
}

static void cru_write(void *op, hwaddr off, uint64_t v, unsigned sz)
{
    if (getenv("REH_CRU_TRACE")) {
        error_report("cru-write off %05x <- %08x", (uint32_t)off, (uint32_t)v);
    }
    if (off < 0x5c000 && (off & 3) == 0) {
        (void)cru_get(0); /* ensure allocation */
        cru_state[off / 4] = (uint32_t)v;
    }
}

/*
 * RK TRNG_V1 pseudo-device at 0xfe378000 (vendor OP-TEE
 * core/drivers/rockchip/rk_trng.c; board fdt node rng@fe378000,
 * compatible "rockchip,trngv1"). Contract mirrored from
 * drivers/rng/rockchip_rng.c (u-boot twin driver):
 *   0x00 CTRL   write 1 (RAND) starts one draw; read 0 (no busy)
 *   0x08 MODE   kept
 *   0x10 IE     kept
 *   0x14 ISTAT  bit0 RAND_RDY sticky after a draw, W1C
 *   0x20 RAND0..RAND7   entropy words, reseeded on every CTRL kick
 *   0xF0 VERSION 0x000046BC
 * Entropy comes from QEMU's host entropy source; this models the device
 * for rehearsal guests only (no real-hardware fuse/rng paths involved).
 */
typedef struct {
    uint32_t rand[8];
    uint32_t istat;
    uint32_t mode, ie, auto_rqsts;
} RehTrng;

/*
 * RK SARADC (v2 generation, 0xfec10000 on rk3588) minimal conversion stub.  The
 * only consumer on this machine is drivers/adc/rockchip-saradc-v2.c via
 * rockchip_dnl_key_pressed() in U-Boot proper: it programs the channel,
 * waits a fixed 100us (no status polling) and reads data0..data15 at
 * offsets 0x120..0x15c.  A floating input reads full-scale (0xFFF) on
 * real silicon; the catch-all sink returned 0, which lands inside the
 * driver's KEY_DOWN window (0..30) and gave every chain a phantom
 * "download key pressed" -> recovery boot mode.  Data registers read
 * 0xFFF, everything else 0; writes are dropped.
 */
/*
 * PMU + SYSGRF power-status stubs (C-item, 2026-12-30; wake hook 2026-12-31).
 *
 * Both the repo tf-a 2.13 (plat/rockchip/rk3588/drivers/pmu/pmu.c
 * rockchip_nonboot_cpus_off) and the board BL31 blob run a nonboot-CPU
 * power-down handshake at BL31 entry:
 *   poll (SYSGRF 0xfd58c000 + 0x38c) & SYS_GRF_BIG_CPUS_WFE(0xf0) == 0xf0
 *   ... SRAM mailbox + sev() ...
 *   poll (PMU_BASE 0xfd8d0000 + PMU2_CLUSTER_ST 0x8080)
 *        & CLUSTER_STS_NONBOOT_CPUS_DWN(0xfe) == 0xfe
 * With both windows behind the catch-all sink the polls time out and BL31
 * prints "nonboot cpus status(0) error!" on every chain.  Nonboot cores
 * are genuinely powered-off (start-powered-off), exactly the end state
 * the handshake drives toward, so the two status words auto-assert.
 *
 * PSCI/SMP wake (C-2): tf-a cpus_power_domain_on() writes
 * PMU2_CPU_AUTO_PWR_CON(i) = PMU_BASE+0x8010+i*4 in set/clear-mask form;
 * the power-on tell is bit3 (core_pm_sft_wakeup_en) set in BOTH the mask
 * (upper half) and value (lower half): (v & 0x00080008) == 0x00080008.
 * Power-off (mask 0x3) and on_finish (clear-only 0xf) writes never set
 * bit3 in the value half, so they cannot fire a wake.  On a real wake we
 * call arm_set_cpu_on() (target/arm/arm-powerctl.c -- the same API the
 * virt machine's PSCI device uses) starting the hart at EL3 on the
 * bl31-warmboot property address: platform_cpu_warmboot in the rk fork
 * reads cpuson_flags/.entry_point and, with no pending PSCI state, parks
 * the hart in its WFE loop (TCG treats WFE as nop, a parked hart is
 * harmless).  bl31-warmboot=0 (default) disables the hook: zero behavior
 * change for existing rehearsal chains.
 */
typedef struct RehPgrfTag {
    struct RK3588RehMachineState *m;
    int which; /* 0 = sysgrf, 1 = pmu */
} RehPgrfTag;

/*
 * The PMU aperture also hosts the power-controller at fd8d8000 (dts
 * power-management@fd8d8000, 28 power-domain@ children): the 5.10
 * rockchip-pmu genpd driver reads per-domain chain/status words at
 * probe time.  Reads default to all-ones (domains report powered-up,
 * so the framework performs no power transitions and never hits its
 * poll-timeout paths on unmodeled hardware); writes are stored with
 * real set/clear-mask (wmask) semantics so later reads echo them.
 */
static GHashTable *pmu_state; /* hwaddr -> guint64 (device-wide) */

static uint64_t reh_pgrf_stub_read(void *op, hwaddr off, unsigned sz)
{
    RehPgrfTag *t = op;
    gpointer v;

    if (t->which == 0 && off == 0x38c) {
        return 0xff; /* all cpus WFE state asserted */
    }
    if (t->which == 1) {
        if (off == 0x8080) {
            return 0xFE; /* nonboot cpus reported down */
        }
        /* PMU2_CPU_AUTO_PWR_CON(n) @ 0x8010+4n are write-only on the
         * silicon: U-Boot's 'md' readback and pscidemo expect 0. */
        if (off >= 0x8010 && off <= 0x802c) {
            return 0;
        }
        if (pmu_state &&
            (v = g_hash_table_lookup(pmu_state, GUINT_TO_POINTER(off)))) {
            return GPOINTER_TO_UINT(v);
        }
        return 0xFFFFFFFFu;
    }
    return 0;
}

static void reh_pgrf_stub_write(void *op, hwaddr off, uint64_t v, unsigned sz)
{
    RehPgrfTag *t = op;
    RK3588RehMachineState *m = t->m;
    int core;

    if (t->which != 1 || sz != 4) {
        return;
    }

    /* wmask store for every other PMU register (set/clear halves) */
    if (pmu_state) {
        uint32_t v32 = (uint32_t)v;
        uint32_t clr = (v32 >> 16) & 0xFFFF;
        uint32_t set = v32 & 0xFFFF;
        uint32_t cur = 0xFFFFFFFFu;
        gpointer prev = g_hash_table_lookup(pmu_state,
                                            GUINT_TO_POINTER(off));
        if (prev) {
            cur = GPOINTER_TO_UINT(prev);
        }
        cur = (cur & ~(clr << 16 | clr)) | (set << 16 | set);
        /* bits above the low 16 field pair keep plain-OR semantics */
        cur |= v32 & 0xFFFF0000u & ~(clr << 16);
        g_hash_table_insert(pmu_state, GUINT_TO_POINTER(off),
                            GUINT_TO_POINTER(cur));
    }
    if (m->bl31_warmboot == 0 || (m->bl31_warmboot & 3)) {
        return;
    }
    if (off < 0x8010 || off > 0x802c) {
        return;
    }
    if ((v & 0x00080008ULL) != 0x00080008ULL) {
        return; /* not a software-wakeup set-write */
    }
    core = (int)((off - 0x8010) >> 2);
    if (core < 0 || core >= m->ncpus) {
        return;
    }
    (void)arm_set_cpu_on(m->cpus[core]->mp_affinity, m->bl31_warmboot,
                         0, 3, true);
}

static const MemoryRegionOps reh_pgrf_stub_ops = {
    .read = reh_pgrf_stub_read,
    .write = reh_pgrf_stub_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t saradc_read(void *op, hwaddr off, unsigned sz)
{
    if (off >= 0x120 && off <= 0x15c) {
        return 0xFFF;
    }
    return 0;
}

static void saradc_write(void *op, hwaddr off, uint64_t v, unsigned sz)
{
}

static const MemoryRegionOps saradc_ops = {
    .read = saradc_read,
    .write = saradc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t trng_read(void *op, hwaddr off, unsigned sz)
{
    RehTrng *t = op;

    switch (off) {
    case 0x14:
        return t->istat;
    case 0x10:
        return t->ie;
    case 0x08:
        return t->mode;
    case 0x60:
        return t->auto_rqsts;
    case 0xf0:
        return 0x000046BC;  /* TRNG_v1_VERSION_CODE */
    case 0x00:
        return 0;           /* not busy */
    default:
        if (off >= 0x20 && off < 0x40) {
            return t->rand[(off - 0x20) / 4];
        }
        return 0;
    }
}

static void trng_write(void *op, hwaddr off, uint64_t v, unsigned sz)
{
    RehTrng *t = op;

    switch (off) {
    case 0x00:
        if (v & 1) {        /* CTRL_RAND: one draw */
            {
                uint32_t i;
                for (i = 0; i < 8; i++) {
                    t->rand[i] = (uint32_t)g_random_int();
                }
            }
            t->istat |= 1;  /* RAND_RDY */
        }
        break;
    case 0x14:
        t->istat &= ~(uint32_t)v; /* W1C */
        break;
    case 0x10:
        t->ie = (uint32_t)v;
        break;
    case 0x08:
        t->mode = (uint32_t)v;
        break;
    case 0x60:
        t->auto_rqsts = (uint32_t)v;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps trng_ops = {
    .read = trng_read,
    .write = trng_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps cru_ops = {
    .read = cru_read,
    .write = cru_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * DW APB UART extension shim.
 * The SPL DM driver (drivers/serial/ns16550.c, ns16550_serial_putc)
 * polls DesignWare private USR (byte offset 0x7c): bit1 = TX FIFO not
 * full (putc spins until set), bit2 = TX FIFO empty (flush waits).
 * QEMU's 16550 model only spans offsets 0x00-0x1c with reg-shift 2, so
 * 0x7c would fall into the catch-all sink (reads 0) and putc would hang
 * forever. Shim the 0x20-0xff remainder of the DW block: USR reports
 * idle FIFO (busy=0, not-full=1, empty=1 -> 0x6); rest RAZ/WI.
 */
static uint64_t dwuart_read(void *op, hwaddr off, unsigned sz)
{
    if (off == 0x7c - 0x20) {
        return 0x6;
    }
    return 0;
}

static void dwuart_write(void *op, hwaddr off, uint64_t v, unsigned sz)
{
}

static const MemoryRegionOps dwuart_ops = {
    .read = dwuart_read,
    .write = dwuart_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* machine-local handle for the GICv3 instance (set during init) so the
 * sdhci wiring below can reach its SPI inputs */
static DeviceState *m_gicdev;

static void rk3588_reh_init(MachineState *ms)
{
    RK3588RehMachineState *m = RK3588_REH_MACHINE(ms);

    /* default: carry the vendor-SPL param-stash handshake (see reset fn) */
    m->bl31_param_slot = true;
    pmu_state = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                             NULL, NULL);
    DeviceState *sdhci, *card, *otpc;
    Object *cpuobj;
    DriveInfo *dinfo;
    qemu_irq irq_sink;
    int i;

    /* DDR at 0x0 (real RK map). Prefer the common memdev-backed ram when
     * the generic layer created it; otherwise allocate here. */
    {
        MemoryRegion *ddr = ms->ram;
        if (!ddr) {
            ddr = g_new(MemoryRegion, 1);
            memory_region_init_ram(ddr, OBJECT(ms), "rk-ddr",
                                   ms->ram_size, &error_fatal);
        }
        memory_region_add_subregion(get_system_memory(), 0, ddr);
    }

    /* catch-all sink: lowest priority so real RAM above 2 GiB (with -m 2688)
     * and all modelled devices win; sink only answers holes.  (Equal-prio
     * add at 0x80000000 used to shadow ram 0x80000000-0xa7ffffff, which
     * silently ate writes to U-Boot's bd/sysmem at 0xa39ffxxx -> DRAM: 0,
     * lmb alloc -12.) */
    m->sink_mr = g_new(MemoryRegion, 1);
    memory_region_init_io(m->sink_mr, OBJECT(ms), &sink_ops, m,
                          "rk-catchall-sink", 0x100000000ULL - 0x80000000ULL);
    memory_region_add_subregion_overlap(get_system_memory(), 0x80000000ULL,
                                        m->sink_mr, -1);

    /* 64-bit companion: vendor dtb reg cells live above 4 GiB
     * (e.g. PCIe DBI at 0x2_40c00000); without coverage QEMU answers
     * unassigned-memory as a bus fault -> synchronous external abort
     * in rk-pcie probe (lin7 regression). Covers 4 GiB..2^48 (pa-bits).
     */
    {
        MemoryRegion *sink64 = g_new(MemoryRegion, 1);
        memory_region_init_io(sink64, OBJECT(ms), &sink_ops, m,
                              "rk-catchall-sink64",
                              (1ULL << 48) - 0x100000000ULL);
        memory_region_add_subregion_overlap(get_system_memory(), 0x100000000ULL,
                                            sink64, -1);
    }

    /* CRU @ fd7c0000: PLL lock semantics (see comment above) */
    {
        MemoryRegion *cru = g_new(MemoryRegion, 1);
        memory_region_init_io(cru, OBJECT(m), &cru_ops, NULL,
                              "rk3588-cru", 0x5c000);
        memory_region_add_subregion(get_system_memory(), 0xfd7c0000ULL,
                                    cru);
    }
    /* RK TRNG_V1 at 0xfe378000 (priority above the catch-all sink) */
    {
        static RehTrng reh_trng;
        MemoryRegion *trng = g_new(MemoryRegion, 1);
        memory_region_init_io(trng, OBJECT(m), &trng_ops, &reh_trng,
                              "rk3588-trngv1", 0x1000);
        memory_region_add_subregion_overlap(get_system_memory(), 0xfe378000ULL,
                                            trng, 1);
    }
    /* RK SARADC at 0xfe110000 (see note above the ops) */
    {
        MemoryRegion *saradc = g_new(MemoryRegion, 1);
        memory_region_init_io(saradc, OBJECT(m), &saradc_ops, NULL,
                              "rk3588-saradc", 0x1000);
        memory_region_add_subregion_overlap(get_system_memory(),
                                            0xfec10000ULL, saradc, 1);
    }
    /* PMU aperture + SYSGRF power-status stubs (see ops note) */
    {
        MemoryRegion *sysgrf = g_new(MemoryRegion, 1);
        MemoryRegion *pmu = g_new(MemoryRegion, 1);
        RehPgrfTag *t0 = g_new0(RehPgrfTag, 1);
        RehPgrfTag *t1 = g_new0(RehPgrfTag, 1);

        t0->m = m; t0->which = 0;
        t1->m = m; t1->which = 1;
        memory_region_init_io(sysgrf, OBJECT(m), &reh_pgrf_stub_ops,
                              t0, "rk3588-sysgrf-stub",
                              0x1000);
        memory_region_add_subregion_overlap(get_system_memory(),
                                            0xfd58c000ULL, sysgrf, 1);
        memory_region_init_io(pmu, OBJECT(m), &reh_pgrf_stub_ops,
                              t1, "rk3588-pmu-stub",
                              0x20000);
        memory_region_add_subregion_overlap(get_system_memory(),
                                            0xfd8d0000ULL, pmu, 1);
    }

    /* OTPC: ONE device, TWO apertures on the same fuse array.
     *  region 0 @0xfe3a0000 = secure OTP_S window (v2017 SPL / BootROM
     *                          burn path, words 0x000..0x3FF);
     *  region 1 @0xfecc0000 = non-secure OTP_NS window (5.10 kernel
     *                          nvmem rockchip-otp driver, words
     *                          0x300..0x3FF only; secure words read 0 and
     *                          cannot be programmed from NS).
     * A single object means a fuse burned by the SPL through fe3a0000 is
     * immediately visible to the kernel nvmem view through fecc0000 (and
     * to the BootROM gate via rk_otpc_get_words()). */
    otpc = qdev_new(TYPE_ROCKCHIP_OTPC);
    qdev_prop_set_string(otpc, "otp-file",
                         m->otp_file ? m->otp_file : "imgs/otp.bin");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(otpc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(otpc), 0, 0xfe3a0000ULL);
    sysbus_mmio_map(SYS_BUS_DEVICE(otpc), 1, 0xfecc0000ULL);
    m->otp_words = rk_otpc_get_words(otpc);

    /* SRAM (owner must be a DeviceState in 8.2: vmstate ram naming) */
    {
        MemoryRegion *sram = g_new(MemoryRegion, 1);
        memory_region_init_ram(sram, OBJECT(otpc), "rk-sram", 0x100000,
                               &error_fatal);
        memory_region_add_subregion(get_system_memory(), 0xff000000ULL,
                                    sram);
    }

    /*
     * SoC internal IRAM at 0xff100000: vendor ATF links a small BL31
     * runtime slice there ("bl31_0xff100000.bin", 8 KiB) and the PMU
     * MCU also fetches fw from this block. Model as plain RAM for the
     * A-core side (64 KiB window); we do not model the PMU MCU itself.
     */
    {
        MemoryRegion *iram = g_new(MemoryRegion, 1);
        memory_region_init_ram(iram, OBJECT(otpc), "rk-pmu-iram",
                               0x10000, &error_fatal);
        memory_region_add_subregion(get_system_memory(), 0xff100000ULL,
                                    iram);
    }

    qemu_register_reset(rk3588_reh_bootrom_reset, m);

    for (i = 0; i < ms->smp.cpus; i++) {
        char *tname = g_strdup(ms->cpu_type);
        if (!g_str_has_suffix(tname, ARM_CPU_TYPE_SUFFIX)) {
            g_free(tname);
            tname = g_strdup_printf("%s" ARM_CPU_TYPE_SUFFIX, ms->cpu_type);
        }
        cpuobj = object_new(tname);
        g_free(tname);
        /*
         * The BootROM delivers SPL/ATF without EL3 on the control path
         * (vendor start.S EL2/EL1 tables are what actually run; EL3
         * presence changes translation regimes and SPL's config_mmu
         * takes the wrong branch). Drop EL3 to match observed behavior.
         */
        if (object_property_find(cpuobj, "pa-bits")) {
            object_property_set_uint(cpuobj, "pa-bits", 48, &error_fatal);
        }
        if (object_property_find(cpuobj, "has_el3")) {
            object_property_set_bool(cpuobj, "has_el3", true, &error_fatal);
        }
        /* RK3588/GIC-600AE topology: every core sits in its own AFF1
         * slot -- the vendor dtb cpu reg cells are 0x0,0x100,...,0x700
         * and tf-a plat_core_pos_by_mpidr maps aff1>>8 to core index.
         * QEMU's default per-cluster packing (8 per cluster) made
         * secondary harts boot with MPIDR aff0 values that matched no
         * redistributor frame and no psci node ("CPU1: mpidr 100 has
         * no re-distributor!").  Set them explicitly. */
        qdev_prop_set_uint64(DEVICE(cpuobj), "mp-affinity",
                             0x100ULL * i);
        if (i > 0) {
            /* real BootROM releases only the primary core */
            qdev_prop_set_bit(DEVICE(cpuobj), "start-powered-off", true);
        }
        qdev_realize(DEVICE(cpuobj), NULL, &error_fatal);
        m->cpus[m->ncpus++] = ARM_CPU(cpuobj);
    }

    /* UART: SPL debug console + DM serial both @0xfeb50000 (reg-shift 2);
     * irq line dropped on a sink (u-boot polls LSR anyway) */
    irq_sink = qemu_allocate_irqs(sink_irq, NULL, 1)[0];
    serial_mm_init(get_system_memory(), 0xfeb50000ULL, 2, irq_sink,
                   24000000, serial_hd(0), DEVICE_LITTLE_ENDIAN);

    /* DW APB USR extension over the 16550 model's 0x20 window */
    {
        MemoryRegion *dw = g_new(MemoryRegion, 1);
        memory_region_init_io(dw, NULL, &dwuart_ops, NULL,
                              "rk3588-dw-uart-ext", 0x100 - 0x20);
        memory_region_add_subregion(get_system_memory(),
                                    0xfeb50000ULL + 0x20, dw);
    }


    /*
     * GICv3 (GIC-600 flavour per vendor): GICD @0xfe600000, GICR frames
     * @0xfe680000 (vendor rk3588s.dtsi reg cells and bl31 PLAT_GICR_BASE
     * = base+0x80000 agree).  LPI frames (0x20000 stride) because the
     * platform ITS lives at 0xfe640000 (we do not model ITS itself).
     * Without a real redistributor model the BL31 gicv3 rdist walk spins
     * on TYPER==0 (never "Last") and faults out of the EL3 xlat.
     */
    {
        DeviceState *gicdev = qdev_new("arm-gicv3"); /* concrete GICv3 class */
        m_gicdev = gicdev;
        SysBusDevice *gicbus = SYS_BUS_DEVICE(gicdev);
        QList *rc = qlist_new();

        qdev_prop_set_uint32(gicdev, "num-cpu", ms->smp.cpus);
        qdev_prop_set_uint32(gicdev, "num-irq", 992);
        qdev_prop_set_bit(gicdev, "has-lpi", true);
        qdev_prop_set_bit(gicdev, "has-security-extensions", true);
        /* RK3588-reh: GIC-600 puts TYPER "Last" in bit 4 (see model patch) */
        qdev_prop_set_bit(gicdev, "gic600-typer", true);
        object_property_set_link(OBJECT(gicdev), "sysmem",
                                  OBJECT(get_system_memory()), &error_fatal);
        qlist_append_int(rc, ms->smp.cpus);
        qdev_prop_set_array(gicdev, "redist-region-count", rc);
        sysbus_realize_and_unref(gicbus, &error_fatal);
        sysbus_mmio_map(gicbus, 0, 0xfe600000ULL);
        /* GIC-600AE: NS+secure frames interleaved, 128 KiB per core.
         * The vendor dtb's 1 MiB GICR reg cell = 8 cores x 0x20000, so
         * the QEMU device layout IS the silicon layout (an earlier
         * 64K-stride alias remap here was based on a misreading of the
         * secondary-boot fault: the real mismatch was mp-affinity, see
         * the cpu loop below).
         */
        sysbus_mmio_map(gicbus, 1, 0xfe680000ULL);

        /*
         * GIC outputs -> CPU inputs + per-CPU PPI inputs (generic timer),
         * matching the vendor dtb timer node: PPI encodings 14/13/11/10
         * -> INTIDs 30 (NS phys), 29 (S phys), 27 (virt), 26 (NS EL2 phys).
         * gicv3_set_irq gpio numbering: SPIs [0..N-32), then
         * (N-32) + cpu*32 + intid for PPIs (see hw/intc/arm_gicv3.c).
         */
        {
            int ppi_base = 992 - 32;
            for (i = 0; i < ms->smp.cpus; i++) {
                DeviceState *cpudev = DEVICE(qemu_get_cpu(i));

                sysbus_connect_irq(gicbus, i, qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
                sysbus_connect_irq(gicbus, i + ms->smp.cpus,
                                   qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
                sysbus_connect_irq(gicbus, i + 2 * ms->smp.cpus,
                                   qdev_get_gpio_in(cpudev, ARM_CPU_VIRQ));
                sysbus_connect_irq(gicbus, i + 3 * ms->smp.cpus,
                                   qdev_get_gpio_in(cpudev, ARM_CPU_VFIQ));
                qdev_connect_gpio_out(cpudev, GTIMER_PHYS,
                                      qdev_get_gpio_in(gicdev,
                                          ppi_base + i * 32 + 30));
                qdev_connect_gpio_out(cpudev, GTIMER_VIRT,
                                      qdev_get_gpio_in(gicdev,
                                          ppi_base + i * 32 + 27));
                qdev_connect_gpio_out(cpudev, GTIMER_HYP,
                                      qdev_get_gpio_in(gicdev,
                                          ppi_base + i * 32 + 26));
                qdev_connect_gpio_out(cpudev, GTIMER_SEC,
                                      qdev_get_gpio_in(gicdev,
                                          ppi_base + i * 32 + 29));
            }
        }
    }

    /* eMMC host @ fe2e0000 (dwcmshc sdhci in SPL dtb); SD slot fe2c0000
     * intentionally left as sink (empty-slot emulation) */
    sdhci = qdev_new(TYPE_SYSBUS_SDHCI);
    qdev_prop_set_uint8(sdhci, "sd-spec-version", 2);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sdhci), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(sdhci), 0, 0xfe2e0000ULL);
    {
        SysBusDevice *sbd = SYS_BUS_DEVICE(sdhci);
        if (m_gicdev) {
            /* dts mmc@fe2e0000: <GIC_SPI 205 ..> -> model gpio idx
             * intid-32 = 205 (kernel sdhci is interrupt driven; SPL-era
             * poll flow is unaffected because the status bit path is
             * shared). */
            sysbus_connect_irq(sbd, 0,
                               qdev_get_gpio_in(m_gicdev, 205));
        } else {
            sysbus_connect_irq(sbd, 0,
                               qemu_allocate_irqs(sink_irq, NULL, 1)[0]);
        }
    }

    dinfo = drive_get(IF_NONE, 0, 0);
    if (dinfo) {
        /* eMMC behind the vendor host: MMC proto card (5.10 kernel
         * mmc core attaches via CMD1/SEND_EXT_CSD; SPL-era SD-init
         * sequence stays accepted by the same device). */
        card = qdev_new("sd-card-mmc");
        qdev_prop_set_drive_err(card, "drive",
                                blk_by_legacy_dinfo(dinfo), &error_fatal);
        /* eMMC RPMB partition state (key/counter/data), persistent file */
        qdev_prop_set_string(card, "rpmb-file",
                             m->rpmb_file ? m->rpmb_file : "imgs/rpmb.bin");
        qdev_realize_and_unref(card, qdev_get_child_bus(sdhci, "sd-bus"),
                               &error_fatal);
    }

}

/* machine options: -M rk3588-reh,bootrom-idb=path,otp-file=path,rpmb-file=path */
static char *rk_get_bootrom_idb(Object *o, Error **errp)
{
    return g_strdup(RK3588_REH_MACHINE(o)->bootrom_idb);
}

static void rk_set_bootrom_idb(Object *o, const char *val, Error **errp)
{
    RK3588RehMachineState *m = RK3588_REH_MACHINE(o);
    g_free(m->bootrom_idb);
    m->bootrom_idb = g_strdup(val);
}

static char *rk_get_otp_file(Object *o, Error **errp)
{
    return g_strdup(RK3588_REH_MACHINE(o)->otp_file);
}

static char *rk_get_rpmb_file(Object *o, Error **errp)
{
    return g_strdup(RK3588_REH_MACHINE(o)->rpmb_file);
}

static void rk_set_rpmb_file(Object *o, const char *val, Error **errp)
{
    RK3588RehMachineState *m = RK3588_REH_MACHINE(o);
    g_free(m->rpmb_file);
    m->rpmb_file = g_strdup(val);
}

static void rk_set_otp_file(Object *o, const char *val, Error **errp)
{
    RK3588RehMachineState *m = RK3588_REH_MACHINE(o);
    g_free(m->otp_file);
    m->otp_file = g_strdup(val);
}

static void rk3588_reh_get_warmboot(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    RK3588RehMachineState *m = RK3588_REH_MACHINE(obj);
    uint64_t value = m->bl31_warmboot;

    visit_type_uint64(v, name, &value, errp);
}

static void rk3588_reh_set_warmboot(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    RK3588RehMachineState *m = RK3588_REH_MACHINE(obj);
    uint64_t value;

    if (visit_type_uint64(v, name, &value, errp)) {
        m->bl31_warmboot = value;
    }
}

static bool rk3588_reh_get_bl31_slot(Object *obj, Error **errp)
{
    RK3588RehMachineState *m = RK3588_REH_MACHINE(obj);
    return m->bl31_param_slot;
}

static void rk3588_reh_set_bl31_slot(Object *obj, bool value, Error **errp)
{
    RK3588RehMachineState *m = RK3588_REH_MACHINE(obj);
    m->bl31_param_slot = value;
}

static void rk3588_reh_machine_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "RK3588 secure-boot rehearsal (vendor SPL + emulated OTPC)";
    mc->init = rk3588_reh_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a55");
    mc->max_cpus = 8;
    mc->min_cpus = 1;
    mc->default_cpus = 1;
    mc->default_ram_size = 0x80000000ULL;
    mc->default_ram_id = "rk-ddr";
    object_class_property_add_str(oc, "bootrom-idb",
                                  rk_get_bootrom_idb, rk_set_bootrom_idb);
    object_class_property_add_str(oc, "otp-file",
                                  rk_get_otp_file, rk_set_otp_file);
    object_class_property_add_str(oc, "rpmb-file",
                                  rk_get_rpmb_file, rk_set_rpmb_file);
    object_class_property_add(oc, "bl31-warmboot", "uint64",
                              rk3588_reh_get_warmboot,
                              rk3588_reh_set_warmboot, NULL, NULL);
    object_class_property_set_description(oc, "bl31-warmboot",
        "EL3 wake vector for PMU AUTO_PWR_CON software-wakeup (0=off; "
        "source tf-a 2.13: 0x50000 = platform_cpu_warmboot)");
    object_class_property_add_bool(oc, "bl31-param-slot",
                                   rk3588_reh_get_bl31_slot,
                                   rk3588_reh_set_bl31_slot);
    object_class_property_set_description(oc, "bl31-param-slot",
        "Pre-fill BL31 .bss param stash slot (vendor SPL handshake)");
}

static const TypeInfo rk3588_reh_machine_info = {
    .name = MACHINE_TYPE_NAME("rk3588-reh"),
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(RK3588RehMachineState),
    .class_init = rk3588_reh_machine_class_init,
};

static void rk3588_reh_register_types(void)
{
    type_register_static(&rk3588_reh_machine_info);
}

type_init(rk3588_reh_register_types)
