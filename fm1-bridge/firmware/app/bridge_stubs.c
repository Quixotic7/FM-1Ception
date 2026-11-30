#include <stdint.h>

void usb_audio_stop(void) {}

void usb_audio_start(uint32_t rate)
{
    (void)rate;
}

void usb_audio_taken(void) {}

void usb_audio_stalled(void) {}

uint32_t usb_audio_packet(uint32_t *out)
{
    (void)out;
    return 0;
}

void midictl_message(const uint8_t *msg, uint32_t len)
{
    (void) msg;
    (void) len;
}

void midictl_realtime(uint8_t b) { (void) b; }

void midictl_song_position(uint16_t beats) { (void) beats; }

void midictl_clock_at(uint32_t tick) { (void) tick; }