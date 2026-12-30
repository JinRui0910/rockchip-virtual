#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdarg.h>
#include <stdint.h>
#include <tee_client_api.h>

static int out;
static void say(const char *fmt, ...) {
    char b[512]; va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    write(out, b, n);
    int f = open("/rbtest.out", O_WRONLY|O_CREAT|O_APPEND, 0644);
    if (f >= 0) { write(f, b, n); close(f); }
}
int main(void) {
    TEEC_Result res; TEEC_Context ctx; TEEC_Session ses; TEEC_Operation op; uint32_t err;
    TEEC_UUID uuid = { 0x023f8f1a, 0x292a, 0x432b,
                       { 0x8f, 0xc4, 0xde, 0x84, 0x71, 0x35, 0x80, 0x67 } };
    out = open("/dev/ttyS0", O_WRONLY|O_NOCTTY);
    if (out < 0) out = 1;
    say("\n=== RBTEST: OP-TEE AVB TA rollback index over RPMB ===\n");
    res = TEEC_InitializeContext(NULL, &ctx);
    say("RBTEST: init ctx %#x\n", res);
    res = TEEC_OpenSession(&ctx, &ses, &uuid, TEEC_LOGIN_PUBLIC, NULL, NULL, &err);
    say("RBTEST: open session %#x (err %#x)\n", res, err);
    if (res) { say("RBTEST: FAIL open session\n"); return 1; }

    memset(&op, 0, sizeof op);
    op.paramTypes = TEEC_PARAM_TYPES(TEEC_VALUE_INPUT, TEEC_VALUE_INPUT,
                                     TEEC_NONE, TEEC_NONE);
    op.params[0].value.a = 0;        /* rollback slot 0 */
    op.params[1].value.a = 0;        /* hi */
    op.params[1].value.b = 7;        /* lo: new rollback index 7 */
    res = TEEC_InvokeCommand(&ses, 1 /*TA_AVB_CMD_WRITE_ROLLBACK_INDEX*/, &op, &err);
    say("RBTEST: write rollback index=7 -> %#x (err %#x)\n", res, err);

    memset(&op, 0, sizeof op);
    op.paramTypes = TEEC_PARAM_TYPES(TEEC_VALUE_INPUT, TEEC_VALUE_OUTPUT,
                                     TEEC_NONE, TEEC_NONE);
    op.params[0].value.a = 0;
    res = TEEC_InvokeCommand(&ses, 0 /*TA_AVB_CMD_READ_ROLLBACK_INDEX*/, &op, &err);
    say("RBTEST: read rollback index -> %#x (err %#x) value=%u\n", res, err,
        (unsigned)(((uint64_t)op.params[1].value.a << 32) | op.params[1].value.b));

    /* persistent value write/read (also RPMB-backed TA object) */
    {
        char name[] = "reh_hello", val[] = "hello-from-optee-rpmb", rd[64] = {0};
        memset(&op, 0, sizeof op);
        op.paramTypes = TEEC_PARAM_TYPES(TEEC_MEMREF_TEMP_INPUT,
                                         TEEC_MEMREF_TEMP_INPUT,
                                         TEEC_NONE, TEEC_NONE);
        op.params[0].tmpref.buffer = name; op.params[0].tmpref.size = sizeof name - 1;
        op.params[1].tmpref.buffer = val;  op.params[1].tmpref.size = sizeof val;
        res = TEEC_InvokeCommand(&ses, 5 /*WRITE_PERSIST_VALUE*/, &op, &err);
        say("RBTEST: write persist value -> %#x (err %#x)\n", res, err);
        memset(&op, 0, sizeof op);
        op.paramTypes = TEEC_PARAM_TYPES(TEEC_MEMREF_TEMP_INPUT,
                                         TEEC_MEMREF_TEMP_OUTPUT,
                                         TEEC_NONE, TEEC_NONE);
        op.params[0].tmpref.buffer = name; op.params[0].tmpref.size = sizeof name - 1;
        op.params[1].tmpref.buffer = rd;   op.params[1].tmpref.size = sizeof rd;
        res = TEEC_InvokeCommand(&ses, 4 /*READ_PERSIST_VALUE*/, &op, &err);
        say("RBTEST: read persist value -> %#x (err %#x) '%s'\n", res, err, rd);
    }
    TEEC_CloseSession(&ses);
    TEEC_FinalizeContext(&ctx);
    say("=== RBTEST: done ===\n");
    return 0;
}
