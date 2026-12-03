#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Fm1dProbe
{
    uint8_t found;
    uint8_t bridge;
    uint8_t loader;
    char identity[64];
    char port[128];
    char error[256];
} Fm1dProbe;

bool fm1d_busy (void);
const char* fm1d_engine_build_id (void);
/** Call from a worker thread (blocks a few seconds). */
bool fm1d_probe (Fm1dProbe* out);

typedef void (*Fm1dProgressFn) (void* user, float progress01);
typedef void (*Fm1dStatusFn) (void* user, const char* utf8);
typedef void (*Fm1dDoneFn) (void* user, int success, const char* utf8);

/** Starts a worker-thread OTA. Returns false if already busy or path invalid. */
bool fm1d_install (const char* pkg_path, uint8_t bridge_only, uint8_t allow_overwrite,
                   Fm1dProgressFn progress, Fm1dStatusFn status, Fm1dDoneFn done, void* user);

enum { FM1D_LCD = 240 };

bool fm1d_mirror_active (void);
bool fm1d_mirror_start (const char* port, void* user,
                        void (*on_pixels) (void* user, const uint16_t* rgb565, uint32_t w, uint32_t h),
                        void (*on_caption) (void* user, const char* utf8),
                        void (*on_preset) (void* user, const char* utf8));
void fm1d_mirror_stop (void);

/** Selected emulator firmware state for panel arbitration. */
enum Fm1dGuestMode
{
    FM1D_GUEST_NONE  = 0, /** No firmware loaded in the focused engine. */
    FM1D_GUEST_OTHER = 1, /** A non-SHRUB firmware is loaded. */
    FM1D_GUEST_SHRUB = 2  /** SHRUB is loaded. */
};

/** Bridge home, or a unit borrowed as a panel. `isBridge` 1: FM-1_902. */
void fm1d_screen_bind (const char* port, int isBridge);
/** Notify the screen hub of the focused engine's Fm1dGuestMode. */
void fm1d_screen_guest_mode (int mode);
/** Legacy wrapper: 1 -> FM1D_GUEST_SHRUB, 0 -> FM1D_GUEST_OTHER. */
void fm1d_screen_guest_shrub (int on);
/** Ception ABORT on this port, wait for the port to close, then drop it. */
void fm1d_screen_abort (const char* port);
void fm1d_screen_frame (const uint16_t* rgb565, uint32_t w, uint32_t h);
/** Sim LED fractions (41). Null or n 0 turns the hardware LEDs off. */
void fm1d_screen_leds (const float* fractions, uint32_t n);
/** Look for Bridge and bind it. Cheap when already bound. */
void fm1d_screen_maintain (void);

typedef struct Fm1dPanelEvent
{
    uint8_t kind;
    uint8_t id;
    int16_t value;
} Fm1dPanelEvent;

/** 1 if a panel event from Bridge was waiting (key, button, encoder, or MASTER). */
int fm1d_panel_poll (Fm1dPanelEvent* out);

/** Shrub's editor link: HELLO, then WATCH 1 (parameter records, not the screen).
    The engine pointer is whatever fm1d_shrub_set_engine last saw (null is fine).
    on_status runs on the link thread: connected 0 means it is not Shrub. */
typedef void (*Fm1dShrubFn) (void* user, int connected, const char* utf8);
void fm1d_shrub_set_engine (void* engine);
void fm1d_shrub_stop (void);
bool fm1d_shrub_start (const char* port, const char* identity, void* user, Fm1dShrubFn on_status);

#ifdef __cplusplus
}
#endif