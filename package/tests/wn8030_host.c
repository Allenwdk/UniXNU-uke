/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../Wn8030.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_fifo(void)
{
    uint8_t fifo[WN8030_FRAME_BYTES] = {0xd7, 0, 0x39};
    const uint8_t keyboard[] = {5, 0, 0, 4, 5, 6, 7, 8, 9};
    const uint8_t consumer[] = {6, 0xe9, 0, 0xa5, 0x04};
    const uint8_t touchpad[WN8030_TOUCHPAD_REPORT] = {0x19};
    const uint8_t mouse[WN8030_MOUSE_REPORT] = {2, 1, 1};
    const uint8_t attach[] = {0x22, 0, 0x38, 0x80, 0xa2, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0};
    memcpy(fifo + 3, keyboard, sizeof keyboard);
    memcpy(fifo + 12, consumer, sizeof consumer);
    memcpy(fifo + 17, touchpad, sizeof touchpad);
    memcpy(fifo + 38, mouse, sizeof mouse);
    memcpy(fifo + 46, attach, sizeof attach);
    fifo[63] = 5; /* stale bytes after the zero end marker */

    unsigned cursor = 0;
    Wn8030Frame report;
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Keyboard);
    assert(report.length == sizeof keyboard && !memcmp(report.report, keyboard, sizeof keyboard));
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Consumer);
    assert(cursor == 17 && report.length == 3 && !memcmp(report.report, consumer, 3));
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Touchpad && report.length == sizeof touchpad);
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Mouse && report.length == sizeof mouse);
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Attach && report.attached == 1);
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Invalid);

    cursor = 46;
    fifo[55] = 2; /* physically gone, power bit still set */
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Attach && report.attached == 0);
    cursor = 46;
    fifo[55] = 1; /* attached, waiting for power */
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Attach && report.attached == -1);
    cursor = 63;
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Invalid);
    cursor = 0;
    fifo[0] = 0;
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Invalid);
}

static void test_backlight_feedback(void)
{
    uint8_t fifo[WN8030_FRAME_BYTES] = {0x57, 0, 0x39};
    const uint8_t asleep[16] = {0x22, 0, 0x38, 0x80, 0x28, 1, 0};
    const uint8_t awake[16] = {0x22, 0, 0x38, 0x80, 0x28, 1, 1};
    const uint8_t level[16] = {0x22, 0, 0x38, 0x80, 0x23, 1, 65};
    const uint8_t result[16] = {0x22, 0, 0x38, 0x80, 0xf0, 0x23, 1, 3};
    memcpy(fifo + 3, asleep, sizeof asleep);
    memcpy(fifo + 19, awake, sizeof awake);
    memcpy(fifo + 35, level, sizeof level);
    memcpy(fifo + 51, result, sizeof result);

    unsigned cursor = 0;
    Wn8030Frame report;
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030KeyboardSleep && report.value == 0);
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030KeyboardSleep && report.value == 1);
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030BacklightLevel && report.value == 65);
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030BacklightResult && report.value == 3);

    cursor = 3;
    fifo[8] = 0; /* Missing sleep-state payload. */
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Other);
    cursor = 35;
    fifo[41] = 101;
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Other);
    fifo[41] = 65;
    cursor = 35;
    fifo[37] = 0x18; /* MCU route rather than the keyboard route. */
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Other);
    cursor = 51;
    fifo[56] = 0x25; /* Result for a different command. */
    assert(wn8030_next(fifo, &cursor, &report) == Wn8030Other);
}

static void test_fn_layer(void)
{
    uint16_t held = 0;
    uint8_t input[WN8030_KEYBOARD_REPORT] = {5, 0x12, 0, 0x1e, 0x2e, 0x04};
    uint8_t output[WN8030_KEYBOARD_REPORT];
    wn8030_keyboard_report(&held, input, output);
    assert(held == 0x801 && output[1] == 2 && output[3] == 0x3a && output[4] == 0x45 && output[5] == 4);
    input[1] = 0;
    wn8030_keyboard_report(&held, input, output);
    assert(held == 0x801 && output[3] == 0x3a && output[4] == 0x45);
    input[3] = 1;
    wn8030_keyboard_report(&held, input, output);
    assert(held == 0x801 && output[3] == 1);
    memset(input + 3, 0, sizeof input - 3);
    wn8030_keyboard_report(&held, input, output);
    assert(!held && output[3] == 0 && output[4] == 0);
    input[3] = 0x1e;
    wn8030_keyboard_report(&held, input, output);
    assert(output[3] == 0x1e);
}

static void test_touchpad(void)
{
    const uint8_t input[WN8030_TOUCHPAD_REPORT] = {
        0x19, 1, 7, 17, 0x7f, 0x0c, 0x57, 0x08,
        7, 9, 3, 2, 0, 0, 3, 12, 0xff, 0xff, 0x56, 0x08, 3,
    };
    uint8_t output[WN8030_TOUCHPAD_REPORT];
    assert(wn8030_touchpad_report(input, output) == 1);
    assert(output[1] == 1 && output[2] == 7 && output[3] == 17 && output[6] == 0 && output[7] == 0);
    assert(output[10] == 3 && output[11] == 2 && output[12] == 0x57 && output[13] == 0x08);
    assert(output[14] == 0 && output[15] == 12 && output[16] == 0x7f && output[17] == 0x0c);
    assert(output[18] == 1 && output[20] == 3);

    uint8_t keyboard[WN8030_KEYBOARD_REPORT], consumer[WN8030_CONSUMER_REPORT];
    wn8030_release_reports(keyboard, consumer, output);
    assert(keyboard[0] == 5 && consumer[0] == 6 && output[0] == 0x19);
    for (unsigned i = 1; i < sizeof output; ++i) assert(!output[i]);
}

static void test_control(void)
{
    uint8_t output[1 + WN8030_COMMAND_BYTES];
    const uint8_t on = 1;
    const uint8_t expected[] = {0x4c, 0x32, 0, 0x4e, 0x31, 0x80, 0x38, 0x25, 1, 1, 0x5e};
    assert(wn8030_control(output, WN8030_CMD_KEYBOARD_POWER, &on, 1) == sizeof output);
    assert(!memcmp(output, expected, sizeof expected));
    for (unsigned i = sizeof expected; i < sizeof output; ++i) assert(!output[i]);
    assert(!wn8030_control(output, WN8030_CMD_KEYBOARD_POWER, NULL, 1));
    const uint8_t version[] = {0x4c, 0x32, 0, 0x4f, 0x30, 0x80, 0x18, 0x01, 0, 0x18};
    assert(wn8030_version_command(output) == sizeof output && !memcmp(output, version, sizeof version));
}

static void test_firmware(const char *path)
{
    FILE *file = fopen(path, "rb");
    assert(file);
    uint8_t *image = malloc(82740);
    assert(image && fread(image, 1, 82740, file) == 82740 && fgetc(file) == EOF);
    fclose(file);

    uint32_t code = 0;
    assert(!wn8030_image_check(image, 82740, &code) && code == 49972);
    uint8_t header[1 + WN8030_HEADER_COMMAND_BYTES];
    assert(wn8030_header_command(header, image, code) == sizeof header);
    assert(header[0] == 0x5c && header[1] == 6 && !memcmp(header + 2, "NANO IC", 7));
    assert(header[9] == 0x40 && header[10] == 0x81 && header[19] == 0x34 && header[20] == 0xc3);

    uint8_t packet[1 + WN8030_DATA_COMMAND_BYTES];
    uint32_t offset = 0;
    while (offset < code) {
        uint32_t next;
        assert(wn8030_data_command(packet, image, code, offset, &next) == sizeof packet);
        assert(packet[0] == 0x5c && packet[1] == 7 && next > offset && next <= code);
        assert(!memcmp(packet + 10, image + WN8030_IMAGE_CODE + offset, next - offset));
        offset = next;
    }
    assert(!wn8030_data_command(packet, image, code, code, NULL));
    image[WN8030_IMAGE_CODE] ^= 1;
    assert(wn8030_image_check(image, 82740, NULL) == -4);
    free(image);
}

int main(int argc, char **argv)
{
    test_fifo();
    test_backlight_feedback();
    test_fn_layer();
    test_touchpad();
    test_control();
    if (argc == 2) test_firmware(argv[1]);
    puts("WN8030 FIFO, keyboard, touchpad and command tests passed");
    return 0;
}
