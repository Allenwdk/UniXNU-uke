/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "QcomQrtr.h"

enum { Local = 1, Remote = 2, Client = 0x5000, Server = 0x7000 };

static uint32_t sent[13];
static unsigned sends, received;
static int refuse;

static int send_packet(void *context, const uint8_t *wire, uint32_t bytes)
{
    (void)context;
    assert(bytes <= sizeof sent && bytes % 4 == 0);
    for (uint32_t i = 0; i < bytes; i += 4)
        sent[i / 4] = wire[i] | (uint32_t)wire[i + 1] << 8 |
                      (uint32_t)wire[i + 2] << 16 | (uint32_t)wire[i + 3] << 24;
    ++sends;
    return refuse;
}

static void receive_packet(void *context, QcomQrtr *qrtr, uint32_t local, uint32_t node,
                           uint32_t port, const uint8_t *data, uint32_t bytes)
{
    (void)context;
    (void)qrtr;
    assert(local == Client || local == Client + 1);
    assert(node == Remote && port == Server);
    assert(bytes == 1 && data[0] == 0x42);
    ++received;
}

static void inject(QcomQrtr *qrtr, const uint32_t *words, unsigned count)
{
    uint8_t wire[52];
    assert(count * 4 <= sizeof wire);
    for (unsigned i = 0; i < count; ++i)
        for (unsigned byte = 0; byte < 4; ++byte)
            wire[i * 4 + byte] = (uint8_t)(words[i] >> (8 * byte));
    assert(qcom_qrtr_receive(qrtr, wire, count * 4) == 0);
}

int main(void)
{
    QcomQrtr qrtr;
    qcom_qrtr_init(&qrtr, Local, send_packet, NULL);
    assert(qcom_qrtr_add_client(&qrtr, Client, receive_packet, NULL) == 0);
    const uint32_t hello[] = {1, QCOM_QRTR_HELLO, Remote, QCOM_QRTR_PORT_CTRL, 0, 4,
                              Local, QCOM_QRTR_PORT_CTRL, QCOM_QRTR_HELLO};
    inject(&qrtr, hello, sizeof hello / sizeof *hello);
    assert(qrtr.hello_received && sends == 1);

    uint32_t data[] = {1, QCOM_QRTR_DATA, Remote, Server, 1, 1, Local, Client, 0x42};
    inject(&qrtr, data, sizeof data / sizeof *data);
    assert(received == 1 && qrtr.resumes_sent == 1);
    assert(sent[1] == QCOM_QRTR_RESUME_TX && sent[3] == Client &&
           sent[6] == Remote && sent[7] == Server && sent[9] == Local && sent[10] == Client);
    data[6] = 7;
    inject(&qrtr, data, sizeof data / sizeof *data);
    assert(received == 1);
    data[6] = Local;

    refuse = 1;
    assert(qcom_qrtr_rebind_client(&qrtr, Client, Client + 1) < 0);
    refuse = 0;
    inject(&qrtr, data, sizeof data / sizeof *data);
    assert(received == 2);
    assert(qcom_qrtr_rebind_client(&qrtr, Client, Client + 1) == 0);
    assert(sent[1] == QCOM_QRTR_DEL_CLIENT && sent[3] == Client &&
           sent[6] == QCOM_QRTR_NODE_BROADCAST && sent[9] == Local && sent[10] == Client);
    inject(&qrtr, data, sizeof data / sizeof *data);
    assert(received == 2);
    data[7] = Client + 1;
    inject(&qrtr, data, sizeof data / sizeof *data);
    assert(received == 3);
    return 0;
}
