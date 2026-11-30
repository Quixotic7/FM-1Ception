#include "bridge_ui.h"
#include "bridge_version.h"
#include "font.h"
#include "drivers/lcd.h"

#define BG RGB565(0x12, 0x16, 0x1A)
#define FG RGB565(0xE4, 0xEA, 0xEF)
#define ACCENT RGB565(0xF5, 0xA6, 0x23)

static void text(int y, const char *s, uint16_t c)
{
    const int scale = 2;
    int x = (LCD_W - font_width(s) * scale) / 2;
    for (; *s; s++, x += FONT_ADVANCE * scale) {
        const uint8_t *g = font_glyph(*s);
        for (int r = 0; g && r < FONT_H; r++)
            for (int b = 0; b < FONT_W; b++)
                if (g[r] & (0x10u >> b))
                    lcd_fill(x + b * scale, y + r * scale, x + b * scale + scale - 1, y + r * scale + scale - 1, c);
    }
}

void bridge_ui_home(void)
{
    if (!lcd_ready())
        lcd_init();
    lcd_fill(0, 0, LCD_W - 1, LCD_H - 1, BG);
    text(52, "FM-1Ception", ACCENT);
    text(78, "Bridge", ACCENT);
    text(118, CEPTION_BRIDGE_VERSION, FG);
    text(144, CEPTION_BRIDGE_IDENTITY, FG);
    text(170, "REMOTE FM1", FG);
    text(196, "WAITING FOR HOST", FG);
    lcd_wait();
}

void bridge_ui_status(const char *line)
{
    if (line && *line)
        text(200, line, FG);
    lcd_wait();
}