/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef WN8030_H
#define WN8030_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WN8030_ADDRESS 0x4cu
#define WN8030_REG_READ 0x4cu
#define WN8030_REG_WRITE 0x5cu      /* boot ROM only */
#define WN8030_FRAME_BYTES 68u
#define WN8030_COMMAND_BYTES 66u   /* after the register byte */
#define WN8030_BOOT_ID 0xc8u
#define WN8030_ROM_ID 0x04u
#define WN8030_ROM_STATE 0x05u
#define WN8030_ROM_VERIFY 0x08u
#define WN8030_ROM_BOOT 0x09u
enum { Wn8030RomIdle = 0, Wn8030RomHeader = 1, Wn8030RomVerified = 3 };

#define WN8030_IMAGE_HEADER 0x7fc0u
#define WN8030_IMAGE_CODE 0x8000u
#define WN8030_IMAGE_MIN 0xa000u
#define WN8030_HEADER_COMMAND_BYTES 65u
#define WN8030_DATA_COMMAND_BYTES 512u
#define WN8030_DATA_CHUNK 503u

#define WN8030_CMD_TOUCHPAD 0x21u
#define WN8030_CMD_BACKLIGHT 0x23u
#define WN8030_CMD_KEYBOARD_POWER 0x25u
#define WN8030_MSG_KEYBOARD_SLEEP 0x28u
#define WN8030_CMD_INDICATOR 0x2eu
#define WN8030_MSG_COMMAND_RESULT 0xf0u
#define WN8030_LED_CAPS_ON 0xfdu
#define WN8030_LED_CAPS_OFF 0xfcu
#define WN8030_LED_MIC_ON 0xf7u
#define WN8030_LED_MIC_OFF 0xf3u
#define WN8030_BACKLIGHT_MAX 100u

/* Report lengths include the report ID. Consumer records have two extra
 * bytes in the MCU FIFO; the cover declares one 16-bit HID usage. */
#define WN8030_MOUSE_ID 0x02u
#define WN8030_MOUSE_REPORT 8u
#define WN8030_KEYBOARD_ID 0x05u
#define WN8030_KEYBOARD_REPORT 9u
#define WN8030_CONSUMER_ID 0x06u
#define WN8030_CONSUMER_REPORT 3u
#define WN8030_TOUCHPAD_ID 0x19u
#define WN8030_TOUCHPAD_REPORT 21u
#define WN8030_TOUCHPAD_FINGERS 3u
#define WN8030_TOUCHPAD_X_MAX 3199u
#define WN8030_TOUCHPAD_Y_MAX 2135u
#define WN8030_TOUCHPAD_X_MM 94u
#define WN8030_TOUCHPAD_Y_MM 42u

enum {
    Wn8030Invalid = 0,
    Wn8030Keyboard,
    Wn8030Consumer,
    Wn8030Touchpad,
    Wn8030Attach,
    Wn8030Accel,
    Wn8030AuthRequest,
    Wn8030AuthInit,
    Wn8030AuthChallenge,
    Wn8030Mouse,
    Wn8030Other,
    Wn8030KeyboardSleep,
    Wn8030BacklightLevel,
    Wn8030BacklightResult
};

typedef struct {
    int kind;
    const uint8_t *report;
    uint32_t length;
    int attached;                /* -1: attach pending power, 0: absent, 1: ready */
    int16_t x, y, z;              /* cover accelerometer in 1/256 g */
    uint8_t value;                /* vendor sleep state, LED level, or command result */
    const uint8_t *record;        /* complete validated wire record, including vendor records */
    uint32_t wire_length;
} Wn8030Frame;

uint32_t wn8030_control(uint8_t out[1 + WN8030_COMMAND_BYTES], uint8_t command,
                       const uint8_t *payload, uint8_t length);
uint32_t wn8030_version_command(uint8_t out[1 + WN8030_COMMAND_BYTES]);
uint32_t wn8030_auth_command(uint8_t out[1 + WN8030_COMMAND_BYTES], uint8_t command,
                             const uint8_t *payload, uint8_t length);
int wn8030_image_check(const uint8_t *image, uint32_t size, uint32_t *code_size);
uint32_t wn8030_header_command(uint8_t out[1 + WN8030_HEADER_COMMAND_BYTES],
                              const uint8_t *image, uint32_t code_size);
uint32_t wn8030_data_command(uint8_t out[1 + WN8030_DATA_COMMAND_BYTES],
                            const uint8_t *image, uint32_t code_size, uint32_t offset,
                            uint32_t *next);

/* Set cursor to zero for a new I2C frame. Returns the kind or zero at the
 * padding, an unknown record boundary, or a truncated record. */
int wn8030_next(const uint8_t frame[WN8030_FRAME_BYTES], unsigned *cursor, Wn8030Frame *out);

/* Maps Right Control + the number row to F1–F12 and retains the mapping until
 * the corresponding key is released. Clear held when gating off input. */
void wn8030_keyboard_report(uint16_t *held, const uint8_t in[WN8030_KEYBOARD_REPORT],
                           uint8_t out[WN8030_KEYBOARD_REPORT]);

/* Reports Y in the OS coordinate direction. Contacts marked as palms keep
 * their ID and are reported as lifted. Returns the number lifted. */
unsigned wn8030_touchpad_report(const uint8_t in[WN8030_TOUCHPAD_REPORT],
                               uint8_t out[WN8030_TOUCHPAD_REPORT]);
void wn8030_release_reports(uint8_t keyboard[WN8030_KEYBOARD_REPORT],
                            uint8_t consumer[WN8030_CONSUMER_REPORT],
                            uint8_t touchpad[WN8030_TOUCHPAD_REPORT]);

#ifdef __cplusplus
}
#endif
#endif
