#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/hmac.h>
#include "../ShengChargeAuth.h"

static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24); }
static void put32(uint8_t *p, uint32_t v) { p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static void rnd(void *p, uint32_t n) { for (uint32_t i=0;i<n;++i) ((uint8_t*)p)[i] = (uint8_t)(i*7 + 3); }
static void hmac_fn(const uint8_t *k, uint32_t kl, const uint8_t *m, uint32_t ml, uint8_t out[32]) {
    unsigned len = 32;
    HMAC(EVP_sha256(), k, (int)kl, m, ml, out, &len);
}
static void vdm_words(uint8_t *out, const uint8_t *in) {
    for (unsigned i=0;i<16;i+=4) for (unsigned j=0;j<4;++j) out[i+j]=in[i+3-j];
}
static const uint8_t key3[32] = {
    0xa1,0x44,0x73,0x05,0x16,0x6b,0x4a,0x78,0x6d,0xf5,0xdd,0xd7,0x07,0xa8,0x36,0x0a,
    0x73,0x28,0xce,0xd7,0x03,0x84,0x87,0x60,0x7f,0xa2,0x11,0x28,0xa1,0x5d,0x18,0x64
};

int main(void) {
    ShengChargeAuth a;
    ShengChargeCrypto c = { rnd, hmac_fn };
    sheng_charge_auth_init(&a, &c);
    sheng_charge_auth_observe(&a, 1, 6, 0);
    uint64_t now = 0;
    uint32_t vdm = 0, pdv = 0, host_seen = 0, svid_z = 2, pdo2_z = 1;
    uint8_t chal[16] = {0};
    for (int step = 0; step < 200 && a.state != ChargeDone && a.state != ChargeFailed; ++step) {
        if (a.state == ChargeHostRole) { a.host_ready = 1; host_seen = 1; }
        if (now < a.due_ms) now = a.due_ms;
        uint8_t req[52], rep[52];
        uint32_t n = sheng_charge_auth_next(&a, now, req);
        if (!n) { now += 10; continue; }
        uint32_t op = get32(req+8), prop = get32(req+(n==24?16:12));
        memset(rep, 0, sizeof rep);
        put32(rep, 32778); put32(rep+4, 1); put32(rep+8, op); put32(rep+12, prop);
        uint32_t rlen = 24;
        if (op == 0x51) {
            if (prop >= 0x14 && prop <= 0x18) {
                vdm = prop - 0x13;
                if (prop == 0x18) vdm_words(chal, req+16);
            } else if (prop == 0x1b) vdm = 8;
            else if (prop == 0x1f) pdv = get32(req+20);
        } else {
            uint32_t val = 0;
            if (prop == 0x04) val = 1;
            else if (prop == 0x20) { if (pdo2_z) { pdo2_z--; val = 0; } else val = 0x2d12c; }
            else if (prop == 0x1e) { if (!host_seen || svid_z) { if (host_seen) svid_z--; val = 0; } else val = 0x2717; }
            else if (prop == 0x21) val = vdm;
            else if (prop == 0x1d) val = 0x12345678;
            else if (prop == 0x18) {
                uint8_t msg[20], dig[32];
                memcpy(msg, chal, 16);
                msg[16]=0x12; msg[17]=0x34; msg[18]=0x56; msg[19]=0x78;
                hmac_fn(key3, 32, msg, 20, dig);
                vdm_words(rep+16, dig);
                rlen = 32;
            }
            if (rlen == 24) put32(rep+16, val);
        }
        int handled = sheng_charge_auth_receive(&a, rep, rlen, now);
        if (!handled) { fprintf(stderr, "FAIL unhandled op=%x prop=%x\n", op, prop); return 1; }
    }
    printf("state=%u gauge=%u adap=%u pdv=%u host=%u retries=%u errors=%u\n",
           a.state, a.gauge_verified, a.adapter_verified, pdv, host_seen, a.retries, a.errors);
    if (a.state != ChargeDone || !a.adapter_verified || pdv != 1 || !host_seen || a.errors != 0) {
        fprintf(stderr, "FAIL!\n");
        return 1;
    }
    printf("PASS uke MiPPS host test!\n");
    return 0;
}
