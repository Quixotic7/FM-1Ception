/* FM-1CeptionBridge — steward firmware (phase 0). */
#include "platform/platform.h"
#include "platform/wl82.h"
#include "drivers/lcd.h"
#include "drivers/controls.h"
#include "drivers/audio.h"
#include "drivers/usb.h"
#include "drivers/midi_in.h"
#include "drivers/midi_out.h"
#include "drivers/flash.h"
#include "recovery.h"
#include "version.h"
#include "bridge_ui.h"
#include "bridge_screen.h"
#include "remote_fm1.h"
#include "ception.h"
#include "update/upd.h"

static void show_fault(const uint32_t *words, uint32_t count);

static int s_upgrade;
static volatile int s_usb_on;

static void leds_apply(uint64_t bits)
{
    static const uint8_t kBtn[14] = {
        BTN_OCT_DOWN, BTN_OCT_UP,
        BTN_FX, BTN_SCL, BTN_ENV, BTN_LFO, BTN_EDIT, BTN_GLO,
        BTN_HOME, BTN_SAVE, BTN_ARP, BTN_SEQ, BTN_PLAY, BTN_REC
    };
    for (uint32_t id = 0; id < 14u; id++) {
        const int on = (int)((bits >> id) & 1u);
        if (id == 12u) {
            controls_play_green(on);
            controls_button_led(BTN_PLAY, 0);
        } else {
            controls_button_led(kBtn[id], on);
        }
    }
    for (uint32_t k = 0; k < KEY_COUNT; k++)
        controls_key_led(k, (int)((bits >> (14u + k)) & 1u));
}

static int leds_sysex(const uint8_t *msg, uint32_t len)
{
    if (len != 11u || msg[0] != 0xF0u || msg[10] != 0xF7u || msg[1] != 0x7Du || msg[2] != 'L' || msg[3] != 'D')
        return 0;
    uint64_t bits = 0;
    for (uint32_t i = 0; i < 6u; i++)
        bits |= (uint64_t)(msg[4u + i] & 0x7fu) << (7u * i);
    leds_apply(bits);
    return 1;
}

static void on_sysex(const uint8_t *msg, uint32_t len)
{
    if (remote_fm1_sysex(msg, len))
        return;
    /* A RemoteFM1 session owns the panel. Our own screen and LEDs wait. */
    if (!remote_fm1_active()) {
        if (leds_sysex(msg, len))
            return;
        if (bridge_screen_sysex(msg, len))
            return;
    }
    if (ception_sysex(msg, len))
        return;
    recovery_sysex(msg, len);
    static uint8_t reply[48];
    const uint32_t n = upd_handshake(msg, len, SHRUB_IDENTITY, reply);
    if (n)
        midi_out_send(reply, n);
    if (upd_is_upgrade(msg, len))
        s_upgrade = 1;
}

/* F0 7D 'P' 'N' kind id a b F7 — kind is controls.h CTL_* (4 = MASTER). Data bytes stay < 0x80. */
static void panel_send(uint8_t kind, uint8_t id, uint8_t a, uint8_t b)
{
    if (midi_out_room() < 12u)
        return;
    const uint8_t m[9] = {0xF0u, 0x7Du, 'P', 'N', kind, id, a, b, 0xF7u};
    midi_out_send(m, sizeof m);
}

static void panel_events(void)
{
    ctl_event_t ev;
    while (controls_next(&ev)) {
        if (ev.kind == CTL_ENCODER) {
            int c = ev.value;
            if (c > 63)
                c = 63;
            if (c < -64)
                c = -64;
            panel_send(CTL_ENCODER, ev.id, (uint8_t)(c + 64), 0);
            remote_fm1_event(CTL_ENCODER, ev.id, ev.value);
        } else {
            panel_send(ev.kind, ev.id, ev.value ? 1u : 0u, 0);
            remote_fm1_event(ev.kind, ev.id, ev.value);
        }
    }
    static uint32_t last_master = 0xffffffffu;
    const uint32_t m = controls_master_poll();
    if (last_master == 0xffffffffu || (m > last_master ? m - last_master : last_master - m) >= 4u) {
        last_master = m;
        panel_send(4, 0, (uint8_t)(m & 0x7fu), (uint8_t)((m >> 7) & 0x7fu));
    }
    remote_fm1_master(m);
}

static void silent_render(int32_t *lr, uint32_t frames)
{
    for (uint32_t i = 0; i < frames * 2u; i++)
        lr[i] = 0;
}

enum { kInstallScratch = UPD_WORK_BYTES + 2u * UPD_WIRE_MAX };
static uint8_t *s_cap;
static uint32_t s_capLen;

static void install_capture(const uint8_t *msg, uint32_t len)
{
    if (s_capLen || len > UPD_WIRE_MAX)
        return;
    for (uint32_t i = 0; i < len; i++)
        s_cap[i] = msg[i];
    s_capLen = len;
}

static uint32_t install_now(void)
{
    static uint32_t last, acc, ms;
    const uint32_t t = time_now();
    acc += t - last;
    last = t;
    ms += acc / (1000u * TICKS_PER_US);
    acc %= 1000u * TICKS_PER_US;
    return ms;
}

static void main_idle(void)
{
    wdt_feed();
    usb_service();
}

/* Same as Shrub: USB is polled only from the tick. A second usb_poll() here races the tick and drops OTA replies. */
static void install_idle(void)
{
    wdt_feed();
    usb_service();
}

static uint32_t install_recv(uint8_t *msg, uint32_t max, uint32_t wait_ms)
{
    const uint32_t t0 = install_now();
    while (!s_capLen && install_now() - t0 < wait_ms) {
        install_idle();
        midi_in_poll();
    }
    const uint32_t n = s_capLen <= max ? s_capLen : 0u;
    for (uint32_t i = 0; i < n; i++)
        msg[i] = s_cap[i];
    s_capLen = 0;
    return n;
}

static void install(void)
{
    static uint8_t scratch[kInstallScratch];
    audio_pause();
    recovery_message("UPDATING", "KEEP THE USB", "CABLE CONNECTED", "");
    s_cap = scratch + UPD_WORK_BYTES;
    s_capLen = 0;
    midi_in_usb_sysex_buffer(scratch + UPD_WORK_BYTES + UPD_WIRE_MAX, UPD_WIRE_MAX);
    midi_in_set_sysex(install_capture);
    flash_set_quiet(0);
    flash_set_pace(0);
    const upd_io_t io = {midi_out_send, install_recv, install_now, flash_read, flash_erase, flash_program,
                         install_idle, SHRUB_IDENTITY, scratch, 0, 0};
    uint8_t record[UPD_RECORD_BYTES];
    const int r = upd_stage(&io, record);
    if (r == UPD_OK) {
        audio_stop();
        usb_stop();
        delay_ms(30);
        enter_update(record, sizeof record);
    }
    midi_in_set_sysex(on_sysex);
    remote_fm1_bind_sysex();
    if (r == UPD_EUBOOT)
        recovery_enter("MIDI REQUEST");
    audio_resume();
    recovery_message("FM-1CeptionBridge", CEPTION_BRIDGE_VERSION, "UPDATE STOPPED",
                     r == UPD_EIO ? "FLASH" : r == UPD_EPACKAGE ? "PACKAGE" : r == UPD_EHOST ? "HOST" : "ERROR");
}

static void show_fault(const uint32_t *words, uint32_t count)
{
    (void) words;
    (void) count;
    recovery_message("FAULT", "POWER CYCLE", "THE UNIT", "");
}

static uint32_t s_usb_div;

static void tick(void)
{
    controls_scan();
    wdt_feed();
    if (s_usb_on) {
        if (++s_usb_div >= (TICK_HZ / 2000u)) {
            s_usb_div = 0;
            usb_poll();
        }
    }
}

void app_main(void)
{
    fault_set_hook(show_fault);
    lcd_init();
    controls_init();
    (void) recovery_boot();

    audio_start(silent_render, 1);
    irq_enable_global();
    tick_start(tick);
    audio_connect();

    bridge_ui_home();
    recovery_stage(STAGE_USER);

    usb_init();
    s_usb_on = 1;
    midi_in_init();
    midi_in_set_sysex(on_sysex);
    remote_fm1_bind_sysex();

    flash_set_quiet(0);
    /* Without this, s_ok stays 0 and upd_stage's erase of the loader is refused (Shrub does it from library init). */
    if (flash_init() != 0)
        recovery_message("FM-1CeptionBridge", CEPTION_BRIDGE_VERSION, "NO FLASH", "");
    recovery_stage(STAGE_RUN);

    while (1) {
        if (s_upgrade) {
            s_upgrade = 0;
            install();
            bridge_ui_home();
        }
        main_idle();
        midi_in_poll();
        panel_events();
        remote_fm1_poll();
        if ((g_ticks_ms & 0x1ffu) == 0u) {
            if (!bridge_screen_active() && !remote_fm1_active())
                bridge_ui_status(usb_configured() ? "USB MIDI" : "USB wait");
            recovery_poll(g_ticks_ms);
        }
    }
}