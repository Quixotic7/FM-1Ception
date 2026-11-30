/* RemoteFM1 protocol 2 over USB-MIDI (F0 7D 52 46). Speaks enough of
 * docs/PROTOCOL.md for remotefm1.com and FM1VST: HELLO, SESSION, LEDS, TILES
 * (RAW, FILL, PAL, RLE, COPY), HOLD, FRAME_ACK, PANEL_R and the plain-MIDI panel.
 * No vendor-bulk interface, so their host stays on SysEx (the path the browser uses).
 * Caps are the 0.2.2 set that we actually implement, including HOLD, which their
 * host uses to show a screen change all at once instead of tile by tile. */
#include "remote_fm1.h"
#include "bridge_ui.h"
#include "version.h"
#include "platform/platform.h"
#include "drivers/lcd.h"
#include "drivers/controls.h"
#include "drivers/midi_in.h"
#include "drivers/midi_out.h"
#include "drivers/usb.h"

enum {
    HELLO = 0x01, SESSION = 0x10, LEDS = 0x11, TILES = 0x12, PANEL_REQ = 0x13,
    HELLO_R = 0x41, ACK = 0x46, FRAME_ACK = 0x52, PANEL_R = 0x53
};
enum { ENC_RAW = 0, ENC_FILL = 1, ENC_PAL = 2, ENC_RLE = 3, ENC_COPY = 4 };
enum { F_END = 1, F_HOLD = 2, ACK_ERR = 1, ACK_RESET = 2 };

#define BODY_MAX 1024u
#define SX_MAX 1400u
#define W 240u
#define H 240u

/* shrub control id → RemoteFM1 matrix id (buttons 0 OCT- .. 13 REC; encoders
 * SELECT, ALGORITHM, K1..K4, PRESETS) */
static const uint8_t kBtn[14] = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 0, 1};
static const uint8_t kEnc[7] = {0, 6, 1, 2, 3, 4, 5};

/* LED cell: column | row << 4, rows 1..4, from the scan matrix in controls.c */
static const uint8_t kBtnCell[14] = {
    /* FX SCL ENV LFO EDIT GLO HOME SAVE ARP SEQ PLAY REC OCT- OCT+ */
    6 | (1 << 4), 4 | (1 << 4), 2 | (1 << 4), 0 | (1 << 4),
    9 | (2 << 4), 8 | (2 << 4), 7 | (1 << 4), 5 | (1 << 4),
    3 | (1 << 4), 1 | (1 << 4), 10 | (2 << 4), 7 | (2 << 4),
    0 | (4 << 4), 1 | (4 << 4)
};
static const uint8_t kKeyCell[27] = {
    /* F3 Fs3 G3 Gs3 A3 As3 B3 C4 Cs4 */
    3 | (4 << 4), 2 | (4 << 4), 5 | (4 << 4), 4 | (4 << 4), 7 | (4 << 4), 6 | (4 << 4),
    8 | (4 << 4), 9 | (4 << 4), 10 | (4 << 4),
    /* D4 .. C5 */
    0 | (3 << 4), 1 | (3 << 4), 2 | (3 << 4), 3 | (3 << 4), 4 | (3 << 4), 5 | (3 << 4),
    6 | (3 << 4), 7 | (3 << 4), 8 | (3 << 4), 9 | (3 << 4), 10 | (3 << 4),
    /* Cs5 D5 Ds5 E5 F5 Fs5 G5 */
    0 | (2 << 4), 1 | (2 << 4), 2 | (2 << 4), 3 | (2 << 4), 4 | (2 << 4), 6 | (2 << 4), 5 | (2 << 4)
};

static uint8_t s_sx[SX_MAX];
static uint8_t s_body[BODY_MAX];
static uint16_t s_fb[W * H];
static int s_session, s_reset = 1, s_held, s_heard;
static uint32_t s_holdAt, s_panelAt, s_masterAt, s_master = 0xffffffffu;
static int16_t s_encAbs[7];
static int s_dx0, s_dy0, s_dx1, s_dy1;

static uint32_t pack7(const uint8_t *in, uint32_t n, uint8_t *out)
{
    uint32_t o = 0;
    for (uint32_t i = 0; i < n;) {
        uint32_t g = n - i < 7u ? n - i : 7u, msb = 0;
        for (uint32_t k = 0; k < g; k++)
            msb |= (uint32_t)(in[i + k] >> 7) << k;
        out[o++] = (uint8_t)msb;
        for (uint32_t k = 0; k < g; k++)
            out[o++] = in[i + k] & 0x7fu;
        i += g;
    }
    return o;
}

static uint32_t unpack7(const uint8_t *in, uint32_t n, uint8_t *out, uint32_t cap)
{
    uint32_t o = 0, g = 0, msb = 0;
    for (uint32_t i = 0; i < n && o < cap; i++) {
        if (!g) {
            msb = in[i];
            g = 1;
            continue;
        }
        out[o++] = (uint8_t)((in[i] & 0x7fu) | (((msb >> (g - 1u)) & 1u) << 7));
        g = g == 7u ? 0u : g + 1u;
    }
    return o;
}

static int send_cmd(uint8_t cmd, const uint8_t *body, uint32_t n)
{
    uint8_t msg[SX_MAX];
    if (n > BODY_MAX)
        return 0;
    msg[0] = 0xf0;
    msg[1] = 0x7d;
    msg[2] = 0x52;
    msg[3] = 0x46;
    msg[4] = cmd;
    uint32_t o = 5u + pack7(body, n, msg + 5);
    msg[o++] = 0xf7;
    if (midi_out_room() < o)
        return 0;
    return midi_out_send(msg, o);
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void hello(void)
{
    uint8_t b[67];
    for (uint32_t i = 0; i < sizeof b; i++)
        b[i] = 0;
    const char *name = "RemoteFM1";
    for (uint32_t i = 0; name[i]; i++)
        b[i] = (uint8_t)name[i];
    b[16] = 2;
    const char *ver = "1.0.902";
    for (uint32_t i = 0; ver[i] && i < 8u; i++)
        b[17u + i] = (uint8_t)ver[i];
    b[25] = (uint8_t)((usb_configured() ? 1u : 0u) | (s_heard ? 4u : 0u));
    b[26] = 1;
    b[27] = 12;
    put16(b + 29, 960);
    put16(b + 39, BODY_MAX);
    put16(b + 41, 0);
    const char *id = CEPTION_BRIDGE_IDENTITY;
    for (uint32_t i = 0; id[i] && i < 8u; i++)
        b[43u + i] = (uint8_t)id[i];
    put16(b + 51, W);
    put16(b + 53, H);
    /* shadow, COPY, RLE, PAL, PLAY green, HOLD. No bulk, Bluetooth, or jack-MIDI claim. */
    put16(b + 55, 0xAFu);
    b[57] = 2;
    b[58] = (uint8_t)(s_session ? 1 : 0);
    const char *fw = "bridge";
    for (uint32_t i = 0; fw[i] && i < 8u; i++)
        b[59u + i] = (uint8_t)fw[i];
    send_cmd(HELLO_R, b, sizeof b);
}

static void note(uint8_t status, uint8_t d1, uint8_t d2)
{
    if (midi_out_room() < 4u)
        return;
    const uint8_t m[3] = {status, d1, d2};
    midi_out_send(m, 3);
}

static void master_midi(uint32_t adc)
{
    const uint32_t v14 = adc << 4;
    note(0xbe, 7, (uint8_t)(v14 >> 7));
    note(0xbe, 39, (uint8_t)(v14 & 0x7fu));
}

static void panel_r(void)
{
    uint8_t b[25];
    for (uint32_t i = 0; i < sizeof b; i++)
        b[i] = 0;
    const uint32_t keys = controls_keys();
    put16(b + 0, keys);
    put16(b + 2, keys >> 16);
    uint32_t btns = controls_buttons();
    uint32_t sim = 0;
    for (uint32_t i = 0; i < 14u; i++)
        if (btns & (1u << i))
            sim |= 1u << kBtn[i];
    put16(b + 4, sim);
    for (uint32_t e = 0; e < 7u; e++)
        put16(b + 6u + 2u * kEnc[e], (uint16_t)s_encAbs[e]);
    put16(b + 20, controls_master_poll());
    b[24] = (uint8_t)(s_session ? 1 : 0);
    send_cmd(PANEL_R, b, sizeof b);
    s_panelAt = g_ticks_ms;
}

static int cell_on(const uint8_t *lvl, uint8_t cell)
{
    return (lvl[cell & 0xfu] >> (cell >> 4)) & 1;
}

static void leds(const uint8_t *b)
{
    uint32_t glow = 0;
    for (uint32_t i = 0; i < 14u; i++) {
        const int on = cell_on(b, kBtnCell[i]) || cell_on(b + 11, kBtnCell[i]) || cell_on(b + 22, kBtnCell[i]) ||
                       cell_on(b + 33, kBtnCell[i]);
        if (i == 10u) {
            controls_button_led(BTN_PLAY, on);
            controls_play_green(b[44] & 1u);
        } else {
            controls_button_led(i == 12u ? BTN_OCT_DOWN : i == 13u ? BTN_OCT_UP : i, on);
        }
    }
    for (uint32_t k = 0; k < 27u; k++) {
        const int lit = cell_on(b, kKeyCell[k]);
        const int dim = cell_on(b + 11, kKeyCell[k]) || cell_on(b + 22, kKeyCell[k]) || cell_on(b + 33, kKeyCell[k]);
        controls_key_led(k, lit);
        if (!lit && dim)
            glow |= 1u << k;
    }
    controls_key_glow(glow ? 4u * TICKS_PER_US : 0u, 0, glow, 0);
}

static void dirty(int x, int y, int w, int h)
{
    if (w < 1 || h < 1)
        return;
    const int x1 = x + w - 1, y1 = y + h - 1;
    if (s_dx0 > s_dx1) {
        s_dx0 = x;
        s_dy0 = y;
        s_dx1 = x1;
        s_dy1 = y1;
        return;
    }
    if (x < s_dx0)
        s_dx0 = x;
    if (y < s_dy0)
        s_dy0 = y;
    if (x1 > s_dx1)
        s_dx1 = x1;
    if (y1 > s_dy1)
        s_dy1 = y1;
}

static void put_px(int x, int y, uint16_t c)
{
    if ((uint32_t)x < W && (uint32_t)y < H)
        s_fb[(uint32_t)y * W + (uint32_t)x] = LCD_WIRE(c);
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void copy_rect(int x, int y, int w, int h, int sx, int sy)
{
    uint16_t row[W];
    const int step = sy < y || (sy == y && sx < x) ? -1 : 1;
    const int y0 = step < 0 ? h - 1 : 0;
    for (int r = y0; r >= 0 && r < h; r += step) {
        for (int c = 0; c < w; c++) {
            const int fx = sx + c, fy = sy + r;
            row[c] = ((uint32_t)fx < W && (uint32_t)fy < H) ? s_fb[(uint32_t)fy * W + (uint32_t)fx] : 0;
        }
        for (int c = 0; c < w; c++)
            s_fb[(uint32_t)(y + r) * W + (uint32_t)(x + c)] = row[c];
    }
}

/* Returns bytes consumed, or -1 to drop the rest of the message. */
static int rect(const uint8_t *p, uint32_t n)
{
    if (n < 5u)
        return -1;
    const int x = p[0], y = p[1], w = p[2], h = p[3], enc = p[4];
    if (w < 1 || h < 1 || x + w > (int)W || y + h > (int)H)
        return -1;
    const uint8_t *d = p + 5;
    uint32_t left = n - 5u;
    const uint32_t pixels = (uint32_t)w * (uint32_t)h;
    if (enc == ENC_FILL) {
        if (left < 2u)
            return -1;
        const uint16_t c = LCD_WIRE(be16(d));
        for (int r = 0; r < h; r++)
            for (int cix = 0; cix < w; cix++)
                s_fb[(uint32_t)(y + r) * W + (uint32_t)(x + cix)] = c;
        dirty(x, y, w, h);
        return 7;
    }
    if (enc == ENC_RAW) {
        if (left < pixels * 2u)
            return -1;
        for (uint32_t i = 0; i < pixels; i++)
            put_px(x + (int)(i % (uint32_t)w), y + (int)(i / (uint32_t)w), be16(d + i * 2u));
        dirty(x, y, w, h);
        return (int)(5u + pixels * 2u);
    }
    if (enc == ENC_COPY) {
        if (left < 2u)
            return -1;
        copy_rect(x, y, w, h, d[0], d[1]);
        dirty(x, y, w, h);
        return 7;
    }
    if (enc == ENC_PAL) {
        if (left < 1u)
            return -1;
        const uint32_t np = d[0];
        if (np < 2u || np > 16u || left < 1u + np * 2u)
            return -1;
        uint16_t pal[16];
        for (uint32_t i = 0; i < np; i++)
            pal[i] = be16(d + 1u + i * 2u);
        const uint32_t bpp = np <= 2u ? 1u : np <= 4u ? 2u : 4u;
        const uint32_t rowb = ((uint32_t)w * bpp + 7u) / 8u;
        if (left < 1u + np * 2u + rowb * (uint32_t)h)
            return -1;
        const uint8_t *bits = d + 1u + np * 2u;
        for (int r = 0; r < h; r++) {
            for (int c = 0; c < w; c++) {
                const uint32_t bit = (uint32_t)c * bpp;
                const uint32_t byte = bits[(uint32_t)r * rowb + bit / 8u];
                const uint32_t shift = 8u - bpp - (bit % 8u);
                const uint32_t ix = (byte >> shift) & ((1u << bpp) - 1u);
                if (ix >= np)
                    return -1;
                put_px(x + c, y + r, pal[ix]);
            }
        }
        dirty(x, y, w, h);
        return (int)(5u + 1u + np * 2u + rowb * (uint32_t)h);
    }
    if (enc == ENC_RLE) {
        uint32_t got = 0, at = 0;
        while (got < pixels) {
            if (at + 3u > left)
                return -1;
            const uint32_t run = (uint32_t)d[at] + 1u;
            const uint16_t c = be16(d + at + 1u);
            at += 3u;
            if (got + run > pixels)
                return -1;
            for (uint32_t i = 0; i < run; i++)
                put_px(x + (int)((got + i) % (uint32_t)w), y + (int)((got + i) / (uint32_t)w), c);
            got += run;
        }
        dirty(x, y, w, h);
        return (int)(5u + at);
    }
    return -1;
}

static void push(void)
{
    if (s_dx0 <= s_dx1 && s_session && !s_held) {
        const int w = s_dx1 - s_dx0 + 1;
        for (int y = s_dy0; y <= s_dy1; y++)
            lcd_blit(s_dx0, y, w, 1, s_fb + (uint32_t)y * W + (uint32_t)s_dx0);
        lcd_wait();
    }
    s_dx0 = 1;
    s_dx1 = 0;
}

static void frame_ack(uint16_t frame, int err, uint32_t bytes)
{
    uint8_t b[12];
    put16(b, frame);
    b[2] = (uint8_t)((err ? ACK_ERR : 0) | (s_reset ? ACK_RESET : 0));
    s_reset = 0;
    b[3] = b[4] = b[5] = b[6] = 0;
    b[7] = (uint8_t)bytes;
    b[8] = (uint8_t)(bytes >> 8);
    b[9] = (uint8_t)(bytes >> 16);
    b[10] = (uint8_t)(bytes >> 24);
    b[11] = 0;
    send_cmd(FRAME_ACK, b, sizeof b);
}

static void tiles(const uint8_t *b, uint32_t n)
{
    if (n < 4u) {
        s_reset = 1;
        return;
    }
    const uint16_t frame = (uint16_t)(b[0] | ((uint16_t)b[1] << 8));
    const int end = b[2] & F_END;
    const int hold = (b[2] & F_HOLD) && end;
    int err = 0;
    uint32_t at = 4;
    for (uint32_t i = 0; i < b[3] && !err; i++) {
        const int used = rect(b + at, n - at);
        if (used < 0)
            err = 1;
        else
            at += (uint32_t)used;
    }
    if (end) {
        if (hold) {
            s_held = 1;
            s_holdAt = g_ticks_ms;
        } else {
            s_held = 0;
            push();
        }
        frame_ack(frame, err, n);
    }
}

static void session(const uint8_t *b, uint32_t n)
{
    /* Their host stays on "connecting" until this ACK. A retry of SESSION gets one too. */
    if (n < 1u)
        return;
    send_cmd(ACK, 0, 0);
    const int on = b[0] != 0;
    if (on && !s_session) {
        for (uint32_t i = 0; i < W * H; i++)
            s_fb[i] = 0;
        s_dx0 = 1;
        s_dx1 = 0;
        s_held = 0;
        s_reset = 1;
        s_session = 1;
        s_master = 0xffffffffu;
        remote_fm1_master(controls_master_poll());
        panel_r();
    } else if (!on && s_session) {
        s_session = 0;
        s_held = 0;
        controls_key_glow(0, 0, 0, 0);
        bridge_ui_home();
    }
}

int remote_fm1_sysex(const uint8_t *msg, uint32_t len)
{
    if (len < 5u || msg[0] != 0xf0u || msg[1] != 0x7du || msg[2] != 0x52u || msg[3] != 0x46u)
        return 0;
    s_heard = 1;
    const uint32_t n = unpack7(msg + 5u, len - 6u, s_body, BODY_MAX);
    switch (msg[4]) {
    case HELLO:
        hello();
        break;
    case SESSION:
        session(s_body, n);
        break;
    case LEDS:
        if (s_session && n >= 45u)
            leds(s_body);
        break;
    case TILES:
        tiles(s_body, n);
        break;
    case PANEL_REQ:
        panel_r();
        break;
    default:
        break;
    }
    return 1;
}

void remote_fm1_event(uint8_t kind, uint8_t id, int value)
{
    if (!s_session)
        return;
    if (kind == CTL_KEY && id < 27u)
        note(value ? 0x9f : 0x8f, (uint8_t)(53u + id), value ? 100u : 0u);
    else if (kind == CTL_BUTTON && id < 14u)
        note(value ? 0x9e : 0x8e, kBtn[id], value ? 127u : 0u);
    else if (kind == CTL_ENCODER && id < 7u && value) {
        int d = value;
        while (d > 63 || d < -63) {
            const int step = d > 0 ? 63 : -63;
            note(0xbe, (uint8_t)(16u + kEnc[id]), (uint8_t)(64 + step));
            s_encAbs[id] = (int16_t)(s_encAbs[id] + step);
            d -= step;
        }
        if (d) {
            note(0xbe, (uint8_t)(16u + kEnc[id]), (uint8_t)(64 + d));
            s_encAbs[id] = (int16_t)(s_encAbs[id] + d);
        }
    }
}

void remote_fm1_master(uint32_t adc)
{
    if (!s_session)
        return;
    if (adc > 1023u)
        adc = 1023u;
    const uint32_t dt = g_ticks_ms - s_masterAt;
    if (s_master != 0xffffffffu && (adc > s_master ? adc - s_master : s_master - adc) < 2u)
        return;
    if (s_master != 0xffffffffu && dt < 5u)
        return;
    s_master = adc;
    s_masterAt = g_ticks_ms;
    master_midi(adc);
}

void remote_fm1_poll(void)
{
    if (!s_session)
        return;
    if (s_held && (uint32_t)(g_ticks_ms - s_holdAt) >= 1500u) {
        s_held = 0;
        push();
    }
    if ((uint32_t)(g_ticks_ms - s_panelAt) >= 500u)
        panel_r();
}

int remote_fm1_active(void) { return s_session; }

void remote_fm1_bind_sysex(void) { midi_in_usb_sysex_buffer(s_sx, SX_MAX); }
