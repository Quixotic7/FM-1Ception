#pragma once

#include <JuceHeader.h>
#include <array>
#include <bitset>
#include <memory>
#include <mutex>
#include <set>
#include <vector>
#include "EngineHandle.h"
#include "rfm/session.h"
#include "rfm/fake.h"

namespace fm1c
{
//==============================================================================
// A real FM-1 running RemoteFM1 (github.com/Quixotic7/RemoteFM1) as the panel of the selected
// engine. RemoteFM1 is a firmware that does almost nothing by itself: it sends every key, button,
// encoder and the MASTER pot to the computer as plain MIDI, and shows the screen and LEDs the
// computer sends back (protocol v2, its docs/PROTOCOL.md).
//
// The protocol work is libremotefm1's portable core (ThirdParty/libremotefm1, MPL-2.0): discovery
// by HELLO, the session, the tile encoder and its pacing (USB-MIDI, and Bluetooth MIDI, which it
// paces and sends lossy for the link's few KB/s), and the panel decoder. This class gives it
// JUCE's MIDI ports and the engine:
//
//   unit -> engine   keys and buttons as the matrix ids the engine takes (fm1e_key), with the
//                    keys' velocity and pressure where the unit has them (RemoteFM1 0.3.1); the
//                    encoders as fm1e_enc (the same matrix order on both sides); MASTER as the
//                    engine's MASTER parameter, picked up once the pot passes the parameter's
//                    value (no jump when a session starts); the unit's TRS MIDI in as the
//                    plugin's MIDI in
//   engine -> unit   its screen and LEDs; an engine switched off, or empty, shows a screen
//                    saying so
//
// One link per process, whatever the number of plugin instances (each holds it through a
// juce::SharedResourcePointer; the last one to go ends the unit's session): the instance it
// follows (the owner) is the first one opened, or the one MENU > RemoteFM1 Panel last asked for. It follows
// the owner's selected engine, so selecting another engine moves the unit to it. Everything runs
// on the link's own thread: the unit plays the engine with the plugin's window closed too.
//
// A unit running FM-1Ception's own Bridge firmware also answers RemoteFM1's HELLO. It is left
// alone here: MENU > Attached FM-1 drives it.
//==============================================================================
class RemoteFM1Link
{
public:
    /** What the link plays: a plugin instance. Its calls come on the link's thread, never two at once. */
    struct Host
    {
        virtual ~Host() = default;
        /** The engine the unit should follow (null: that slot is switched off); slot says which. */
        virtual std::shared_ptr<EngineHandle> remoteEngine (int& slot) = 0;
        /** The MASTER parameter of `slot`, 0..1. */
        virtual float remoteMaster (int slot) = 0;
        /** Set it (from the unit's MASTER pot). */
        virtual void setRemoteMaster (int slot, float value) = 0;
        /** The unit's TRS MIDI in: whole messages, each with its status byte. */
        virtual void remoteMidiIn (const juce::uint8* msgs, int n) = 0;
    };

    enum class State { off, looking, connecting, connected };

    struct Status
    {
        State state = State::off;
        juce::String port;        // the MIDI port the session runs on
        juce::String version;     // the unit's RemoteFM1 version
        bool bluetooth = false;
        int slot = -1;            // the engine followed
        juce::uint32 events = 0;  // panel events applied to an engine
        juce::uint32 frames = 0;  // frames sent
        juce::uint32 acks = 0;    // ... and acknowledged by the unit
        juce::uint32 decodeErrors = 0;
        juce::uint32 unitEvents = 0;   // panel events heard from the unit (MASTER included)
        juce::uint32 plainMidi = 0;    // non-SysEx messages the ports received
        // what came in, by kind (diagnostics)
        juce::uint32 keys = 0, keysWithVel = 0, presses = 0, buttons = 0, encoders = 0, masters = 0;
        int velMin = 0, velMax = 0;
        juce::uint32 touch = 0;        // RFM_TOUCH_F_* in force on the unit
        juce::uint32 ignored = 0;      // panel MIDI the decoder discarded
        bool masterPicked = false;
        float masterKnob = -1.0f;      // the pot's last position, 0..1
        juce::uint32 screens = 0;      // new screens handed to the encoder
        juce::uint32 ackMsAvg = 0, ackMsMax = 0, pendingTiles = 0, bodyBytes = 0;
        juce::String why;         // the session's last state change
    };

    /** The process's link (through juce::SharedResourcePointer): its thread runs while it lives. */
    RemoteFM1Link();

    /** Links made from now on open no MIDI port (the smoke test's processors: a unit plugged into
        the machine running it is left alone). */
    static void stayOffline();

    /** A link with no thread and no MIDI ports, talking to `fake` (libremotefm1's fake unit):
        call step() to run it. For the smoke test. */
    explicit RemoteFM1Link (rfm_fake_t* fake);
    ~RemoteFM1Link();

    void attach (Host*);
    void detach (Host*);
    void makeOwner (Host*);
    bool isOwner (const Host*) const;
    int numHosts() const;

    /** On by default; kept in the user's settings. */
    void setEnabled (bool on);
    bool isEnabled() const noexcept { return enabled.load(); }

    Status status() const;
    /** The engine's LEDs at RemoteFM1's four levels, steadily. Each LED's lit fraction is a short sample,
        so one near a level's edge would jump between levels every frame (the unit's LEDs flicker): it is
        smoothed a little, and a level is left only once the LED is well under it (hysteresis). */
    struct LedLevels
    {
        static constexpr float kFull = 0.08f;                       // a fully lit LED's fraction (as in EngineView)
        static constexpr float kUp[4] = { 1.0f / 32, 0.07f, 0.2f, 0.5f }; // faint, dim, mid, lit (of kFull)
        static constexpr float kDown = 0.7f;                        // a level is left under kUp * kDown

        void reset() noexcept { smooth.fill (0.0f); level.fill (0); }
        /** One frame's fractions (FM1E_LEDS of them; nullptr: all dark). */
        void update (const float* fractions) noexcept;
        /** 0 dark .. 4 lit */
        int levelOf (int id) const noexcept { return level[(size_t) id]; }
        void planes (rfm_leds_t& out) const noexcept;

    private:
        std::array<float, 41> smooth {};
        std::array<juce::uint8, 41> level {};
    };

    /** A unit is the panel now (lock-free: the audio thread asks). */
    bool isActive() const noexcept { return active.load(); }

    /** One of the unit's panel events as plain MIDI (keys: notes on channel 16; buttons: notes 0..13
        on channel 15; encoders and MASTER: CCs 16..22, 7 and 39 on channel 15). A host listening to
        every MIDI input passes them to the plugin too; played, each key would sound twice. */
    static bool isPanelMidi (const juce::uint8* d, int n) noexcept
    {
        if (n < 3)
            return false;
        const int status = d[0] & 0xF0, ch = d[0] & 0x0F;
        if (ch == 15)
            return (status == 0x90 || status == 0x80 || status == 0xA0) && d[1] >= 53 && d[1] < 53 + 27;
        if (ch == 14)
            return ((status == 0x90 || status == 0x80) && d[1] < 14)
                   || (status == 0xB0 && (d[1] == 7 || d[1] == 39 || (d[1] >= 16 && d[1] <= 22)));
        return false;
    }
    /** One line for the menu. */
    juce::String describe (const Host* asker) const;

    /** One turn of the loop (the thread calls it every 2 ms). */
    void step (juce::uint32 nowMs);

private:
    struct Port;
    struct Runner;

    void openSession();
    void closeSession();
    void scan();
    void removePort (size_t i);
    void pumpPorts (juce::uint32 now);
    void sendScreen (juce::uint32 now);
    void retarget (std::shared_ptr<EngineHandle> e, int slot);
    void letGo();
    void applyEvent (const rfm_event_t&);
    void updateStatus();

    static void onEvent (void*, const rfm_event_t*);
    static void onState (void*, int, const char*);
    static void onRescan (void*);
    static void onLog (void*, const char*);
    static void onMidiIn (void*, const juce::uint8*, juce::uint32);
    static int writeFake (void*, const juce::uint8*, juce::uint32);

    static juce::File settingsFile();

    rfm_fake_t* const fake;
    std::unique_ptr<Runner> runner;

    // the hosts: taken by step() for its whole turn, so a detached host is never called again
    mutable std::recursive_mutex hostsLock;
    std::vector<Host*> hosts;
    Host* owner = nullptr;

    std::atomic<bool> enabled { true };

    // the link thread's own
    rfm_session_t* session = nullptr;
    std::atomic<bool> live { false };        // a session is open (it is ended before the thread stops)
    std::atomic<bool> active { false };      // ... and a unit is the panel
    int fakeLink = -1;
    std::vector<std::unique_ptr<Port>> ports;
    std::set<juce::String> bridges;          // ports a Bridge answered on: not ours
    bool wantScan = true, stopping = false;
    juce::uint32 lastScan = 0, stopAt = 0, nextFrame = 0;
    std::shared_ptr<EngineHandle> target;
    int targetSlot = -1;
    bool targetBooted = false;
    std::bitset<41> held;                    // matrix ids down on the target
    std::array<juce::uint8, 27> keyVel {};
    bool masterPicked = false;
    float masterKnob = -1.0f;
    std::vector<juce::uint16> lcd, sent, wire;   // wire: lcd with each pixel's bytes big-endian in memory
    bool sentValid = false;
    std::vector<float> leds;
    LedLevels ledLevels;
    juce::uint32 screensSubmitted = 0;

    mutable std::mutex statusLock;
    Status st;

    JUCE_DECLARE_NON_COPYABLE (RemoteFM1Link)
};
} // namespace fm1c
