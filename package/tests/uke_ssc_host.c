/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../UkeSsc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { kNode = 2, kPort = 160, kClient = 42 };
static const struct uke_ssc_suid lookup_uid = {0xababababababababULL, 0xababababababababULL};
static const struct uke_ssc_suid accel_uid = {123, 456}, gyro_uid = {789, 1000};

typedef struct { uint8_t bytes[2048]; size_t size; } Bytes;
typedef struct {
    UkeSsc session;
    Bytes tx;
    unsigned sends, renews, samples[UKE_SSC_SENSOR_COUNT];
    bool refuse_renew, refuse_send;
    UkeSscState states[UKE_SSC_SENSOR_COUNT];
    int64_t value[UKE_SSC_SENSOR_COUNT][3];
    uint64_t time[UKE_SSC_SENSOR_COUNT];
} Fixture;

static void fixed(Bytes *out, uint64_t value, unsigned n)
{
    assert(n <= sizeof(out->bytes) - out->size);
    for (unsigned i = 0; i < n; ++i)
        out->bytes[out->size++] = (uint8_t)(value >> (8 * i));
}

static void append(Bytes *out, const void *data, size_t size)
{
    assert(size <= sizeof(out->bytes) - out->size);
    memcpy(out->bytes + out->size, data, size);
    out->size += size;
}

static void varint(Bytes *out, size_t value)
{
    do {
        uint8_t byte = value & 127;
        value >>= 7;
        fixed(out, value ? byte | 128 : byte, 1);
    } while (value);
}

static void field(Bytes *out, unsigned number, const void *data, size_t size)
{
    varint(out, (number << 3) | 2);
    varint(out, size);
    append(out, data, size);
}

static Bytes uid_bytes(struct uke_ssc_suid uid)
{
    Bytes out = {0};
    fixed(&out, 9, 1);
    fixed(&out, uid.low, 8);
    fixed(&out, 17, 1);
    fixed(&out, uid.high, 8);
    return out;
}

static int send(void *context, uint32_t node, uint32_t port, const uint8_t *wire, uint32_t size)
{
    Fixture *f = context;
    assert(node == kNode && port == kPort && size > 16);
    assert(wire[0] == 0 && wire[3] == 0x20 && wire[4] == 0);
    assert((uint32_t)(wire[5] | wire[6] << 8) == size - 7);
    assert(wire[size - 4] == 0x10 && wire[size - 3] == 1 && wire[size - 2] == 0 &&
           wire[size - 1] == 1);
    if (f->refuse_send)
        return -1;
    f->sends++;
    f->tx.size = 0;
    append(&f->tx, wire, size);
    return 0;
}

static int renew(void *context)
{
    Fixture *f = context;
    f->renews++;
    return f->refuse_renew ? -1 : 0;
}

static void sample(void *context, UkeSscKind kind, const int64_t xyz[3], uint64_t host)
{
    Fixture *f = context;
    assert(host > f->time[kind]);
    f->samples[kind]++;
    f->time[kind] = host;
    memcpy(f->value[kind], xyz, sizeof(f->value[kind]));
}

static void state(void *context, UkeSscKind kind, UkeSscState value, uint32_t detail)
{
    Fixture *f = context;
    if (value == UKE_SSC_READY) {
        assert(detail == 2);
        assert(!strcmp(uke_ssc_sensor_name(&f->session, kind), "LSM6DSO"));
    }
    f->states[kind] = value;
}

static void ack(Fixture *f, unsigned transaction, unsigned client, bool success, uint64_t now)
{
    Bytes w = {0};
    fixed(&w, 2, 1);
    fixed(&w, transaction, 2);
    fixed(&w, 0x20, 2);
    fixed(&w, 18, 2);
    fixed(&w, 2, 1);
    fixed(&w, 4, 2);
    fixed(&w, success ? 0 : 1, 4);
    fixed(&w, 0x10, 1);
    fixed(&w, 8, 2);
    fixed(&w, client, 8);
    uke_ssc_receive(&f->session, kNode, kPort, w.bytes, w.size, now, 0);
}

static void indication(Fixture *f, unsigned client, unsigned message, unsigned kind,
                       struct uke_ssc_suid uid, uint64_t dsp, const Bytes *contents,
                       uint64_t now, uint64_t host, bool invalid)
{
    Bytes e = {0}, p = {0}, w = {0};
    fixed(&e, 13, 1);
    fixed(&e, message, 4);
    fixed(&e, 17, 1);
    fixed(&e, dsp, 8);
    field(&e, 3, contents->bytes, contents->size);
    const Bytes u = uid_bytes(uid);
    field(&p, 1, u.bytes, u.size);
    field(&p, 2, e.bytes, e.size);
    if (kind == 0x22) {
        const uint8_t extension[600] = {0};
        field(&p, 20, extension, sizeof(extension));
    }
    fixed(&w, 4, 1);
    fixed(&w, 0, 2);
    fixed(&w, kind, 2);
    fixed(&w, 16 + p.size, 2);
    fixed(&w, 1, 1);
    fixed(&w, 8, 2);
    fixed(&w, client, 8);
    fixed(&w, invalid ? 1 : 2, 1);
    fixed(&w, 2 + p.size, 2);
    fixed(&w, p.size, 2);
    append(&w, p.bytes, p.size);
    uke_ssc_receive(&f->session, kNode, kPort, w.bytes, w.size, now, host);
}

static void discovery(Fixture *f, const char *datatype, struct uke_ssc_suid uid,
                      unsigned client, uint64_t now)
{
    Bytes d = {0};
    const Bytes u = uid_bytes(uid);
    field(&d, 1, datatype, strlen(datatype));
    field(&d, 2, u.bytes, u.size);
    indication(f, client, 768, 0x22, lookup_uid, 1, &d, now, 0, false);
}

static void attribute(Bytes *out, unsigned id, const Bytes *one, const Bytes *two)
{
    Bytes entry = {0}, values = {0};
    fixed(&entry, 8, 1);
    varint(&entry, id);
    field(&values, 1, one->bytes, one->size);
    if (two)
        field(&values, 1, two->bytes, two->size);
    field(&entry, 2, values.bytes, values.size);
    field(out, 1, entry.bytes, entry.size);
}

static void string_attribute(Bytes *out, unsigned id, const char *text)
{
    Bytes p = {0};
    field(&p, 2, text, strlen(text) + 1);
    attribute(out, id, &p, NULL);
}

static void attributes(Fixture *f, UkeSscKind kind, struct uke_ssc_suid uid, uint64_t now)
{
    Bytes a = {0}, true_value = {0}, stream = {0}, slow = {0}, fast = {0};
    string_attribute(&a, 0, "LSM6DSO");
    string_attribute(&a, 2, kind == UKE_SSC_ACCEL ? "accel" : "gyro");
    fixed(&true_value, 0x0128, 2);
    attribute(&a, 3, &true_value, NULL);
    string_attribute(&a, 5, kind == UKE_SSC_ACCEL ? "sns_accel.proto" : "sns_gyro.proto");
    fixed(&stream, 33, 1);
    fixed(&stream, 0, 8);
    attribute(&a, 16, &stream, NULL);
    attribute(&a, 21, &true_value, NULL);
    fixed(&slow, 29, 1);
    fixed(&slow, 0x41200000, 4); /* 10 Hz */
    fixed(&fast, 29, 1);
    fixed(&fast, 0x41a00000, 4); /* 20 Hz */
    attribute(&a, 6, &slow, &fast);
    indication(f, kClient, 128, 0x22, uid, 2, &a, now, 0, false);
}

static void data(Fixture *f, struct uke_ssc_suid uid, unsigned client, uint64_t dsp, uint64_t host,
                 unsigned report, bool invalid, uint64_t now)
{
    Bytes a = {0};
    fixed(&a, 0x0c0a, 2);
    fixed(&a, 0x3f800000, 4); /* 1 */
    fixed(&a, 0xc0200000, 4); /* -2.5 */
    fixed(&a, 0x3f000000, 4); /* 0.5 */
    fixed(&a, 0x0310, 2);
    indication(f, client, 1025, report, uid, dsp, &a, now, host, invalid);
}

static unsigned next(Fixture *f, UkeSscKind kind, enum uke_ssc_command command, uint64_t now)
{
    const unsigned before = f->sends;
    assert(uke_ssc_wait_ms(&f->session, now) == 0);
    uke_ssc_step(&f->session, now);
    assert(f->sends == before + 1);
    assert(f->session.pending.kind == kind && f->session.pending.command == command);
    assert(uke_ssc_wait_ms(&f->session, now) == 5000);
    return f->tx.bytes[1] | f->tx.bytes[2] << 8;
}

int main(void)
{
    Fixture f = {0};
    uke_ssc_init(&f.session, send, renew, sample, state, &f);
    assert(uke_ssc_wait_ms(&f.session, 0) == UINT32_MAX);
    uke_ssc_peer(&f.session, kNode, kPort, 0);

    f.refuse_send = true;
    uke_ssc_step(&f.session, 0);
    assert(uke_ssc_wait_ms(&f.session, 0) == 20);
    f.refuse_send = false;
    const unsigned ad = next(&f, UKE_SSC_ACCEL, UKE_SSC_LOOKUP, 20);
    /* An early result from the wrong QMI client must not establish a SUID. */
    discovery(&f, "accel", gyro_uid, kClient + 1, 21);
    ack(&f, ad, kClient, true, 22);
    assert(!f.session.sensors[UKE_SSC_ACCEL].found);
    discovery(&f, "accel", accel_uid, kClient, 23);
    const unsigned aa = next(&f, UKE_SSC_ACCEL, UKE_SSC_ATTRIBUTES, 24);
    attributes(&f, UKE_SSC_ACCEL, accel_uid, 25);
    assert(!uke_ssc_sensor_name(&f.session, UKE_SSC_ACCEL));
    ack(&f, aa, kClient, true, 26);
    const unsigned gd = next(&f, UKE_SSC_GYRO, UKE_SSC_LOOKUP, 27);
    ack(&f, gd, kClient, true, 28);
    discovery(&f, "gyro", gyro_uid, kClient, 29);
    const unsigned ga = next(&f, UKE_SSC_GYRO, UKE_SSC_ATTRIBUTES, 30);
    ack(&f, ga, kClient, true, 31);
    attributes(&f, UKE_SSC_GYRO, gyro_uid, 32);

    uke_ssc_set_interval(&f.session, UKE_SSC_ACCEL, 90000);
    uke_ssc_set_interval(&f.session, UKE_SSC_GYRO, 110000);
    const unsigned ar = next(&f, UKE_SSC_ACCEL, UKE_SSC_STREAM, 33);
    assert(f.session.pending.rate == 0x41a00000);
    data(&f, accel_uid, kClient, 5, 1000, 0x22, false, 34);
    assert(f.samples[UKE_SSC_ACCEL] == 0);
    ack(&f, ar + 10, kClient, true, 34);
    assert(f.samples[UKE_SSC_ACCEL] == 0);
    ack(&f, ar, kClient, true, 35);
    assert(f.samples[UKE_SSC_ACCEL] == 1 && f.time[UKE_SSC_ACCEL] == 1000);
    assert(f.value[UKE_SSC_ACCEL][0] == 1000000 && f.value[UKE_SSC_ACCEL][1] == -2500000 &&
           f.value[UKE_SSC_ACCEL][2] == 500000);
    const unsigned gr = next(&f, UKE_SSC_GYRO, UKE_SSC_STREAM, 36);
    assert(f.session.pending.rate == 0x41200000);
    ack(&f, gr, kClient, true, 37);
    data(&f, gyro_uid, kClient, 5, 1010, 0x21, false, 38);
    data(&f, accel_uid, kClient, 7, 1020, 0x22, false, 39);
    data(&f, gyro_uid, kClient + 1, 7, 1030, 0x21, false, 40);
    data(&f, gyro_uid, kClient, 8, 1040, 0x21, true, 41);
    data(&f, gyro_uid, kClient, 4, 1050, 0x21, false, 42);
    data(&f, gyro_uid, kClient, 9, 1009, 0x21, false, 43);
    assert(f.samples[UKE_SSC_ACCEL] == 2 && f.samples[UKE_SSC_GYRO] == 1);

    uke_ssc_set_interval(&f.session, UKE_SSC_ACCEL, 0);
    const unsigned stop = next(&f, UKE_SSC_ACCEL, UKE_SSC_DISABLE, 110);
    data(&f, accel_uid, kClient, 8, 1060, 0x22, false, 110);
    ack(&f, stop, kClient, true, 111);
    assert(!f.session.sensors[UKE_SSC_ACCEL].active_rate && f.samples[UKE_SSC_ACCEL] == 2);

    uke_ssc_set_interval(&f.session, UKE_SSC_GYRO, 50000);
    const unsigned lost = next(&f, UKE_SSC_GYRO, UKE_SSC_DISABLE, 112);
    ack(&f, lost, kClient, true, 5112); /* deadline has already passed */
    uke_ssc_step(&f.session, 5112);
    assert(f.states[UKE_SSC_GYRO] == UKE_SSC_FAULT && f.renews == 0);
    f.refuse_renew = true;
    uke_ssc_step(&f.session, 6112);
    assert(f.renews == 1 && uke_ssc_wait_ms(&f.session, 6112) == 1000);
    f.refuse_renew = false;
    const unsigned after = next(&f, UKE_SSC_ACCEL, UKE_SSC_LOOKUP, 7112);
    assert(f.renews == 2 && after == 1 && f.session.sensors[UKE_SSC_GYRO].interval_us == 50000);
    uke_ssc_peer(&f.session, 0, 0, 7113);
    assert(uke_ssc_wait_ms(&f.session, 7113) == UINT32_MAX);
    uke_ssc_peer(&f.session, kNode, kPort, 7114);
    const unsigned ad2 = next(&f, UKE_SSC_ACCEL, UKE_SSC_LOOKUP, 7114);
    assert(f.renews == 3 && f.session.sensors[UKE_SSC_GYRO].interval_us == 50000);
    ack(&f, ad2, kClient, true, 7115);
    discovery(&f, "accel", accel_uid, kClient, 7116);
    const unsigned aa2 = next(&f, UKE_SSC_ACCEL, UKE_SSC_ATTRIBUTES, 7117);
    ack(&f, aa2, kClient, true, 7118);
    attributes(&f, UKE_SSC_ACCEL, accel_uid, 7119);
    const unsigned gd2 = next(&f, UKE_SSC_GYRO, UKE_SSC_LOOKUP, 7120);
    ack(&f, gd2, kClient, true, 7121);
    discovery(&f, "gyro", gyro_uid, kClient, 7122);
    const unsigned ga2 = next(&f, UKE_SSC_GYRO, UKE_SSC_ATTRIBUTES, 7123);
    ack(&f, ga2, kClient, true, 7124);
    attributes(&f, UKE_SSC_GYRO, gyro_uid, 7125);
    const unsigned gr2 = next(&f, UKE_SSC_GYRO, UKE_SSC_STREAM, 7126);
    assert(f.session.pending.rate == 0x41a00000);
    ack(&f, gr2, kClient, true, 7127);
    data(&f, gyro_uid, kClient, 1, 1070, 0x21, false, 7128);
    assert(f.samples[UKE_SSC_GYRO] == 2 && f.samples[UKE_SSC_ACCEL] == 2);
    assert(uke_ssc_wait_ms(&f.session, 7128) == UINT32_MAX);
    puts("uke SSC gyro/accel replay passed");
}
