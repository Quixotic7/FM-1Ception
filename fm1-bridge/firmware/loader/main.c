/* FM-1CeptionBridge update loader (based on FM1ShrubOS/firmware/loader/main.c).
 *
 * Step 2 of an install, run from RAM by the SPL.
 * Advertises USB-MIDI identity "ota-FM-1_902" and displays "FM-1CEPTION BRIDGE". */
#include "loader/loader.h"
#include "platform/platform.h"
#include "platform/wl82.h"
#include "drivers/controls.h"
#include "drivers/flash.h"
#include "drivers/lcd.h"
#include "drivers/midi_out.h"
#include "drivers/usb.h"
#include "app/font.h"
#include "version.h"
#include "update/upd.h"

extern uint32_t __bss_start[], __bss_end[];
extern void exception_entry(void);
extern void unexpected_entry(void);

#define IDLE_EXIT_MS   60000u                   /* no installer this long, a whole application: back to it */
#define USB_POLL_TICKS (500u * TICKS_PER_US)    /* the app's USB tick, 2 kHz */
#define SCAN_TICKS     (100u * TICKS_PER_US)    /* a button column, the app's 10 kHz tick */
#define FEED_TICKS     (100000u * TICKS_PER_US)
#define HOLD_TICKS     (1000000u * TICKS_PER_US)
#define EXCEPTION_PRIORITY 7u

static const char kIdentity[] = "ota-" CEPTION_BRIDGE_IDENTITY;
static const char kTitle[] = "FM-1CEPTION BRIDGE";

static uint8_t s_record[UPD_RECORD_BYTES];
static uint8_t s_work[UPD_WORK_BYTES];
static uint32_t s_poll_t, s_scan_t, s_feed_t;

/* ---- the screen: the test font, two pixels a dot (20 characters a line) */

#define BG RGB565(0x12, 0x16, 0x1A)
#define FG RGB565(0xE4, 0xEA, 0xEF)
#define ACCENT RGB565(0x9B, 0xEE, 0x5E)
#define WARN RGB565(0xFF, 0x8A, 0x3D)
enum { kTitleY = 70, kLine1Y = 110, kLine2Y = 130, kLine3Y = 150 };

static void text(int y, const char *s, uint16_t c)
{
    const int scale = 2;
    lcd_fill(0, y, LCD_W - 1, y + FONT_H * scale - 1, BG);
    int x = (LCD_W - font_width(s) * scale) / 2;
    for (; *s; s++, x += FONT_ADVANCE * scale) {
        const uint8_t *g = font_glyph(*s);
        for (int r = 0; g && r < FONT_H; r++)
            for (int b = 0; b < FONT_W; b++)
                if (g[r] & (0x10u >> b))
                    lcd_fill(x + b * scale, y + r * scale, x + b * scale + scale - 1, y + r * scale + scale - 1, c);
    }
    lcd_wait();
}

static void screen(const char *title, uint16_t tc, const char *l1, const char *l2, const char *l3)
{
    lcd_fill(0, 0, LCD_W - 1, LCD_H - 1, BG);
    text(kTitleY, title, tc);
    text(kLine1Y, l1, FG);
    text(kLine2Y, l2, FG);
    text(kLine3Y, l3, FG);
}

static char *put(char *p, const char *s)
{
    while (*s)
        *p++ = *s++;
    *p = 0;
    return p;
}

static char *put_dec(char *p, uint32_t v)
{
    char d[10];
    uint32_t n = 0;
    do {
        d[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (n)
        *p++ = d[--n];
    *p = 0;
    return p;
}

static void show_progress(int writing, uint32_t done, uint32_t total)
{
    static int last = -1;
    const int pct = (int)(done * 100u / total), key = writing * 1000 + pct;
    if (key == last)
        return;
    last = key;
    char line[24];
    put(put_dec(put(line, writing ? "WRITING " : "CHECKING "), (uint32_t)pct), "%");
    text(kLine1Y, line, FG);
}

static void show_fault(const uint32_t *w, uint32_t n)
{
    char line[24], *p = put(line, "AT ");
    for (int i = 7; i >= 0; i--)
        *p++ = "0123456789ABCDEF"[(w[1] >> (4 * i)) & 15u];
    *p = 0;
    screen("UPDATE FAULT", WARN, line, "RESTARTING", "");
}

/* ---- time, USB and the watchdog */

static uint32_t now_ms(void)   /* on over TIMER4's wrap (179 s) */
{
    static uint32_t last, acc, ms;
    const uint32_t t = time_now();
    acc += t - last;
    last = t;
    ms += acc / (1000u * TICKS_PER_US);
    acc %= 1000u * TICKS_PER_US;
    return ms;
}

static void pump(void)
{
    if (time_since(s_poll_t) >= USB_POLL_TICKS) {
        s_poll_t = time_now();
        usb_service();
        usb_poll();
    }
    if (time_since(s_feed_t) >= FEED_TICKS) {
        s_feed_t = time_now();
        wdt_feed();
    }
}

static void idle(void)
{
    wdt_feed();
    pump();
}

static int send(const uint8_t *msg, uint32_t len)
{
    const uint32_t t0 = time_now();
    while (!midi_out_send(msg, len)) {
        if (!usb_configured() || time_since(t0) > FEED_TICKS)
            return 0;
        pump();
    }
    return 1;
}

static uint32_t recv(uint8_t *msg, uint32_t max, uint32_t wait_ms)
{
    const uint32_t t0 = now_ms();
    for (;;) {
        pump();
        const uint32_t n = loader_sysex(msg, max);
        if (n || now_ms() - t0 >= wait_ms)
            return n;
    }
}

/* ---- the ways out */

static void __attribute__((noreturn)) uboot(const char *why)
{
    usb_stop();
    screen("USB RECOVERY", ACCENT, why, "CONNECT USB AND", "RUN THE UPDATER");
    delay_ms(1500);
    enter_uboot();
}

static void __attribute__((noreturn)) restart(void)
{
    const uint32_t t0 = time_now();
    while (time_since(t0) < 200000u * TICKS_PER_US)
        pump();
    usb_stop();
    delay_ms(30);
    reset_core();
}

static int both_octaves(void)
{
    const uint32_t want = (1u << BTN_OCT_DOWN) | (1u << BTN_OCT_UP);
    return (controls_buttons() & want) == want;
}

static int octaves_held(void)
{
    for (uint32_t i = 0; i < 4u * MATRIX_COLS; i++) {
        controls_scan();
        delay_us(100);
    }
    if (!both_octaves())
        return 0;
    screen("KEEP HOLDING", ACCENT, "OCT- AND OCT+", "FOR USB RECOVERY", "");
    const uint32_t t0 = time_now();
    while (time_since(t0) < HOLD_TICKS) {
        wdt_feed();
        controls_scan();
        delay_us(100);
        if (!both_octaves())
            return 0;
    }
    return 1;
}

static void show_waiting(int whole, const char *why)
{
    if (why)
        screen(kTitle, WARN, why, "RUN THE INSTALLER", whole ? "AGAIN, OR WAIT" : "AGAIN");
    else
        screen(kTitle, ACCENT, "CONNECT USB AND", "OPEN THE INSTALLER", whole ? "OR WAIT TO EXIT" : "");
}

static void wait_for_upgrade(const upd_io_t *io, int whole)
{
    static uint8_t msg[UPD_WIRE_MAX], reply[64];
    uint32_t heard = now_ms(), held = 0, held_t = 0;
    for (;;) {
        pump();
        const uint32_t n = loader_sysex(msg, sizeof msg);
        if (n) {
            heard = now_ms();
            if (upd_is_upgrade(msg, n))
                return;
            if (upd_is_uboot(msg, n))
                uboot("MIDI REQUEST");
            const uint32_t r = upd_handshake(msg, n, kIdentity, reply);
            if (r)
                send(reply, r);
        }
        if (time_since(s_scan_t) >= SCAN_TICKS) {
            s_scan_t = time_now();
            controls_scan();
            if (!both_octaves())
                held = 0;
            else if (!held) {
                held = 1;
                held_t = time_now();
            } else if (time_since(held_t) >= HOLD_TICKS) {
                uboot("OCT- OCT+ HELD");
            }
        }
        if (whole && now_ms() - heard >= IDLE_EXIT_MS) {
            screen(kTitle, ACCENT, "NO INSTALLER", "RESTARTING", "");
            upd_clear_records(io);
            restart();
        }
    }
}

static const char *why(int r)
{
    switch (r) {
    case UPD_EPACKAGE: return "NOT A BRIDGE PKG";
    case UPD_EKEY: return "WRONG CHIP KEY";
    case UPD_EIO: return "FLASH WRITE FAILED";
    default: return "INSTALLER STOPPED";
    }
}

void loader_main(void)
{
    core1_hold();
    time_init();
    for (uint32_t *w = __bss_start; w < __bss_end; w++)
        *w = 0;
    const volatile uint8_t *const rec = (const volatile uint8_t *)(RAM_BOOT_MAILBOX + 8u);
    for (uint32_t i = 0; i < (uint32_t)UPD_RECORD_BYTES; i++)
        s_record[i] = rec[i];
    for (volatile uint32_t *w = (volatile uint32_t *)RAM_BOOT_MAILBOX; w < (volatile uint32_t *)RAM_MAILBOX_END; w++)
        *w = 0;
    csync();
    wdt_arm(WDT_8S);

    for (uint32_t k = 0; k < 32u; k++)
        ICFG(0, k) = 0;
    ILAT_CLR(0) = 0xFFu;
    for (uint32_t n = 0; n < NUM_VECTORS; n++)
        ((volatile uint32_t *)RAM_VECTORS)[n] = (uint32_t)(uintptr_t)unexpected_entry;
    EMU_CON(0) &= ~(EMU_CON_DIV0 | EMU_CON_STACK | EMU_CON_FPU);
    EMU_MSG(0) = 0xFFFFFFFFu;
    DBG_MSG_CLR = 0xFFFFFFFFu;
    ((volatile uint32_t *)RAM_VECTORS)[IRQ_EXCEPTION] = (uint32_t)(uintptr_t)exception_entry;
    ICFG(0, IRQ_EXCEPTION >> 3) |= ((EXCEPTION_PRIORITY << 1) | 1u) << (4u * (IRQ_EXCEPTION & 7u));
    csync();
    fault_set_hook(show_fault);

    lcd_init();
    controls_init();
    if (octaves_held())
        uboot("OCT- OCT+ HELD");
    screen(kTitle, ACCENT, "STARTING", "", "");

    usb_init();
    const int flash_ok = flash_init() == 0;
    const upd_io_t io = {send, recv, now_ms, flash_read, flash_erase, flash_program, idle, kIdentity, s_work,
                         show_progress, upd_record_valid(s_record) ? s_record : 0};
    int whole = flash_ok && upd_app_intact(&io);
    if (flash_ok)
        show_waiting(whole, 0);
    else
        screen(kTitle, WARN, "FLASH NOT FOUND", "HOLD OCT- AND OCT+", "FOR USB RECOVERY");

    for (;;) {
        wait_for_upgrade(&io, whole);
        if (!flash_ok)
            continue;
        screen(kTitle, ACCENT, "CHECKING", "KEEP THE USB", "CABLE CONNECTED");
        const int r = upd_loader(&io);
        if (r == UPD_OK) {
            screen(kTitle, ACCENT, "DONE", "STARTING", "");
            restart();
        }
        if (r == UPD_EUBOOT)
            uboot("MIDI REQUEST");
        whole = upd_app_intact(&io);
        show_waiting(whole, why(r));
    }
}
