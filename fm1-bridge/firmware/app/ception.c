/* Ception SysEx (F0 7D 43 42 …) — phase 0: HELLO only. Vault on flash follows vault.rs later. */
#include "ception.h"
#include "ception_bridge.h"
#include "drivers/midi_out.h"

static const uint8_t kHdr[] = {0x7d, 'C', 'B', 1};

static void reply(const uint8_t *body, uint32_t n)
{
    uint8_t out[48];
    if (n + 3u > sizeof out)
        return;
    out[0] = 0xf0;
    for (uint32_t i = 0; i < 4u; i++)
        out[1 + i] = kHdr[i];
    for (uint32_t i = 0; i < n; i++)
        out[5 + i] = body[i];
    out[5 + n] = 0xf7;
    midi_out_send(out, 6 + n);
}

int ception_sysex(const uint8_t *msg, uint32_t len)
{
    if (len < 7 || msg[0] != 0xf0 || msg[len - 1] != 0xf7)
        return 0;
    if (msg[1] != kHdr[0] || msg[2] != kHdr[1] || msg[3] != kHdr[2] || msg[4] != kHdr[3])
        return 0;
    const uint8_t op = msg[5];
    if (op == CEPTION_OP_HELLO) {
        const uint8_t body[] = {CEPTION_OP_HELLO, 1, 3}; /* ver, caps: panel stream + OTA delegate */
        reply(body, sizeof body);
        return 1;
    }
    return 1;
}