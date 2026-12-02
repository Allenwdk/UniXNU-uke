/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UKE_SSC_H
#define UKE_SSC_H

#include "UkeSscProtocol.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { UKE_SSC_SERVICE = 400 };
typedef enum { UKE_SSC_ACCEL, UKE_SSC_GYRO, UKE_SSC_SENSOR_COUNT } UkeSscKind;
typedef enum {
    UKE_SSC_DOWN,
    UKE_SSC_DISCOVERING,
    UKE_SSC_READY,
    UKE_SSC_STREAMING,
    UKE_SSC_UNAVAILABLE,
    UKE_SSC_FAULT,
} UkeSscState;
enum {
    UKE_SSC_ACK_TIMEOUT = 1,
    UKE_SSC_ACK_REJECTED,
    UKE_SSC_SENSOR_ERROR,
    UKE_SSC_RENEW_FAILED,
};

typedef int (*UkeSscSend)(void *context, uint32_t node, uint32_t port,
                          const uint8_t *data, uint32_t length);
typedef int (*UkeSscRenew)(void *context);
/* XYZ are millionths of m/s^2 (acceleration) or rad/s (angular velocity). */
typedef void (*UkeSscSample)(void *context, UkeSscKind kind,
                             const int64_t xyz[3], uint64_t host_ticks);
/* READY detail is the rate count; STREAMING detail is the selected rate in mHz. */
typedef void (*UkeSscStateChanged)(void *context, UkeSscKind kind,
                                   UkeSscState state, uint32_t detail);

typedef struct {
    uint32_t interval_us, active_rate;
    uint64_t last_dsp_ticks, last_host_ticks, retry_at;
    struct uke_ssc_suid suid;
    struct uke_ssc_attributes attrs;
    bool found, ready;
} UkeSscSensor;

typedef struct {
    enum uke_ssc_command command;
    UkeSscKind kind;
    uint16_t id;
    uint64_t deadline;
    uint32_t rate;
    bool ack, report, found;
    uint64_t report_client;
    int64_t xyz[3];
    uint64_t dsp_ticks, host_ticks;
} UkeSscPending;

typedef struct {
    UkeSscSend send;
    UkeSscRenew renew;
    UkeSscSample sample;
    UkeSscStateChanged state;
    void *context;
    uint32_t node, port;
    uint64_t client_id, retry_at;
    uint16_t serial;
    bool client_known, used_peer, renew_pending;
    UkeSscPending pending;
    UkeSscSensor sensors[UKE_SSC_SENSOR_COUNT];
    struct uke_ssc_events events;
} UkeSsc;

/* All entry points and callbacks belong to one serialized transport thread. */
void uke_ssc_init(UkeSsc *session, UkeSscSend send, UkeSscRenew renew,
                  UkeSscSample sample, UkeSscStateChanged state, void *context);
/* Supply the unique advertised SSC endpoint, or zero to invalidate it. */
void uke_ssc_peer(UkeSsc *session, uint32_t node, uint32_t port, uint64_t now_ms);
void uke_ssc_set_interval(UkeSsc *session, UkeSscKind kind, uint32_t interval_us);
const char *uke_ssc_sensor_name(const UkeSsc *session, UkeSscKind kind);
/* Zero means work is ready; UINT32_MAX means no timer is required. */
uint32_t uke_ssc_wait_ms(const UkeSsc *session, uint64_t now_ms);
void uke_ssc_step(UkeSsc *session, uint64_t now_ms);
void uke_ssc_receive(UkeSsc *session, uint32_t node, uint32_t port,
                     const uint8_t *data, uint32_t length,
                     uint64_t now_ms, uint64_t host_ticks);

#ifdef __cplusplus
}
#endif

#endif
