/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "UkeSsc.h"
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <string.h>
#endif

enum {
    kRequest = 0x20, kResponse = 2,
    kTimeoutMs = 5000, kSendRetryMs = 20, kRenewDelayMs = 1000, kDiscoveryRetryMs = 30000,
    kLookupEvent = 768, kAttributesEvent = 128, kErrorEvent = 130, kSampleEvent = 1025,
};
static const struct uke_ssc_suid lookup_suid = {0xababababababababULL, 0xababababababababULL};
static const struct { const char *type, *api; } descriptions[] = {
    [UKE_SSC_ACCEL] = {"accel", "sns_accel.proto"},
    [UKE_SSC_GYRO] = {"gyro", "sns_gyro.proto"},
};

static uint64_t little(const uint8_t *wire, unsigned n)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < n; ++i)
        value |= (uint64_t)wire[i] << (8 * i);
    return value;
}

static void put(uint8_t *wire, uint64_t value, unsigned n)
{
    for (unsigned i = 0; i < n; ++i)
        wire[i] = (uint8_t)(value >> (8 * i));
}

/* The caller has validated lengths and unique TLVs. */
static const uint8_t *tlv(const uint8_t *wire, uint32_t length, uint8_t type)
{
    for (uint32_t at = 7; at < length; at += 3 + little(wire + at + 1, 2))
        if (wire[at] == type)
            return wire + at + 3;
    return NULL;
}

static bool same_suid(struct uke_ssc_suid a, struct uke_ssc_suid b)
{
    return a.low == b.low && a.high == b.high;
}

static void notify(UkeSsc *session, UkeSscKind kind, UkeSscState state, uint32_t detail)
{
    if (session->state)
        session->state(session->context, kind, state, detail);
}

static void invalidate(UkeSsc *session)
{
    session->pending.id = 0;
    session->client_known = false;
    session->renew_pending = session->used_peer;
    for (unsigned kind = 0; kind < UKE_SSC_SENSOR_COUNT; ++kind) {
        UkeSscSensor *s = &session->sensors[kind];
        s->found = s->ready = false;
        s->retry_at = s->active_rate = 0;
        s->last_dsp_ticks = 0;
        notify(session, kind, UKE_SSC_DOWN, 0);
    }
}

static void fault(UkeSsc *session, UkeSscKind kind, uint64_t now, uint32_t error)
{
    invalidate(session);
    session->retry_at = now + kRenewDelayMs;
    notify(session, kind, UKE_SSC_FAULT, error);
}

void uke_ssc_init(UkeSsc *session, UkeSscSend send, UkeSscRenew renew,
                  UkeSscSample sample, UkeSscStateChanged state, void *context)
{
    memset(session, 0, sizeof(*session));
    session->send = send;
    session->renew = renew;
    session->sample = sample;
    session->state = state;
    session->context = context;
}

void uke_ssc_peer(UkeSsc *session, uint32_t node, uint32_t port, uint64_t now)
{
    if (!port)
        node = 0;
    if (node == session->node && port == session->port)
        return;
    invalidate(session);
    session->node = node;
    session->port = port;
    session->retry_at = now;
    session->used_peer |= port != 0;
}

void uke_ssc_set_interval(UkeSsc *session, UkeSscKind kind, uint32_t interval_us)
{
    if ((unsigned)kind < UKE_SSC_SENSOR_COUNT)
        session->sensors[kind].interval_us = interval_us;
}

const char *uke_ssc_sensor_name(const UkeSsc *session, UkeSscKind kind)
{
    if ((unsigned)kind >= UKE_SSC_SENSOR_COUNT || !session->sensors[kind].ready)
        return NULL;
    return session->sensors[kind].attrs.name;
}

static uint32_t rate_mhz(uint32_t rate)
{
    int64_t mhz;
    if (uke_ssc_fixed(rate, 1000, &mhz) || mhz <= 0 || mhz > UINT32_MAX)
        return 0;
    return (uint32_t)mhz;
}

static uint32_t selected_rate(const struct uke_ssc_attributes *attrs, uint32_t interval_us)
{
    if (!interval_us)
        return 0;
    const uint64_t target_mhz = (1000000000ULL + interval_us - 1) / interval_us;
    uint32_t enough = 0, fastest = 0;
    for (unsigned i = 0; i < attrs->rate_count; ++i) {
        const uint32_t rate = attrs->rate[i];
        const uint32_t mhz = rate_mhz(rate);
        if (!mhz)
            continue;
        if (rate > fastest)
            fastest = rate;
        if (mhz >= target_mhz && (!enough || rate < enough))
            enough = rate;
    }
    return enough ? enough : fastest;
}

static uint32_t time_to(uint64_t deadline, uint64_t now)
{
    if (deadline <= now)
        return 0;
    return deadline - now >= UINT32_MAX ? UINT32_MAX - 1 : (uint32_t)(deadline - now);
}

uint32_t uke_ssc_wait_ms(const UkeSsc *session, uint64_t now)
{
    if (!session->port)
        return UINT32_MAX;
    if (session->renew_pending || now < session->retry_at)
        return time_to(session->retry_at, now);
    if (session->pending.id)
        return time_to(session->pending.deadline, now);
    uint32_t wait = UINT32_MAX;
    for (unsigned kind = 0; kind < UKE_SSC_SENSOR_COUNT; ++kind) {
        const UkeSscSensor *s = &session->sensors[kind];
        if (s->ready) {
            if (s->active_rate != selected_rate(&s->attrs, s->interval_us))
                return 0;
        } else {
            const uint32_t retry = time_to(s->retry_at, now);
            if (retry < wait)
                wait = retry;
        }
    }
    return wait;
}

static void request(UkeSsc *session, UkeSscKind kind, enum uke_ssc_command command,
                    uint32_t rate, uint64_t now)
{
    uint8_t wire[UKE_SSC_REQUEST_MAX + 16];
    size_t bytes;
    const bool lookup = command == UKE_SSC_LOOKUP;
    const struct uke_ssc_suid uid = lookup ? lookup_suid : session->sensors[kind].suid;
    if (uke_ssc_encode_request(command, uid, lookup ? descriptions[kind].type : NULL,
                               rate, wire + 12, UKE_SSC_REQUEST_MAX, &bytes)) {
        fault(session, kind, now, UKE_SSC_SENSOR_ERROR);
        return;
    }
    if (session->serial == UINT16_MAX) {
        fault(session, kind, now, UKE_SSC_SENSOR_ERROR);
        return;
    }
    ++session->serial;
    wire[0] = 0;
    put(wire + 1, session->serial, 2);
    put(wire + 3, kRequest, 2);
    put(wire + 5, bytes + 9, 2);
    wire[7] = 1;
    put(wire + 8, bytes + 2, 2);
    put(wire + 10, bytes, 2);
    wire[12 + bytes] = 0x10;
    put(wire + 13 + bytes, 1, 2);
    wire[15 + bytes] = 1; /* libqmi SSC Control: prefer large indications. */
    if (session->send(session->context, session->node, session->port, wire, (uint32_t)bytes + 16)) {
        session->retry_at = now + kSendRetryMs;
        return;
    }
    session->pending = (UkeSscPending){
        .command = command, .kind = kind, .id = session->serial,
        .deadline = now + kTimeoutMs, .rate = rate,
    };
    if (lookup)
        notify(session, kind, UKE_SSC_DISCOVERING, 0);
}

static void unavailable(UkeSsc *session, UkeSscKind kind, uint64_t now, uint32_t detail)
{
    UkeSscSensor *s = &session->sensors[kind];
    s->found = s->ready = false;
    s->retry_at = now + kDiscoveryRetryMs;
    notify(session, kind, UKE_SSC_UNAVAILABLE, detail);
}

void uke_ssc_step(UkeSsc *session, uint64_t now)
{
    if (!session->port || now < session->retry_at)
        return;
    if (session->renew_pending) {
        if (!session->renew || session->renew(session->context)) {
            session->retry_at = now + kRenewDelayMs;
            notify(session, UKE_SSC_ACCEL, UKE_SSC_FAULT, UKE_SSC_RENEW_FAILED);
            return;
        }
        session->renew_pending = false;
        session->serial = 0;
    }
    UkeSscPending *pending = &session->pending;
    if (pending->id) {
        if (now < pending->deadline)
            return;
        if (!pending->ack) {
            fault(session, pending->kind, now, UKE_SSC_ACK_TIMEOUT);
            return;
        }
        unavailable(session, pending->kind, now, pending->command);
        pending->id = 0;
    }
    /* Resolve requested rates and disables ahead of discovery retries. */
    for (unsigned kind = 0; kind < UKE_SSC_SENSOR_COUNT; ++kind) {
        UkeSscSensor *s = &session->sensors[kind];
        if (!s->ready)
            continue;
        const uint32_t wanted = selected_rate(&s->attrs, s->interval_us);
        if (s->active_rate == wanted)
            continue;
        request(session, kind, s->active_rate ? UKE_SSC_DISABLE : UKE_SSC_STREAM,
                s->active_rate ? 0 : wanted, now);
        return;
    }
    for (unsigned kind = 0; kind < UKE_SSC_SENSOR_COUNT; ++kind) {
        UkeSscSensor *s = &session->sensors[kind];
        if (!s->ready && now >= s->retry_at) {
            request(session, kind, s->found ? UKE_SSC_ATTRIBUTES : UKE_SSC_LOOKUP, 0, now);
            return;
        }
    }
}

static void publish(UkeSsc *session, UkeSscKind kind, const int64_t xyz[3], uint64_t dsp,
                    uint64_t host)
{
    UkeSscSensor *s = &session->sensors[kind];
    if (!s->interval_us || dsp <= s->last_dsp_ticks || host <= s->last_host_ticks)
        return;
    s->last_dsp_ticks = dsp;
    s->last_host_ticks = host;
    if (session->sample)
        session->sample(session->context, kind, xyz, host);
}

static void complete(UkeSsc *session, uint64_t now)
{
    UkeSscPending *p = &session->pending;
    if (!p->id || !p->ack)
        return;
    const UkeSscKind kind = p->kind;
    UkeSscSensor *s = &session->sensors[kind];
    switch (p->command) {
    case UKE_SSC_LOOKUP:
    case UKE_SSC_ATTRIBUTES:
        if (!p->report)
            return;
        if (!p->found) {
            unavailable(session, kind, now, p->command);
        } else if (p->command == UKE_SSC_LOOKUP) {
            s->found = true;
        } else {
            s->ready = true;
            notify(session, kind, UKE_SSC_READY, s->attrs.rate_count);
        }
        break;
    case UKE_SSC_STREAM:
        s->active_rate = p->rate;
        notify(session, kind, UKE_SSC_STREAMING, rate_mhz(p->rate));
        if (p->report)
            publish(session, kind, p->xyz, p->dsp_ticks, p->host_ticks);
        break;
    case UKE_SSC_DISABLE:
        s->active_rate = 0;
        notify(session, kind, UKE_SSC_READY, s->attrs.rate_count);
        break;
    default:
        break;
    }
    p->id = 0;
}

static void response(UkeSsc *session, uint16_t id, const uint8_t *data, uint32_t length,
                     uint64_t now)
{
    UkeSscPending *p = &session->pending;
    if (!p->id || p->ack || id != p->id)
        return;
    const uint8_t *result = tlv(data, length, 2);
    const uint8_t *error = tlv(data, length, 0x11);
    const uint64_t client = little(tlv(data, length, 0x10), 8);
    if (little(result, 4) || (error && little(error, 4)) ||
        (session->client_known && session->client_id != client)) {
        fault(session, p->kind, now, UKE_SSC_ACK_REJECTED);
        return;
    }
    if (p->report && p->report_client != client)
        p->report = false;
    session->client_known = true;
    session->client_id = client;
    p->ack = true;
    complete(session, now);
}

static bool lookup_report(UkeSsc *session, uint64_t client, uint64_t now)
{
    UkeSscPending *p = &session->pending;
    for (unsigned i = 0; i < session->events.count; ++i) {
        const struct uke_ssc_event *event = &session->events.event[i];
        if (event->message != kLookupEvent)
            continue;
        for (unsigned kind = 0; kind < UKE_SSC_SENSOR_COUNT; ++kind) {
            UkeSscSensor *s = &session->sensors[kind];
            struct uke_ssc_suids suids;
            if (uke_ssc_decode_suids(event->payload, descriptions[kind].type, &suids))
                continue;
            const bool reserved = suids.count == 1 && same_suid(suids.suid[0], lookup_suid);
            const bool single = suids.count == 1 && !reserved;
            const bool waiting = p->id && p->kind == kind && p->command == UKE_SSC_LOOKUP;
            const bool changed = s->found && (!single || !same_suid(s->suid, suids.suid[0]));
#ifdef KERNEL
            if (waiting || changed)
                printf("UKE SSC: lookup type=%s count=%u reserved=%u\n",
                       descriptions[kind].type, suids.count, (unsigned)reserved);
#endif
            if (changed) {
                fault(session, kind, now, UKE_SSC_SENSOR_ERROR);
                return false;
            }
            if (!waiting)
                continue;
            p->report = true;
            p->found = single;
            p->report_client = client;
            if (single)
                s->suid = suids.suid[0];
        }
    }
    return true;
}

static bool sample_values(const struct uke_ssc_event *event, int64_t xyz[3])
{
    struct uke_ssc_sample sample;
    if (uke_ssc_decode_sample(event->payload, 3, &sample) || !sample.status)
        return false;
    for (unsigned i = 0; i < 3; ++i)
        if (uke_ssc_fixed(sample.value[i], 1000000, &xyz[i]))
            return false;
    return true;
}

static bool sensor_report(UkeSsc *session, UkeSscKind kind, uint64_t client,
                          uint64_t now, uint64_t host)
{
    UkeSscSensor *s = &session->sensors[kind];
    UkeSscPending *p = &session->pending;
    const bool waiting = p->id && p->kind == kind;
    const bool enabling = waiting && p->command == UKE_SSC_STREAM;
    const bool stopping = waiting && p->command == UKE_SSC_DISABLE;
    uint64_t latest = s->last_dsp_ticks;
    int64_t newest[3];
    bool have_sample = false;
    for (unsigned i = 0; i < session->events.count; ++i) {
        const struct uke_ssc_event *event = &session->events.event[i];
        if (event->message == kErrorEvent) {
            fault(session, kind, now, UKE_SSC_SENSOR_ERROR);
            return false;
        }
        if (event->message == kAttributesEvent) {
            if (enabling)
                p->report = false;
            struct uke_ssc_attributes attrs = {0};
            const int decoded = uke_ssc_decode_attributes(event->payload, descriptions[kind].type,
                                                          descriptions[kind].api, &attrs);
            const bool valid = !decoded &&
                attrs.available && attrs.physical && !attrs.hlos_incompatible && !attrs.stream_type &&
                selected_rate(&attrs, 1000000);
            const bool querying = waiting && p->command == UKE_SSC_ATTRIBUTES;
#ifdef KERNEL
            if (querying || s->ready)
                printf("UKE SSC: attributes type=%s rc=%d accepted=%u available=%u physical=%u "
                       "hlos_incompatible=%u stream_type=%u rates=%u name=%s\n",
                       descriptions[kind].type, decoded, (unsigned)valid, (unsigned)attrs.available,
                       (unsigned)attrs.physical, (unsigned)attrs.hlos_incompatible, attrs.stream_type,
                       attrs.rate_count, attrs.name[0] ? attrs.name : "-");
#endif
            if (querying) {
                p->report = true;
                p->report_client = client;
                p->found = valid;
                if (valid)
                    s->attrs = attrs;
            } else if (s->ready) {
                /* A replacement must be reconciled with the negotiated rate and identity. */
                fault(session, kind, now, UKE_SSC_SENSOR_ERROR);
                return false;
            }
            continue;
        }
        int64_t xyz[3];
        if (event->message != kSampleEvent || !s->ready || stopping ||
            event->ticks <= latest || !sample_values(event, xyz))
            continue;
        latest = event->ticks;
        memcpy(newest, xyz, sizeof(newest));
        have_sample = true;
    }
    /* One host receipt can carry several DSP samples. Publish the newest at the
     * real receipt time until an ADSP-to-host clock correlation is available. */
    if (have_sample && enabling && (!p->report || latest > p->dsp_ticks)) {
        p->report = true;
        p->report_client = client;
        p->dsp_ticks = latest;
        p->host_ticks = host;
        memcpy(p->xyz, newest, sizeof(p->xyz));
    } else if (have_sample && s->active_rate) {
        publish(session, kind, newest, latest, host);
    }
    return true;
}

void uke_ssc_receive(UkeSsc *session, uint32_t node, uint32_t port,
                     const uint8_t *data, uint32_t length, uint64_t now, uint64_t host)
{
    if (!port || node != session->node || port != session->port ||
        session->renew_pending || !data || !length)
        return;
    if (session->pending.id && now >= session->pending.deadline)
        return;
    uint16_t id;
    const bool is_response = data[0] == kResponse;
    if (uke_ssc_qmi_validate((struct uke_ssc_view){data, length}, is_response, &id))
        return;
    if (is_response) {
        response(session, id, data, length, now);
        return;
    }
    const uint64_t client = little(tlv(data, length, 1), 8);
    if (session->client_known && session->client_id != client)
        return;
    const uint8_t *payload = tlv(data, length, 2);
    const struct uke_ssc_view wire = {payload + 2, little(payload, 2)};
    if (!uke_ssc_decode_events(wire, lookup_suid, &session->events)) {
        if (!lookup_report(session, client, now))
            return;
    } else if (session->client_known) {
        for (unsigned kind = 0; kind < UKE_SSC_SENSOR_COUNT; ++kind) {
            const UkeSscSensor *s = &session->sensors[kind];
            if (s->found && !uke_ssc_decode_events(wire, s->suid, &session->events) &&
                !sensor_report(session, kind, client, now, host))
                return;
        }
    }
    complete(session, now);
}
