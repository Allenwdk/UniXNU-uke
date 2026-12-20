/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Wn8030.h"

static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static void put_le16(uint8_t *p, uint32_t v) {p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);}
static void put_le32(uint8_t *p, uint32_t v) {put_le16(p, v); put_le16(p + 2, v >> 16);}
static void put_be32(uint8_t *p, uint32_t v) {p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;}
static void zero(uint8_t *p, uint32_t n) {for (uint32_t i = 0; i < n; ++i) p[i] = 0;}
/* A 12-bit two's complement value. */
static int16_t sext12(uint32_t v) {v &= 0xfffu; return (int16_t)(v & 0x800u ? (int32_t)v - 0x1000 : (int32_t)v);}

static uint8_t wn8030_sum8(const uint8_t *bytes, uint32_t length)
{
    uint8_t sum = 0;
    for (uint32_t i = 0; i < length; ++i) sum = (uint8_t)(sum + bytes[i]);
    return sum;
}

static uint32_t wn8030_sum32(const uint8_t *bytes, uint32_t length)
{
    uint32_t sum = 0;
    for (uint32_t i = 0; i < length; i += 4) {
        uint32_t word = 0;
        for (uint32_t k = 0; k < 4 && i + k < length; ++k) word |= (uint32_t)bytes[i + k] << (8 * k);
        sum += word;
    }
    return sum;
}

uint32_t wn8030_control(uint8_t out[1 + WN8030_COMMAND_BYTES], uint8_t command, const uint8_t *payload, uint8_t length)
{
    if (length > WN8030_COMMAND_BYTES - 9u || (length && !payload)) return 0;
    uint8_t *f = out + 1;
    out[0] = WN8030_REG_READ;
    zero(f, WN8030_COMMAND_BYTES);
    f[0] = 0x32; f[2] = 0x4e; f[3] = 0x31; f[4] = 0x80; f[5] = 0x38;
    f[6] = command; f[7] = length;
    for (uint32_t i = 0; i < length; ++i) f[8 + i] = payload[i];
    f[8 + length] = wn8030_sum8(f + 2, 6u + length);
    return 1 + WN8030_COMMAND_BYTES;
}

uint32_t wn8030_version_command(uint8_t out[1 + WN8030_COMMAND_BYTES])
{
    /* MCU-directed query, distinct from commands forwarded to the cover. */
    static const uint8_t header[] = {WN8030_REG_READ, 0x32, 0, 0x4f, 0x30, 0x80, 0x18, 0x01, 0};
    zero(out, 1 + WN8030_COMMAND_BYTES);
    for (unsigned i = 0; i < sizeof header; ++i) out[i] = header[i];
    out[sizeof header] = wn8030_sum8(out + 3, sizeof header - 3);
    return 1 + WN8030_COMMAND_BYTES;
}

uint32_t wn8030_auth_command(uint8_t out[1 + WN8030_COMMAND_BYTES], uint8_t command,
                             const uint8_t *payload, uint8_t length)
{
    if (!((command == 0x31 && length == 6) || (command == 0x32 && length == 20) ||
          (command == 0x33 && length == 16))) return 0;
    const uint32_t n = wn8030_control(out, command, payload, length);
    if (!n) return 0;
    out[3] = 0x4f; /* Auth route, not the 0x4e controller-setting route. */
    out[9 + length] = wn8030_sum8(out + 3, 6u + length);
    return n;
}

int wn8030_image_check(const uint8_t *image, uint32_t size, uint32_t *code_size)
{
    static const char magic[7] = {'N', 'A', 'N', 'O', ' ', 'I', 'C'};
    if (!image || size < WN8030_IMAGE_MIN) return -1;
    const uint8_t *h = image + WN8030_IMAGE_HEADER;
    for (unsigned i = 0; i < sizeof magic; ++i) if (h[i] != (uint8_t)magic[i]) return -2;
    const uint32_t code = le32(h + 48);
    if (!code || code > 0x10000u || code > size - WN8030_IMAGE_CODE) return -3;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < code; ++i) sum += image[WN8030_IMAGE_CODE + i];
    if (sum != le32(h + 52)) return -4;
    if (code_size) *code_size = code;
    return 0;
}

uint32_t wn8030_header_command(uint8_t out[1 + WN8030_HEADER_COMMAND_BYTES], const uint8_t *image, uint32_t code_size)
{
    const uint8_t *h = image + WN8030_IMAGE_HEADER;
    uint8_t *c = out + 1;
    out[0] = WN8030_REG_WRITE;
    zero(c, WN8030_HEADER_COMMAND_BYTES);
    c[0] = 0x06;
    for (unsigned i = 0; i < 7; ++i) c[1 + i] = h[i];
    put_le16(c + 8, 0x8140);                  /* the chip id the boot ROM expects */
    put_le32(c + 10, 0x2345);                 /* code source */
    put_le32(c + 14, 0x40);                   /* code destination */
    put_le32(c + 18, code_size);
    for (unsigned i = 0; i < 4; ++i) c[22 + i] = h[21 + i];   /* entry point */
    for (unsigned i = 0; i < 4; ++i) c[26 + i] = h[25 + i];   /* product and vendor id */
    c[30] = h[29]; c[31] = h[30];             /* version */
    put_le32(c + 53, wn8030_sum32(image + WN8030_IMAGE_CODE, code_size));
    c[64] = wn8030_sum8(c + 1, 63);
    return 1 + WN8030_HEADER_COMMAND_BYTES;
}

uint32_t wn8030_data_command(uint8_t out[1 + WN8030_DATA_COMMAND_BYTES], const uint8_t *image, uint32_t code_size, uint32_t offset,
                             uint32_t *next)
{
    if (offset >= code_size) return 0;
    const uint32_t n = code_size - offset < WN8030_DATA_CHUNK ? code_size - offset : WN8030_DATA_CHUNK;
    uint8_t *c = out + 1;
    out[0] = WN8030_REG_WRITE;
    zero(c, WN8030_DATA_COMMAND_BYTES);
    c[0] = 0x07;
    put_be32(c + 1, offset);
    put_be32(c + 5, n);
    for (uint32_t i = 0; i < n; ++i) c[9 + i] = image[WN8030_IMAGE_CODE + offset + i];
    if (next) *next = offset + n;
    return 1 + WN8030_DATA_COMMAND_BYTES;
}

static int vendor_report(const uint8_t *report, unsigned length, Wn8030Frame *out)
{
    if (length < 12 || report[2] != 0x38 || report[3] != 0x80) return Wn8030Other;
    switch (report[4]) {
    case WN8030_MSG_KEYBOARD_SLEEP:
        if (report[5] != 1) return Wn8030Other;
        out->value = report[6];
        return Wn8030KeyboardSleep;
    case WN8030_CMD_BACKLIGHT:
        if (report[5] != 1 || report[6] > WN8030_BACKLIGHT_MAX) return Wn8030Other;
        out->value = report[6];
        return Wn8030BacklightLevel;
    case WN8030_MSG_COMMAND_RESULT:
        if (report[5] != WN8030_CMD_BACKLIGHT) return Wn8030Other;
        out->value = report[7];
        return Wn8030BacklightResult;
    case 0x64:
        if (report[5] != 6) return Wn8030Other;
        /* Left-aligned signed 12-bit values, rotated into the tablet axes. */
        out->x = sext12((uint32_t)report[7] << 4 | report[6] >> 4);
        out->y = (int16_t)-sext12((uint32_t)report[9] << 4 | report[8] >> 4);
        out->z = (int16_t)-sext12((uint32_t)report[11] << 4 | report[10] >> 4);
        return Wn8030Accel;
    case 0xa2:
        if (!(report[9] & 1u)) out->attached = 0;
        else if (report[9] & 2u) out->attached = 1;
        return Wn8030Attach;
    case 0x24: return Wn8030AuthRequest;
    case 0x31: return length >= 24 ? Wn8030AuthInit : Wn8030Other;
    case 0x32: return length >= 38 ? Wn8030AuthChallenge : Wn8030Other;
    default: return Wn8030Other;
    }
}

int wn8030_next(const uint8_t frame[WN8030_FRAME_BYTES], unsigned *cursor, Wn8030Frame *out)
{
    *out = (Wn8030Frame){.attached = -1};
    if ((frame[0] & 0x7fu) != 0x57 || !frame[2] || *cursor >= WN8030_FRAME_BYTES)
        return Wn8030Invalid;

    const unsigned offset = *cursor < 3 ? 3 : *cursor;
    const unsigned available = WN8030_FRAME_BYTES - offset;
    const uint8_t *report = frame + offset;
    unsigned wire = 0, hid = 0;
    int kind = Wn8030Other;
    switch (report[0]) {
    case WN8030_MOUSE_ID:    wire = hid = WN8030_MOUSE_REPORT;    kind = Wn8030Mouse; break;
    case WN8030_KEYBOARD_ID: wire = hid = WN8030_KEYBOARD_REPORT; kind = Wn8030Keyboard; break;
    case WN8030_CONSUMER_ID: wire = 5; hid = WN8030_CONSUMER_REPORT; kind = Wn8030Consumer; break;
    case WN8030_TOUCHPAD_ID: wire = hid = WN8030_TOUCHPAD_REPORT; kind = Wn8030Touchpad; break;
    case 0x22: wire = 16; break;
    case 0x23: wire = 32; break;
    case 0x24: case 0x26: wire = available; break;
    }
    /* The fixed-size read may have stale data after the end marker. */
    if (!wire || wire > available) {
        *cursor = WN8030_FRAME_BYTES;
        return Wn8030Invalid;
    }
    *cursor = offset + wire;
    out->record = report;
    out->wire_length = wire;
    if (hid) {
        out->report = report;
        out->length = hid;
    } else {
        kind = vendor_report(report, wire, out);
    }
    return out->kind = kind;
}

void wn8030_keyboard_report(uint16_t *held, const uint8_t in[WN8030_KEYBOARD_REPORT],
                           uint8_t out[WN8030_KEYBOARD_REPORT])
{
    for (unsigned i = 0; i < WN8030_KEYBOARD_REPORT; ++i) out[i] = in[i];
    /* Rollover keeps the previous Fn state until the next complete report. */
    for (unsigned i = 3; i < WN8030_KEYBOARD_REPORT; ++i)
        if (in[i] >= 1 && in[i] <= 3) return;

    const uint8_t fn = in[1] & 0x10u;
    uint16_t present = 0;
    for (unsigned i = 3; i < WN8030_KEYBOARD_REPORT; ++i) {
        const uint8_t key = in[i];
        unsigned slot;
        if (key >= 0x1e && key <= 0x27) slot = key - 0x1e;
        else if (key >= 0x2d && key <= 0x2e) slot = key - 0x2d + 10;
        else continue;

        const uint16_t bit = (uint16_t)(1u << slot);
        present |= bit;
        if (fn || (*held & bit)) {
            *held |= bit;
            out[i] = (uint8_t)(0x3a + slot);
        }
    }
    *held &= present;
    if (*held) out[1] &= (uint8_t)~0x10u;
}

unsigned wn8030_touchpad_report(const uint8_t in[WN8030_TOUCHPAD_REPORT],
                               uint8_t out[WN8030_TOUCHPAD_REPORT])
{
    for (unsigned i = 0; i < WN8030_TOUCHPAD_REPORT; ++i) out[i] = in[i];
    if (out[20] > WN8030_TOUCHPAD_FINGERS) out[20] = WN8030_TOUCHPAD_FINGERS;

    unsigned lifted = 0;
    for (unsigned i = 0; i < WN8030_TOUCHPAD_FINGERS; ++i) {
        uint8_t *contact = out + 2 + 6 * i;
        const uint32_t x = contact[2] | (uint32_t)contact[3] << 8;
        const uint32_t y = contact[4] | (uint32_t)contact[5] << 8;
        put_le16(contact + 2, x <= WN8030_TOUCHPAD_X_MAX ? x : WN8030_TOUCHPAD_X_MAX);
        put_le16(contact + 4, y <= WN8030_TOUCHPAD_Y_MAX ? WN8030_TOUCHPAD_Y_MAX - y : 0);
        /* Do not drop flattened fingers as palms while the physical click dome is pressed. */
        if (!(in[1] & 0x03u) && (contact[0] & 1u) && !(contact[0] & 4u)) {
            contact[0] &= (uint8_t)~3u;
            ++lifted;
        }
    }
    return lifted;
}

void wn8030_release_reports(uint8_t keyboard[WN8030_KEYBOARD_REPORT],
                            uint8_t consumer[WN8030_CONSUMER_REPORT],
                            uint8_t touchpad[WN8030_TOUCHPAD_REPORT])
{
    zero(keyboard, WN8030_KEYBOARD_REPORT);
    zero(consumer, WN8030_CONSUMER_REPORT);
    zero(touchpad, WN8030_TOUCHPAD_REPORT);
    keyboard[0] = WN8030_KEYBOARD_ID;
    consumer[0] = WN8030_CONSUMER_ID;
    touchpad[0] = WN8030_TOUCHPAD_ID;
}
