#include "RemoteFM1Link.h"
#include "FirmwarePrefs.h"
#include "fm1ception_device.h"

extern "C" {
#include "remote_proto.h"
}

namespace fm1c
{
namespace
{
constexpr juce::uint32 kFps = 30;           // frames a second over USB (libremotefm1 paces Bluetooth itself)
constexpr juce::uint32 kScanMs = 3000;      // look for new ports this often while no unit answers
constexpr juce::uint32 kStopMs = 600;       // a SESSION end's ACK, at most

/** The matrix (hal/fm1_input.h FM1_KEYMAP): the id at (row bit, column). The LEDs are on the same
    lines, so an LED's bit in RemoteFM1's LEDS column byte is its key's row bit. */
constexpr juce::int8 kKeymap[6][11] = {
    { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 },
    {  5, 11,  4, 10,  3,  9,  2,  8, -1, -1, -1 },
    { 34, 35, 36, 37, 38, 40, 39, 13,  7,  6, 12 },
    { 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33 },
    {  0,  1, 15, 14, 17, 16, 19, 18, 20, 21, 22 },
    { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 },
};

} // namespace

/* Each LED's fraction of time lit (a fully lit one is on about 1 tick in 11 of the matrix scan: kFull)
   comes from a ~30 ms window, so it wobbles from frame to frame. Some firmwares leave LEDs right on a
   level's edge (choralroot's keys glow at 0.01..0.02 of full); taken as it comes, those flicker on the
   unit. The faint level starts where FM-1Ception's own panel starts showing an LED (1/32 of full: its
   16 steps, rounded), the value is smoothed a little (a blink still shows within a frame or two), and
   a level is only left once the LED is well under it. */
void RemoteFM1Link::LedLevels::update (const float* f) noexcept
{
    if (f == nullptr)
    {
        reset();
        return;
    }
    for (size_t i = 0; i < level.size(); ++i)
    {
        const float b = juce::jmax (0.0f, f[i] / kFull);
        auto& s = smooth[i];
        s += (b - s) * 0.5f;
        int l = level[i];
        while (l < 4 && s >= kUp[l])
            ++l;
        while (l > 0 && s < kUp[l - 1] * kDown)
            --l;
        level[i] = (juce::uint8) l;
    }
}

void RemoteFM1Link::LedLevels::planes (rfm_leds_t& l) const noexcept
{
    std::memset (&l, 0, sizeof (l));
    for (int row = 1; row <= 4; ++row)
        for (int col = 0; col < 11; ++col)
        {
            const int id = kKeymap[row][col];
            if (id < 0)
                continue;
            const auto bit = (juce::uint8) (1u << row);
            switch (level[(size_t) id])
            {
                case 4: l.lit[col] |= bit; break;
                case 3: l.mid[col] |= bit; break;
                case 2: l.dim[col] |= bit; break;
                case 1: l.faint[col] |= bit; break;
                default: break;
            }
        }
}

namespace
{

//==============================================================================
// The screen an engine with nothing to show sends: a 5 x 7 font, no fonts or graphics context
// needed on the link's thread.
struct Glyph { char c; juce::uint8 col[5]; };
constexpr Glyph kFont[] = {
    { ' ', { 0x00, 0x00, 0x00, 0x00, 0x00 } }, { '-', { 0x08, 0x08, 0x08, 0x08, 0x08 } },
    { '.', { 0x00, 0x60, 0x60, 0x00, 0x00 } }, { '/', { 0x20, 0x10, 0x08, 0x04, 0x02 } },
    { ':', { 0x00, 0x36, 0x36, 0x00, 0x00 } }, { '(', { 0x00, 0x1C, 0x22, 0x41, 0x00 } },
    { ')', { 0x00, 0x41, 0x22, 0x1C, 0x00 } },
    { '0', { 0x3E, 0x51, 0x49, 0x45, 0x3E } }, { '1', { 0x00, 0x42, 0x7F, 0x40, 0x00 } },
    { '2', { 0x42, 0x61, 0x51, 0x49, 0x46 } }, { '3', { 0x21, 0x41, 0x45, 0x4B, 0x31 } },
    { '4', { 0x18, 0x14, 0x12, 0x7F, 0x10 } }, { '5', { 0x27, 0x45, 0x45, 0x45, 0x39 } },
    { '6', { 0x3C, 0x4A, 0x49, 0x49, 0x30 } }, { '7', { 0x01, 0x71, 0x09, 0x05, 0x03 } },
    { '8', { 0x36, 0x49, 0x49, 0x49, 0x36 } }, { '9', { 0x06, 0x49, 0x49, 0x29, 0x1E } },
    { 'A', { 0x7E, 0x11, 0x11, 0x11, 0x7E } }, { 'B', { 0x7F, 0x49, 0x49, 0x49, 0x36 } },
    { 'C', { 0x3E, 0x41, 0x41, 0x41, 0x22 } }, { 'D', { 0x7F, 0x41, 0x41, 0x22, 0x1C } },
    { 'E', { 0x7F, 0x49, 0x49, 0x49, 0x41 } }, { 'F', { 0x7F, 0x09, 0x09, 0x09, 0x01 } },
    { 'G', { 0x3E, 0x41, 0x49, 0x49, 0x7A } }, { 'H', { 0x7F, 0x08, 0x08, 0x08, 0x7F } },
    { 'I', { 0x00, 0x41, 0x7F, 0x41, 0x00 } }, { 'J', { 0x20, 0x40, 0x41, 0x3F, 0x01 } },
    { 'K', { 0x7F, 0x08, 0x14, 0x22, 0x41 } }, { 'L', { 0x7F, 0x40, 0x40, 0x40, 0x40 } },
    { 'M', { 0x7F, 0x02, 0x0C, 0x02, 0x7F } }, { 'N', { 0x7F, 0x04, 0x08, 0x10, 0x7F } },
    { 'O', { 0x3E, 0x41, 0x41, 0x41, 0x3E } }, { 'P', { 0x7F, 0x09, 0x09, 0x09, 0x06 } },
    { 'Q', { 0x3E, 0x41, 0x51, 0x21, 0x5E } }, { 'R', { 0x7F, 0x09, 0x19, 0x29, 0x46 } },
    { 'S', { 0x46, 0x49, 0x49, 0x49, 0x31 } }, { 'T', { 0x01, 0x01, 0x7F, 0x01, 0x01 } },
    { 'U', { 0x3F, 0x40, 0x40, 0x40, 0x3F } }, { 'V', { 0x1F, 0x20, 0x40, 0x20, 0x1F } },
    { 'W', { 0x3F, 0x40, 0x38, 0x40, 0x3F } }, { 'X', { 0x63, 0x14, 0x08, 0x14, 0x63 } },
    { 'Y', { 0x07, 0x08, 0x70, 0x08, 0x07 } }, { 'Z', { 0x61, 0x51, 0x49, 0x45, 0x43 } },
};

constexpr juce::uint16 rgb565 (int r, int g, int b)
{
    return (juce::uint16) (((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

/** One line, centred, `scale` pixels a font pixel. */
void text (std::vector<juce::uint16>& lcd, const juce::String& s, int y, int scale, juce::uint16 colour)
{
    const auto up = s.toUpperCase();
    const int w = up.length() * 6 * scale - scale;
    int x = (FM1E_LCD_W - w) / 2;
    for (auto ch : up)
    {
        const Glyph* g = nullptr;
        for (const auto& f : kFont)
            if (f.c == (char) ch)
                g = &f;
        if (g != nullptr)
            for (int cx = 0; cx < 5; ++cx)
                for (int cy = 0; cy < 7; ++cy)
                    if ((g->col[cx] >> cy) & 1)
                        for (int dy = 0; dy < scale; ++dy)
                            for (int dx = 0; dx < scale; ++dx)
                            {
                                const int px = x + cx * scale + dx, py = y + cy * scale + dy;
                                if (px >= 0 && px < FM1E_LCD_W && py >= 0 && py < FM1E_LCD_H)
                                    lcd[(size_t) (py * FM1E_LCD_W + px)] = colour;
                            }
        x += 6 * scale;
    }
}

void idleScreen (std::vector<juce::uint16>& lcd, int slot, const char* what, const char* hint)
{
    std::fill (lcd.begin(), lcd.end(), (juce::uint16) 0);
    const auto amber = rgb565 (255, 176, 48), silk = rgb565 (220, 214, 200), dim = rgb565 (120, 116, 108);
    text (lcd, "FM-1CEPTION", 36, 2, amber);
    text (lcd, slot >= 0 ? "ENGINE " + juce::String (slot + 1) : juce::String ("NO ENGINE"), 84, 4, silk);
    text (lcd, what, 140, 2, silk);
    text (lcd, hint, 184, 1, dim);
}

/** A HELLO_R from FM-1Ception's own Bridge firmware (identity FM-1_902), which answers RemoteFM1
    too: MENU > Attached FM-1 drives that one. */
bool isBridgeHello (const juce::uint8* d, int n)
{
    if (n < 8 || d[0] != 0xF0 || d[1] != RF_SX_ID0 || d[2] != RF_SX_ID1 || d[3] != RF_SX_ID2 || d[4] != RFM_HELLO_R
        || d[n - 1] != 0xF7)
        return false;
    juce::uint8 body[96] {};
    const auto packed = (juce::uint32) juce::jmin (n - 6, (int) rf_packed_len (sizeof (body) - 8));
    const auto len = rf_unpack7 (d + 5, packed, body);
    if (len < RFM_HELLO_LEN)
        return false;
    const auto identity = juce::String ((const char*) body + RFM_HELLO_IDENTITY, 8);
    const auto fw = juce::String ((const char*) body + RFM_HELLO_FWVER, 8);
    return identity.startsWith ("FM-1_90") || fw.startsWith ("bridge");
}

/** A MIDI port pair worth a HELLO: RemoteFM1 is "FM-1" over USB and "FM-1 XXXX" over Bluetooth
    (an SMK-37 running it is seen as an FM-1). Every other port is left alone. */
bool looksLikeFm1 (const juce::String& name)
{
    const auto n = name.toUpperCase();
    return n.contains ("FM-1") || n.contains ("FM1") || n.contains ("REMOTEFM") || n.contains ("SMK");
}
} // namespace

//==============================================================================
struct RemoteFM1Link::Port final : juce::MidiInputCallback
{
    juce::String name, inId, outId;
    std::unique_ptr<juce::MidiInput> in;
    std::unique_ptr<juce::MidiOutput> out;
    int link = -1;
    std::mutex mu;
    std::vector<juce::uint8> rx;
    std::atomic<bool> bridge { false };
    std::atomic<juce::uint32> plain { 0 };

    ~Port() override
    {
        if (in != nullptr)
            in->stop();
        in.reset();
    }

    void handleIncomingMidiMessage (juce::MidiInput*, const juce::MidiMessage& m) override
    {
        const auto* d = m.getRawData();
        const int n = m.getRawDataSize();
        if (n <= 0 || bridge.load())
            return;
        if (isBridgeHello (d, n))
        {
            bridge = true;
            return;
        }
        if (d[0] != 0xF0)
            ++plain;
        const std::lock_guard<std::mutex> g (mu);
        if (rx.size() + (size_t) n <= (1u << 20))
            rx.insert (rx.end(), d, d + n);
    }

    /** The session writes whole messages: SysEx, and none other in practice. */
    static int write (void* ctx, const juce::uint8* p, juce::uint32 n)
    {
        auto* self = static_cast<Port*> (ctx);
        if (self->out == nullptr)
            return -1;
        juce::uint32 i = 0;
        while (i < n)
        {
            juce::uint32 len = 0;
            const auto s = p[i];
            if (s == 0xF0)
            {
                juce::uint32 j = i + 1;
                while (j < n && p[j] != 0xF7)
                    ++j;
                if (j == n)
                    return 0;   // (never: the session writes whole messages)
                len = j - i + 1;
            }
            else if (s >= 0xF8)
                len = 1;
            else if (s >= 0x80)
                len = (s & 0xF0) == 0xC0 || (s & 0xF0) == 0xD0 ? 2 : 3;
            else
            {
                ++i;
                continue;
            }
            if (i + len > n)
                return 0;
            self->out->sendMessageNow (juce::MidiMessage (p + i, (int) len));
            i += len;
        }
        return 0;
    }
};

//==============================================================================
struct RemoteFM1Link::Runner final : juce::Thread
{
    explicit Runner (RemoteFM1Link& l) : juce::Thread ("RemoteFM1"), link (l) {}
    ~Runner() override { stopThread (3000); }

    void run() override
    {
        while (! threadShouldExit())
        {
            link.step (juce::Time::getMillisecondCounter());
            wait (2);
        }
        link.closeSession();
    }

    RemoteFM1Link& link;
};

//==============================================================================
static std::atomic<bool> offline { false };

void RemoteFM1Link::stayOffline()
{
    offline = true;
}

RemoteFM1Link::RemoteFM1Link() : fake (nullptr)
{
    const auto v = juce::JSON::parse (settingsFile());
    enabled = (bool) v.getProperty ("enabled", true) && ! offline.load();
    runner = std::make_unique<Runner> (*this);
    runner->startThread (juce::Thread::Priority::high);
}

RemoteFM1Link::RemoteFM1Link (rfm_fake_t* f) : fake (f) {}

RemoteFM1Link::~RemoteFM1Link()
{
    // every host has detached by now, so the thread is ending the session (SESSION 0: the unit
    // goes back to its own screen); give it the time that takes
    if (runner != nullptr)
        for (int i = 0; i < 100 && live.load(); ++i)
            juce::Thread::sleep (10);
    runner.reset();   // (it closes whatever is left as it ends)
    closeSession();
}

juce::File RemoteFM1Link::settingsFile()
{
    return prefs::folder().getParentDirectory().getChildFile ("RemoteFM1.json");
}

//==============================================================================
void RemoteFM1Link::attach (Host* h)
{
    const std::lock_guard<std::recursive_mutex> g (hostsLock);
    if (std::find (hosts.begin(), hosts.end(), h) == hosts.end())
        hosts.push_back (h);
    if (owner == nullptr)
        owner = h;
}

void RemoteFM1Link::detach (Host* h)
{
    const std::lock_guard<std::recursive_mutex> g (hostsLock);
    hosts.erase (std::remove (hosts.begin(), hosts.end(), h), hosts.end());
    if (owner == h)
    {
        // its engines go with it: nothing is let go of on them, they are being destroyed
        held.reset();
        target.reset();
        targetSlot = -1;
        owner = hosts.empty() ? nullptr : hosts.front();
        sentValid = false;
    }
}

void RemoteFM1Link::makeOwner (Host* h)
{
    const std::lock_guard<std::recursive_mutex> g (hostsLock);
    if (std::find (hosts.begin(), hosts.end(), h) == hosts.end() || owner == h)
        return;
    letGo();
    target.reset();
    targetSlot = -1;
    owner = h;
    sentValid = false;
}

bool RemoteFM1Link::isOwner (const Host* h) const
{
    const std::lock_guard<std::recursive_mutex> g (hostsLock);
    return owner == h;
}

int RemoteFM1Link::numHosts() const
{
    const std::lock_guard<std::recursive_mutex> g (hostsLock);
    return (int) hosts.size();
}

void RemoteFM1Link::setEnabled (bool on)
{
    enabled = on;
    if (fake != nullptr || offline.load())
        return;
    auto* obj = new juce::DynamicObject();
    obj->setProperty ("enabled", on);
    const auto f = settingsFile();
    f.getParentDirectory().createDirectory();
    f.replaceWithText (juce::JSON::toString (juce::var (obj)));
}

RemoteFM1Link::Status RemoteFM1Link::status() const
{
    const std::lock_guard<std::mutex> g (statusLock);
    return st;
}

juce::String RemoteFM1Link::describe (const Host* asker) const
{
    const auto s = status();
    if (! isEnabled())
        return "Off";
    if (! isOwner (asker))
        return "Following another FM-1Ception";
    switch (s.state)
    {
        case State::off:        return "Off";
        case State::looking:    return "Looking for an FM-1 running RemoteFM1";
        case State::connecting: return "Connecting to " + s.port;
        case State::connected:
            return "Connected: " + s.port + (s.bluetooth ? " (Bluetooth" : " (USB") + ", RemoteFM1 " + s.version + ")"
                   + (s.slot >= 0 ? ", Engine " + juce::String (s.slot + 1) : juce::String());
    }
    return {};
}

//==============================================================================
void RemoteFM1Link::openSession()
{
    rfm_session_cfg_t cfg;
    rfm_session_cfg_default (&cfg);
    cfg.fps = kFps;
    cfg.transport = RFM_T_MIDI;   // SysEx over USB or Bluetooth MIDI (the vendor bulk pipe needs libusb)
    cfg.host_name = "FM-1Ception";
    cfg.key_touch = RFM_TOUCH_F_VEL | RFM_TOUCH_F_PRESS;

    rfm_session_cb_t cb {};
    cb.ctx = this;
    cb.event = onEvent;
    cb.state = onState;
    cb.rescan = onRescan;
    cb.log = onLog;
    cb.midi_in = onMidiIn;
    session = rfm_session_new (&cfg, &cb);
    live = true;
    stopping = false;
    wantScan = true;
    lastScan = juce::Time::getMillisecondCounter() - kScanMs - 1;
    sentValid = false;
    masterPicked = false;
    masterKnob = -1.0f;
    if (fake != nullptr)
        fakeLink = rfm_session_add_link (session, RFM_LINK_SX, writeFake, this, "fake");
}

void RemoteFM1Link::closeSession()
{
    letGo();
    ports.clear();   // (a Port stops its input first)
    if (session != nullptr)
        rfm_session_free (session);
    session = nullptr;
    live = false;
    active = false;
    fakeLink = -1;
    stopping = false;
    target.reset();
    targetSlot = -1;
    const std::lock_guard<std::mutex> g (statusLock);
    st = {};
}

void RemoteFM1Link::scan()
{
    lastScan = juce::Time::getMillisecondCounter();
    wantScan = false;
    if (fake != nullptr)
        return;

    const auto ins = juce::MidiInput::getAvailableDevices();
    const auto outs = juce::MidiOutput::getAvailableDevices();
    auto present = [] (const juce::Array<juce::MidiDeviceInfo>& list, const juce::String& id)
    {
        for (const auto& d : list)
            if (d.identifier == id)
                return true;
        return false;
    };

    for (size_t i = ports.size(); i-- > 0;)
        if (! present (ins, ports[i]->inId) || ! present (outs, ports[i]->outId))
            removePort (i);
    for (auto it = bridges.begin(); it != bridges.end();)
    {
        bool still = false;
        for (const auto& d : outs)
            still = still || d.name == *it;
        it = still ? std::next (it) : bridges.erase (it);
    }

    for (const auto& o : outs)
    {
        if (! looksLikeFm1 (o.name) || bridges.count (o.name) != 0)
            continue;
        bool open = false;
        for (const auto& p : ports)
            open = open || p->outId == o.identifier;
        if (open)
            continue;
        for (const auto& i : ins)
        {
            if (i.name != o.name)
                continue;
            bool taken = false;
            for (const auto& p : ports)
                taken = taken || p->inId == i.identifier;
            if (taken)
                continue;

            auto port = std::make_unique<Port>();
            port->name = o.name;
            port->inId = i.identifier;
            port->outId = o.identifier;
            port->out = juce::MidiOutput::openDevice (o.identifier);
            port->in = juce::MidiInput::openDevice (i.identifier, port.get());
            if (port->out == nullptr || port->in == nullptr)
                break;   // (busy: another program has it, on Windows)
            port->in->start();
            port->link = rfm_session_add_link (session, RFM_LINK_SX, Port::write, port.get(), o.name.toRawUTF8());
            if (port->link < 0)
                break;
            ports.push_back (std::move (port));
            break;
        }
    }
}

void RemoteFM1Link::removePort (size_t i)
{
    if (ports[i]->link >= 0 && session != nullptr)
        rfm_session_remove_link (session, ports[i]->link, juce::Time::getMillisecondCounter());
    ports.erase (ports.begin() + (std::ptrdiff_t) i);
}

void RemoteFM1Link::pumpPorts (juce::uint32 now)
{
    std::vector<juce::uint8> buf;
    for (size_t i = ports.size(); i-- > 0;)
    {
        auto& p = *ports[i];
        if (p.bridge.load())
        {
            bridges.insert (p.name);
            removePort (i);
            continue;
        }
        {
            const std::lock_guard<std::mutex> g (p.mu);
            buf.swap (p.rx);
        }
        if (! buf.empty())
            rfm_session_rx (session, p.link, buf.data(), (juce::uint32) buf.size(), now);
        buf.clear();
    }
    if (fake != nullptr)
    {
        static juce::uint8 tmp[1 << 16];
        rfm_fake_poll (fake, now);
        if (const auto n = rfm_fake_take_sx (fake, tmp, sizeof (tmp)))
            rfm_session_rx (session, fakeLink, tmp, n, now);
    }
}

//==============================================================================
void RemoteFM1Link::retarget (std::shared_ptr<EngineHandle> e, int slot)
{
    if (e != target)
    {
        letGo();
        target = std::move (e);
        sentValid = false;
        ledLevels.reset();
    }
    if (slot != targetSlot)
    {
        targetSlot = slot;
        masterPicked = false;
        masterKnob = -1.0f;
    }
}

/** Every key and button the unit holds down on the engine comes up (the engine is changing, or the
    session ended). */
void RemoteFM1Link::letGo()
{
    if (target != nullptr && held.any())
        for (int id = 0; id < 41; ++id)
            if (held[(size_t) id])
                fm1e_key (target->get(), (juce::uint8) id, false);
    held.reset();
}

void RemoteFM1Link::sendScreen (juce::uint32 now)
{
    nextFrame = now + 1000 / kFps;
    int slot = -1;
    auto e = owner->remoteEngine (slot);
    retarget (std::move (e), slot);

    if (lcd.size() != (size_t) (FM1E_LCD_W * FM1E_LCD_H))
    {
        lcd.assign ((size_t) (FM1E_LCD_W * FM1E_LCD_H), 0);
        leds.assign ((size_t) FM1E_LEDS, 0.0f);
    }

    rfm_leds_t l;
    if (target == nullptr)
    {
        idleScreen (lcd, slot, "SWITCHED OFF", "TURN IT ON IN FM-1CEPTION");
        ledLevels.update (nullptr);
    }
    else
    {
        Fm1eStatus status {};
        fm1e_view (target->get(), lcd.data(), leds.data(), &status);
        if (! target->hasFirmware())
        {
            idleScreen (lcd, slot, "NO FIRMWARE", "LOAD ONE IN FM-1CEPTION");
            ledLevels.update (nullptr);
        }
        else
        {
            if (status.halted)
                idleScreen (lcd, slot, "FIRMWARE STOPPED", "IT RAN CODE THE EMULATOR DOES NOT KNOW");
            ledLevels.update (leds.data());
        }
    }

    if (! sentValid || lcd != sent)
    {
        // the engine's pixels are RGB565 values in host order; the encoder wants each slot to hold the pixel's two
        // bytes big-endian in memory (emu_hal_t.lcd's layout, as RemoteFM1's web host also swaps them)
        wire.resize (lcd.size());
        for (size_t i = 0; i < lcd.size(); ++i)
            wire[i] = juce::ByteOrder::swapIfLittleEndian (lcd[i]);
        rfm_session_set_frame (session, wire.data());
        ++screensSubmitted;
        sent = lcd;
        sentValid = true;
    }
    ledLevels.planes (l);
    rfm_session_set_leds (session, &l);
}

//==============================================================================
void RemoteFM1Link::step (juce::uint32 now)
{
    const std::lock_guard<std::recursive_mutex> g (hostsLock);

    // a firmware update of a unit holds the port and every engine: keep off it
    const bool want = enabled.load() && owner != nullptr && ! fm1d_busy();
    if (! want)
    {
        if (session == nullptr)
            return;
        if (! stopping)
        {
            letGo();
            rfm_session_stop (session, now);
            stopping = true;
            stopAt = now;
        }
        pumpPorts (now);
        rfm_session_poll (session, now);
        if (rfm_session_state (session) == RFM_S_STOPPED || now - stopAt > kStopMs)
            closeSession();
        return;
    }

    if (session == nullptr || stopping)
    {
        closeSession();
        openSession();
    }
    // ports are listed when the session opens, then while no unit answers, at most every kScanMs
    // (listing MIDI devices is slow on some systems)
    if ((wantScan || rfm_session_state (session) == RFM_S_DISCOVER) && now - lastScan > kScanMs)
        scan();

    pumpPorts (now);
    if ((juce::int32) (now - nextFrame) >= 0)
        sendScreen (now);
    rfm_session_poll (session, now);
    pumpPorts (now);
    updateStatus();
}

void RemoteFM1Link::updateStatus()
{
    Status s;
    const int state = rfm_session_state (session);
    s.state = state == RFM_S_ACTIVE ? State::connected : state == RFM_S_STARTING ? State::connecting : State::looking;
    active = state == RFM_S_ACTIVE;
    const int fl = rfm_session_frame_link (session);
    if (fl >= 0)
    {
        if (fake != nullptr && fl == fakeLink)
            s.port = "fake";
        for (const auto& p : ports)
            if (p->link == fl)
                s.port = p->name;
    }
    if (const auto* h = rfm_session_hello (session); h != nullptr && s.state != State::looking)
    {
        s.version = juce::String (h->fw_ver[0] != 0 ? h->fw_ver : h->ver);
        s.bluetooth = rfm_hello_is_ble (h) != 0;
    }
    rfm_session_stats_t stats;
    rfm_session_stats (session, &stats);
    s.frames = stats.frames;
    s.acks = stats.acks;
    s.decodeErrors = stats.decode_errs;
    s.unitEvents = stats.events;
    s.touch = stats.touch;
    if (const auto* panel = rfm_session_panel (session))
        s.ignored = panel->ignored;
    s.masterPicked = masterPicked;
    s.masterKnob = masterKnob;
    s.screens = screensSubmitted;
    s.ackMsAvg = stats.acks ? stats.ack_ms_sum / stats.acks : 0;
    s.ackMsMax = stats.ack_ms_max;
    s.pendingTiles = stats.pending;
    s.bodyBytes = stats.body_bytes;
    for (const auto& p : ports)
        s.plainMidi += p->plain.load();
    s.slot = targetSlot;

    const std::lock_guard<std::mutex> g (statusLock);
    s.events = st.events;
    s.why = st.why;
    s.keys = st.keys;
    s.keysWithVel = st.keysWithVel;
    s.presses = st.presses;
    s.buttons = st.buttons;
    s.encoders = st.encoders;
    s.masters = st.masters;
    s.velMin = st.velMin;
    s.velMax = st.velMax;
    st = s;
}

//==============================================================================
void RemoteFM1Link::applyEvent (const rfm_event_t& ev)
{
    if (owner == nullptr)
        return;

    {
        const std::lock_guard<std::mutex> g (statusLock);
        switch (ev.type)
        {
            case RFM_EV_KEY:
                if (ev.value != 0)
                {
                    ++st.keys;
                    if (ev.vel > 0)
                    {
                        st.velMin = st.keysWithVel == 0 ? ev.vel : juce::jmin (st.velMin, (int) ev.vel);
                        st.velMax = juce::jmax (st.velMax, (int) ev.vel);
                        ++st.keysWithVel;
                    }
                }
                break;
            case RFM_EV_PRESS:  ++st.presses; break;
            case RFM_EV_BUTTON: st.buttons += ev.value != 0; break;
            case RFM_EV_ENC:    ++st.encoders; break;
            case RFM_EV_MASTER: ++st.masters; break;
            default: break;
        }
    }

    if (ev.type == RFM_EV_MASTER)
    {
        if (targetSlot < 0)
            return;
        // picked up: once the pot comes to the parameter's value (or crosses it), not before
        const float v = juce::jlimit (0.0f, 1.0f, (float) ev.value / 1023.0f);
        if (! masterPicked)
        {
            const float cur = owner->remoteMaster (targetSlot);
            masterPicked = std::abs (v - cur) < 0.02f || (masterKnob >= 0.0f && (masterKnob - cur) * (v - cur) <= 0.0f);
            masterKnob = v;
            if (! masterPicked)
                return;
        }
        masterKnob = v;
        owner->setRemoteMaster (targetSlot, v);
        return;
    }

    if (target == nullptr)
        return;
    auto* e = target->get();
    switch (ev.type)
    {
        case RFM_EV_KEY:
        {
            if (ev.index >= 27)
                return;
            const auto id = (juce::uint8) (14 + ev.index);
            const bool down = ev.value != 0;
            if (down == held[id])
                return;
            if (down && ev.vel > 0)
            {
                fm1e_key_vel (e, ev.vel);
                keyVel[ev.index] = ev.vel;
            }
            held[id] = down;
            fm1e_key (e, id, down);
            break;
        }
        case RFM_EV_BUTTON:
        {
            if (ev.index >= 14)
                return;
            const bool down = ev.value != 0;
            if (down == held[ev.index])
                return;
            held[ev.index] = down;
            fm1e_key (e, ev.index, down);
            break;
        }
        case RFM_EV_ENC:
            if (ev.index >= 7 || ev.value == 0)
                return;
            fm1e_enc (e, ev.index, ev.value);
            break;
        case RFM_EV_PRESS:
        {
            if (ev.index >= 27 || ! held[(size_t) (14 + ev.index)])
                return;
            // pressure 0 is the key resting at the force it was struck with
            const int v = ev.value > 0 ? ev.value : (keyVel[ev.index] > 0 ? keyVel[ev.index] : 100);
            fm1e_pressure (e, (juce::uint8) (14 + ev.index), (juce::uint8) juce::jlimit (1, 127, v));
            break;
        }
        default:
            return;
    }
    const std::lock_guard<std::mutex> g (statusLock);
    ++st.events;
}

void RemoteFM1Link::onEvent (void* ctx, const rfm_event_t* ev)
{
    static_cast<RemoteFM1Link*> (ctx)->applyEvent (*ev);
}

void RemoteFM1Link::onState (void* ctx, int state, const char* why)
{
    auto* self = static_cast<RemoteFM1Link*> (ctx);
    if (state != RFM_S_ACTIVE)
        self->letGo();
    if (state == RFM_S_ACTIVE)
    {
        // a new session: the unit's screen is black, MASTER is picked up again
        // (the panel's TOUCH flags come from what was asked and what PANEL_R says)
        self->sentValid = false;
        self->masterPicked = false;
        self->masterKnob = -1.0f;
    }
    const std::lock_guard<std::mutex> g (self->statusLock);
    self->st.why = juce::String (rfm_session_state_name (state)) + ": " + juce::String (why);
}

void RemoteFM1Link::onRescan (void* ctx)
{
    static_cast<RemoteFM1Link*> (ctx)->wantScan = true;
}

void RemoteFM1Link::onLog (void*, const char* msg)
{
    juce::ignoreUnused (msg);
    DBG ("RemoteFM1: " << msg);
}

void RemoteFM1Link::onMidiIn (void* ctx, const juce::uint8* msgs, juce::uint32 n)
{
    auto* self = static_cast<RemoteFM1Link*> (ctx);
    if (self->owner != nullptr)
        self->owner->remoteMidiIn (msgs, (int) n);
}

int RemoteFM1Link::writeFake (void* ctx, const juce::uint8* p, juce::uint32 n)
{
    auto* self = static_cast<RemoteFM1Link*> (ctx);
    rfm_fake_rx_sx (self->fake, p, n, juce::Time::getMillisecondCounter());
    return 0;
}
} // namespace fm1c
