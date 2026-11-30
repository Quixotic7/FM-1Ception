#pragma once
#include <stdint.h>

int bridge_screen_sysex(const uint8_t *msg, uint32_t len);
int bridge_screen_active(void);
