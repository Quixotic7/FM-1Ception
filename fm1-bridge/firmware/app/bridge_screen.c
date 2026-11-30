/* Host emulator LCD → panel. Big Screen row spans: F0 7D 'F' 'S' 01 … (Shrub row_out). */
#include "bridge_screen.h"
#include "drivers/lcd.h"

static int s_on;

int bridge_screen_active(void)
{
    return s_on;
}

int bridge_screen_sysex(const uint8_t *msg, uint32_t len)
{
    if (len < 12u || msg[0] != 0xF0u || msg[len - 1u] != 0xF7u)
        return 0;
    if (msg[1] != 0x7Du || msg[2] != 'F' || msg[3] != 'S' || msg[4] != 1u)
        return 0;
    const unsigned y = (unsigned)msg[5] | ((unsigned)msg[6] << 7);
    unsigned x = (unsigned)msg[7] | ((unsigned)msg[8] << 7);
    if (y >= (unsigned)LCD_H)
        return 1;
    s_on = 1;
    static uint16_t span[LCD_W];
    unsigned n = 0;
    const unsigned x0 = x;
    for (uint32_t k = 9; k + 4u <= len - 1u;) {
        const unsigned run = msg[k];
        if (run == 0u)
            break;
        const uint16_t c = (uint16_t)(msg[k + 1u] | ((uint16_t)msg[k + 2u] << 7) | ((uint16_t)(msg[k + 3u] & 7u) << 14));
        const uint16_t wire = LCD_WIRE(c);
        for (unsigned i = 0; i < run && x < (unsigned)LCD_W && n < (unsigned)LCD_W; i++) {
            span[n++] = wire;
            x++;
        }
        k += 4u;
    }
    if (n)
        lcd_blit((int)x0, (int)y, (int)n, 1, span);
    lcd_wait();
    return 1;
}
