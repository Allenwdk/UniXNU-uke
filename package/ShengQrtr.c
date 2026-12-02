/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The IPC router link to the audio DSP (GLINK channel "IPCRTR", which the DSP opens) and the service locator on it. The DSP's protection
 * domains (audio, charger, sensors) ask the application processor's locator which domains provide a service before they start; the
 * battery manager runs in the charger domain. Started with adsp=2. Everything runs in the DSP thread's callbacks: each packet is
 * handled at once and any answer is queued with sheng_adsp_send, so nothing here waits. */
#include <stddef.h>
#include <stdint.h>
#include <kern/clock.h>
#include <string.h>
#include "QcomQrtr.h"
#include "ShengAdsp.h"
#include "UkeMotionHid.h"
#include "UkeSsc.h"

_Static_assert((int)UKE_SSC_ACCEL == (int)UkeMotionAccel &&
               (int)UKE_SSC_GYRO == (int)UkeMotionGyro &&
               (int)UKE_SSC_SENSOR_COUNT == (int)UkeMotionSensorCount, "SSC and HID sensor IDs");
/* Uke OEM ADSP IPCRTR intent sizes reach 0x4400 (DTS glink-edge). */

/* [0] stage (1 channel registered, 2 link up, 3 the DSP's hello, negative: registration failed), [1] packets in, [2] data packets in,
 * [3] bad packets, [4] packets out, [5] sends refused, [6] locator requests, [7] locator answers, [8] the DSP's node, [9] services the
 * DSP announced, [10] link ups, [11] link downs, [12] data for ports we do not have, [13] the last locator request's service name
 * length | its first byte << 8 */
volatile int32_t native_qrtr_stats[16];
/* the services the DSP announced, as service:instance in hex */
char native_qrtr_text[96];

enum {kLocalNode = 1, kLocatorPort = 1};
enum {kFirstMotionPort = 0x5000};
enum {
    kPdrClientPort = kFirstMotionPort - 1,
    kPdrNotifierService = 0x42, kSensorPdInstance = 74,
    kPdrNotifierInstance = (kSensorPdInstance << 8) | 1,
    kPdrRegister = 0x20, kPdrStateUpdated = 0x22, kPdrAck = 0x23,
    kPdrDown = 0x0fffffff, kPdrUp = 0x1fffffff,
    kPdrWaitMs = 5000, kPdrQueueRetryMs = 100,
};

static const char kSensorPdPath[] = "msm/adsp/sensor_pd";
static const char *const kAudio[] = {"avs/audio", NULL};
static const char *const kGps[] = {"gps/gps_service", NULL};
static const QcomPdDomain kDomains[] = {
    {"msm/adsp/audio_pd", 74, kAudio},   {"msm/adsp/root_pd", 74, NULL}, {"msm/adsp/charger_pd", 74, NULL},
    {kSensorPdPath, kSensorPdInstance, NULL}, {"msm/cdsp/root_pd", 76, NULL}, {"msm/modem/root_pd", 180, kGps},
};

static QcomQrtr gQrtr;
static ShengAdspChannel *gChannel;
static UkeSsc gSsc;
static uint32_t gMotionPort, gMotionDemand[UKE_SSC_SENSOR_COUNT];
static bool gFirstSample[UKE_SSC_SENSOR_COUNT];
static uint32_t gSensorNode, gSensorPort;
static bool gPdrEnabled;
static uint16_t gPdrSerial;
static struct {
    uint32_t node, port, state;
    uint16_t registration, pendingAcks[4];
    unsigned ackCount, failures;
    uint64_t retryAt, ackRetryAt;
    bool registered, indicationSeen;
} gSensorPdr;
static uint64_t gPdrDiscoveryDeadline;

void uke_fastrpc_sensor_pd_state(bool up);

static uint64_t milliseconds(uint64_t ticks)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000000;
}

static void pdrPublish(uint32_t state)
{
    const uint32_t old = gSensorPdr.state;
    if (old == state) return;
    gSensorPdr.state = state;
    printf("UKE SSC: sensor PD state=%08x\n", state);
    if (!old || (old == kPdrUp) != (state == kPdrUp))
        uke_fastrpc_sensor_pd_state(state == kPdrUp);
}

static void pdrDiagnostic(const char *operation, uint32_t detail)
{
    if (gSensorPdr.failures >= 4) return;
    ++gSensorPdr.failures;
    printf("UKE SSC: sensor PD %s detail=%x\n", operation, detail);
}

static uint32_t pdrDecodeState(const uint8_t *state)
{
    return (uint32_t)state[0] | (uint32_t)state[1] << 8 |
           (uint32_t)state[2] << 16 | (uint32_t)state[3] << 24;
}

static uint16_t pdrSend(uint8_t message, uint16_t indicationId)
{
    /* Linux SERVREG notifier QMI top-level string TLVs omit the trailing NUL. */
    enum { pathLength = sizeof(kSensorPdPath) - 1 };
    const bool ack = message == kPdrAck;
    const uint8_t length = 3 + pathLength + 3 + (ack ? 2 : 1);
    if (!++gPdrSerial) ++gPdrSerial;
    uint8_t wire[QCOM_QMI_HEADER + 3 + pathLength + 5] = {
        QCOM_QMI_REQUEST, gPdrSerial & 0xff, gPdrSerial >> 8, message, 0, length, 0,
    };
    uint8_t *tlv = wire + QCOM_QMI_HEADER;
    if (!ack) {
        tlv[0] = 0x01;
        tlv[1] = 1;
        tlv[3] = 1;
        tlv += 4;
    }
    tlv[0] = ack ? 0x01 : 0x02;
    tlv[1] = pathLength;
    memcpy(tlv + 3, kSensorPdPath, pathLength);
    if (ack) {
        tlv += 3 + pathLength;
        tlv[0] = 0x02;
        tlv[1] = 2;
        tlv[3] = indicationId & 0xff;
        tlv[4] = indicationId >> 8;
    }
    if (qcom_qrtr_send_data(&gQrtr, kPdrClientPort, gSensorPdr.node, gSensorPdr.port,
                           wire, QCOM_QMI_HEADER + length))
        return 0;
    return gPdrSerial;
}

static void pdrReceive(void *context, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                       const uint8_t *data, uint32_t length)
{
    (void)context;
    (void)q;
    (void)port;
    if (!gSensorPdr.port || node != gSensorPdr.node || from != gSensorPdr.port) return;
    QcomQmiMessage m;
    if (qcom_qmi_parse(data, length, &m) || m.length + QCOM_QMI_HEADER != length) return;
    uint32_t size;
    const uint8_t *state;
    if (m.type == QCOM_QMI_RESPONSE && m.message == kPdrRegister &&
        gSensorPdr.registration && m.transaction == gSensorPdr.registration) {
        gSensorPdr.registration = 0;
        const uint8_t *result = qcom_qmi_tlv(&m, 0x02, &size);
        if (!result || size != 4 || result[0] || result[1]) {
            pdrDiagnostic("registration rejected", result && size == 4 ?
                (uint32_t)result[2] | (uint32_t)result[3] << 8 : UINT32_MAX);
            return;
        }
        printf("UKE SSC: sensor PD notifier registered\n");
        if (gSensorPdr.indicationSeen) return;
        state = qcom_qmi_tlv(&m, 0x10, &size);
        if (state && size == 4) {
            gSensorPdr.registered = true;
            pdrPublish(pdrDecodeState(state));
        } else {
            /* Remain eligible for an indication while waiting to query the state again. */
            gSensorPdr.registration = m.transaction;
            pdrDiagnostic("register response has no state", 0);
        }
    } else if (m.type == QCOM_QMI_INDICATION && m.message == kPdrStateUpdated &&
               (gSensorPdr.registered || gSensorPdr.registration)) {
        const uint8_t *path = qcom_qmi_tlv(&m, 0x02, &size);
        if (!path || size != sizeof(kSensorPdPath) - 1 || memcmp(path, kSensorPdPath, size)) return;
        const uint8_t *id = qcom_qmi_tlv(&m, 0x03, &size);
        if (!id || size != 2) return;
        const uint16_t indicationId = id[0] | (id[1] << 8);
        state = qcom_qmi_tlv(&m, 0x01, &size);
        if (!state || size != 4) return;
        gSensorPdr.registered = true;
        gSensorPdr.indicationSeen = true;
        pdrPublish(pdrDecodeState(state));
        if (!gSensorPdr.ackCount && pdrSend(kPdrAck, indicationId)) return;
        for (unsigned i = 0; i < gSensorPdr.ackCount; ++i)
            if (gSensorPdr.pendingAcks[i] == indicationId) return;
        if (gSensorPdr.ackCount < sizeof(gSensorPdr.pendingAcks) / sizeof(*gSensorPdr.pendingAcks))
            gSensorPdr.pendingAcks[gSensorPdr.ackCount++] = indicationId;
        else
            pdrDiagnostic("ack queue full", indicationId);
    }
}

static void pdrPeer(void)
{
    if (!gPdrEnabled) return;
    uint32_t node = 0, port = 0;
    if (gQrtr.hello_received) {
        for (unsigned i = 0; i < gQrtr.remote_count; ++i) {
            if (gQrtr.remote[i].service != kPdrNotifierService ||
                gQrtr.remote[i].instance != kPdrNotifierInstance) continue;
            if (port) { node = port = 0; break; }
            node = gQrtr.remote[i].node;
            port = gQrtr.remote[i].port;
        }
    }
    if (node == gSensorPdr.node && port == gSensorPdr.port) return;
    if (gSensorPdr.port) pdrPublish(kPdrDown);
    memset(&gSensorPdr, 0, sizeof(gSensorPdr));
    gSensorPdr.node = node;
    gSensorPdr.port = port;
    if (port) gPdrDiscoveryDeadline = 0;
    printf("UKE SSC: sensor PD notifier node=%u port=%u\n", node, port);
}

static uint32_t pdrStep(uint64_t now)
{
    if (!gPdrEnabled) return UINT32_MAX;
    if (!gSensorPdr.port) {
        if (gPdrDiscoveryDeadline && now < gPdrDiscoveryDeadline)
            return (uint32_t)(gPdrDiscoveryDeadline - now);
        if (gPdrDiscoveryDeadline) pdrDiagnostic("notifier not announced", kSensorPdInstance);
        gPdrDiscoveryDeadline = 0;
        return UINT32_MAX;
    }
    if (gSensorPdr.ackCount && now >= gSensorPdr.ackRetryAt) {
        unsigned sent = 0;
        while (sent < gSensorPdr.ackCount && pdrSend(kPdrAck, gSensorPdr.pendingAcks[sent])) ++sent;
        gSensorPdr.ackCount -= sent;
        memmove(gSensorPdr.pendingAcks, gSensorPdr.pendingAcks + sent,
                gSensorPdr.ackCount * sizeof(*gSensorPdr.pendingAcks));
        gSensorPdr.ackRetryAt = now + kPdrQueueRetryMs;
    }
    const uint32_t ackWait = gSensorPdr.ackCount ? (uint32_t)(gSensorPdr.ackRetryAt - now) : UINT32_MAX;
    if (gSensorPdr.registered) return ackWait;
    if (now >= gSensorPdr.retryAt) {
        if (gSensorPdr.registration) pdrDiagnostic("registration timed out", gSensorPdr.registration);
        gSensorPdr.indicationSeen = false;
        gSensorPdr.registration = pdrSend(kPdrRegister, 0);
        gSensorPdr.retryAt = now + (gSensorPdr.registration ? kPdrWaitMs : kPdrQueueRetryMs);
        if (!gSensorPdr.registration) pdrDiagnostic("registration enqueue failed", 0);
    }
    const uint32_t registrationWait = (uint32_t)(gSensorPdr.retryAt - now);
    return registrationWait < ackWait ? registrationWait : ackWait;
}

void uke_motion_set_interval(unsigned sensor, uint32_t interval_us)
{
    if (sensor >= UKE_SSC_SENSOR_COUNT) return;
    if (__atomic_exchange_n(&gMotionDemand[sensor], interval_us, __ATOMIC_ACQ_REL) != interval_us)
        sheng_adsp_wake_clients();
}

static int motionSend(void *context, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length)
{
    (void)context;
    return qcom_qrtr_send_data(&gQrtr, gMotionPort, node, port, data, length);
}

static int motionRenew(void *context)
{
    (void)context;
    if (gMotionPort >= QCOM_QRTR_PORT_CTRL - 1 ||
        qcom_qrtr_rebind_client(&gQrtr, gMotionPort, gMotionPort + 1)) return -1;
    ++gMotionPort;
    return 0;
}

static void motionSample(void *context, UkeSscKind kind, const int64_t xyz[3], uint64_t ticks)
{
    (void)context;
    if (!gFirstSample[kind]) {
        printf("UKE SSC: first physical sample sensor=%u\n", (unsigned)kind);
        gFirstSample[kind] = true;
    }
    uke_motion_hid_sample(kind, xyz, ticks);
}

static void motionState(void *context, UkeSscKind kind, UkeSscState state, uint32_t detail)
{
    (void)context;
    static const char *const states[] = {
        [UKE_SSC_DOWN] = "down",
        [UKE_SSC_DISCOVERING] = "discovering",
        [UKE_SSC_READY] = "ready",
        [UKE_SSC_STREAMING] = "streaming",
        [UKE_SSC_UNAVAILABLE] = "unavailable",
        [UKE_SSC_FAULT] = "fault",
    };
    const bool available = state == UKE_SSC_READY || state == UKE_SSC_STREAMING;
    if (!available) gFirstSample[kind] = false;
    const char *name = uke_ssc_sensor_name(&gSsc, kind);
    printf("UKE SSC: sensor=%u state=%u detail=%u name=%s status=%s\n", (unsigned)kind, (unsigned)state,
           detail, name ? name : "-", states[state]);
    uke_motion_hid_available(kind, available);
}

static void motionReceive(void *context, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                          const uint8_t *data, uint32_t length)
{
    (void)context;
    (void)q;
    if (port != gMotionPort) return;
    const uint64_t ticks = mach_absolute_time();
    uke_ssc_receive(&gSsc, node, from, data, length, milliseconds(ticks), ticks);
}

static void motionPeer(void)
{
    if (!gMotionPort) return;
    uint32_t node = 0, port = 0;
    if (gQrtr.hello_received && gQrtr.remote_count < QCOM_QRTR_MAX_REMOTE) {
        for (unsigned i = 0; i < gQrtr.remote_count; ++i) {
            if (gQrtr.remote[i].service != UKE_SSC_SERVICE) continue;
            if (port) {node = port = 0; break;}
            node = gQrtr.remote[i].node;
            port = gQrtr.remote[i].port;
        }
    }
    if (node != gSensorNode || port != gSensorPort) {
        printf("UKE SSC: service=%u node=%u port=%u\n", UKE_SSC_SERVICE, node, port);
        uke_ssc_peer(&gSsc, node, port, milliseconds(mach_absolute_time()));
        gSensorNode = node;
        gSensorPort = port;
    }
}

uint32_t sheng_qrtr_step(uint64_t ticks)
{
    if (!gMotionPort && !gPdrEnabled) return UINT32_MAX;
    const uint64_t now = milliseconds(ticks);
    const uint32_t pdrWait = pdrStep(now);
    if (!gMotionPort) return pdrWait;
    for (unsigned i = 0; i < UKE_SSC_SENSOR_COUNT; ++i)
        uke_ssc_set_interval(&gSsc, (UkeSscKind)i, __atomic_load_n(&gMotionDemand[i], __ATOMIC_ACQUIRE));
    uke_ssc_step(&gSsc, now);
    const uint32_t motionWait = uke_ssc_wait_ms(&gSsc, now);
    return motionWait < pdrWait ? motionWait : pdrWait;
}

static int send(void *context, const uint8_t *packet, uint32_t length)
{
    (void)context;
    return sheng_adsp_send(gChannel, packet, length) ? -1 : 0;
}

static void hex(char *out, unsigned *at, unsigned cap, uint32_t value)
{
    char digits[8];
    unsigned n = 0;
    do {digits[n++] = "0123456789abcdef"[value & 15]; value >>= 4;} while (value && n < 8);
    while (n && *at + 1 < cap) out[(*at)++] = digits[--n];
}

static void counters(void)
{
    native_qrtr_stats[1] = (int32_t)gQrtr.rx_packets;
    native_qrtr_stats[2] = (int32_t)gQrtr.rx_data;
    native_qrtr_stats[3] = (int32_t)gQrtr.rx_bad;
    native_qrtr_stats[4] = (int32_t)gQrtr.tx_packets;
    native_qrtr_stats[5] = (int32_t)gQrtr.tx_refused;
    native_qrtr_stats[8] = gQrtr.hello_received ? (int32_t)gQrtr.remote_node : -1;
    native_qrtr_stats[9] = (int32_t)gQrtr.remote_count;
    native_qrtr_stats[12] = (int32_t)gQrtr.rx_unrouted;
    if (gQrtr.hello_received && native_qrtr_stats[0] == 2) native_qrtr_stats[0] = 3;
    unsigned at = 0;
    const unsigned cap = sizeof native_qrtr_text;
    for (uint32_t i = 0; i < gQrtr.remote_count && at + 4 < cap; ++i) {
        if (at) native_qrtr_text[at++] = ' ';
        hex(native_qrtr_text, &at, cap, gQrtr.remote[i].service);
        if (at + 1 < cap) native_qrtr_text[at++] = ':';
        hex(native_qrtr_text, &at, cap, gQrtr.remote[i].instance);
    }
    native_qrtr_text[at] = 0;
}

static void locator(void *context, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t length)
{
    (void)context;
    uint8_t answer[480];
    QcomQmiMessage m;
    uint32_t size = 0;
    native_qrtr_stats[6]++;
    if (!qcom_qmi_parse(data, length, &m)) {
        const uint8_t *name = qcom_qmi_tlv(&m, 0x01, &size);
        if (name) native_qrtr_stats[13] = (int32_t)(size | (size ? (uint32_t)name[0] << 8 : 0));
    }
    const uint32_t n = qcom_servloc_answer(kDomains, sizeof kDomains / sizeof kDomains[0], data, length, answer, sizeof answer);
    if (n && !qcom_qrtr_send_data(q, port, node, from, answer, n)) native_qrtr_stats[7]++;
}

static void linkState(void *context, int up)
{
    (void)context;
    if (up) {
        native_qrtr_stats[10]++;
        /* a fresh link: forget the old one's hello and services, keep ours */
        gQrtr.hello_sent = gQrtr.hello_received = 0;
        gQrtr.remote_count = 0;
        gQrtr.remote_node = QCOM_QRTR_NODE_BROADCAST;
        native_qrtr_stats[0] = 2;
        pdrPeer();
        if (gPdrEnabled) gPdrDiscoveryDeadline = milliseconds(mach_absolute_time()) + kPdrWaitMs;
        qcom_qrtr_start(&gQrtr);
    } else {
        native_qrtr_stats[11]++;
        native_qrtr_stats[0] = 1;
        gQrtr.hello_received = 0;
        gQrtr.remote_count = 0;
        gPdrDiscoveryDeadline = 0;
        pdrPeer();
        motionPeer();
    }
    counters();
}

static void linkReceive(void *context, const uint8_t *data, uint32_t length)
{
    (void)context;
    qcom_qrtr_receive(&gQrtr, data, length);
    pdrPeer();
    motionPeer();
    counters();
}

void sheng_qrtr_start(int motion)
{
    static const ShengAdspClient client = {linkState, linkReceive};
    qcom_qrtr_init(&gQrtr, kLocalNode, send, NULL);
    qcom_qrtr_add_service(&gQrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, kLocatorPort, locator, NULL);
    if (motion && !qcom_qrtr_add_client(&gQrtr, kFirstMotionPort, motionReceive, NULL)) {
        gMotionPort = kFirstMotionPort;
        uke_ssc_init(&gSsc, motionSend, motionRenew, motionSample, motionState, NULL);
    }
    if (motion) {
        gPdrEnabled = !qcom_qrtr_add_client(&gQrtr, kPdrClientPort, pdrReceive, NULL);
        if (!gPdrEnabled) printf("UKE SSC: sensor PD client bind failed\n");
    }
    gChannel = sheng_adsp_channel("IPCRTR", 0x4400, 10, 0, &client, NULL);
    native_qrtr_stats[0] = gChannel ? 1 : -1;
    if (motion) printf("UKE SSC: QRTR client=%u channel=%u\n", gMotionPort, gChannel != NULL);
}
