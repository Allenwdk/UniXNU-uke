// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
bool uke_keyboard_auth_submit(uint32_t generation, const uint8_t uid[16], const uint8_t meta[4],
                              const uint8_t challenge[16], const uint8_t token[16], const uint8_t *peer);
int uke_keyboard_auth_result(uint32_t generation, uint8_t token[16], bool *mutual);
bool uke_keyboard_auth_random(uint8_t *out, unsigned bytes);
