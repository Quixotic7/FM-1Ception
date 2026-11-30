#pragma once
#include <stdint.h>

/* RemoteFM1 (Quixotic7) session over USB-MIDI, so remotefm1.com and FM1VST can use this unit
 * as their panel. Our own screen and panel SysEx keep working until a session starts. */
int remote_fm1_sysex(const uint8_t *msg, uint32_t len);
void remote_fm1_poll(void);
void remote_fm1_event(uint8_t kind, uint8_t id, int value);
void remote_fm1_master(uint32_t adc);
int remote_fm1_active(void);
void remote_fm1_bind_sysex(void);
