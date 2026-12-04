/*
    Console smoke test for FM-1Ception, through the real processor.

      1. Engines come and go: each slot gets its own emulator thread, the count
         clamps to 1..8, and a slot switched off gives its engine back.
      2. State round-trips: engine count, clocks, MIDI channels, main volume.
      3. With a firmware (argv[1], $FM1C_TEST_FIRMWARE, or ~/Documents/FM1/FM-1.fwsc):
         it boots, a note sounds, the firmware survives a state round trip, and
         four engines run side by side in real time.

    Run: ./FM1CeptionTests [firmware.fwsc]   (exit code 0 = pass)
         ./FM1CeptionTests --snapshot DIR [firmware.fwsc]   (the editor as PNGs)
         ./FM1CeptionTests --export-presets LIBRARY.json Source/CategoryPresets.cpp
         ./FM1CeptionTests --cloud-status SUPPORT_DIR [id...]   (the Cloud's statuses, from a copy)
         ./FM1CeptionTests --library-shot SUPPORT_DIR OUT.png [tiles|table|cloud|cloud-rfm1] [category|search] [w] [h]
*/

#include <JuceHeader.h>
#include <iomanip>
#include "PluginProcessor.h"
#include "EngineView.h"
#include "PluginEditor.h"
#include "FirmwarePrefs.h"
#include "CloudCatalog.h"
#include "FirmwareLibrary.h"
#include "LibraryWindow.h"
#include "AutoSampler.h"
#include "RemoteFM1Link.h"

using namespace fm1c;

namespace
{
constexpr double kSr = 48000.0;
constexpr int kBlock = 512;

int failures = 0;

void check (bool ok, const juce::String& what)
{
    std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
    if (! ok)
        ++failures;
}

struct Stats
{
    float peak = 0.0f;
    bool finite = true;
};

/** Render `seconds` at the host's pace, a C4 struck at `noteAt` (s) if >= 0; stats from `from` (s) on. */
Stats render (FM1CeptionProcessor& p, double seconds, double noteAt = -1.0, double from = 0.0)
{
    juce::AudioBuffer<float> buf (2, kBlock);
    Stats s;
    const int blocks = (int) std::ceil (seconds * kSr / kBlock);
    const int noteBlock = noteAt >= 0.0 ? (int) (noteAt * kSr / kBlock) : -1;
    const int fromBlock = (int) (from * kSr / kBlock);
    const auto t0 = juce::Time::getMillisecondCounterHiRes();

    for (int b = 0; b < blocks; ++b)
    {
        juce::MidiBuffer midi;
        if (b == noteBlock)
            midi.addEvent (juce::MidiMessage::noteOn (1, 60, (juce::uint8) 110), 0);

        p.processBlock (buf, midi);

        if (b >= fromBlock)
            for (int ch = 0; ch < 2; ++ch)
                for (int i = 0; i < kBlock; ++i)
                {
                    const float v = buf.getSample (ch, i);
                    s.finite = s.finite && std::isfinite (v);
                    s.peak = juce::jmax (s.peak, std::abs (v));
                }

        const double due = t0 + (b + 1) * kBlock * 1000.0 / kSr;
        const double now = juce::Time::getMillisecondCounterHiRes();
        if (due > now)
            juce::Thread::sleep ((int) (due - now));
    }
    return s;
}

/** Render `seconds` into every output channel the host gave, a C4 struck at the start; each channel's peak
    from `from` (s) on. */
std::vector<float> renderChannels (FM1CeptionProcessor& p, double seconds, double from)
{
    juce::AudioBuffer<float> buf (p.getTotalNumOutputChannels(), kBlock);
    std::vector<float> peaks ((size_t) buf.getNumChannels(), 0.0f);
    const int blocks = (int) std::ceil (seconds * kSr / kBlock), fromBlock = (int) (from * kSr / kBlock);
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    for (int b = 0; b < blocks; ++b)
    {
        juce::MidiBuffer midi;
        if (b == 0)
            midi.addEvent (juce::MidiMessage::noteOn (1, 60, (juce::uint8) 110), 0);
        p.processBlock (buf, midi);
        if (b >= fromBlock)
            for (int ch = 0; ch < buf.getNumChannels(); ++ch)
                peaks[(size_t) ch] = juce::jmax (peaks[(size_t) ch], buf.getMagnitude (ch, 0, kBlock));
        const double due = t0 + (b + 1) * kBlock * 1000.0 / kSr;
        const double now = juce::Time::getMillisecondCounterHiRes();
        if (due > now)
            juce::Thread::sleep ((int) (due - now));
    }
    return peaks;
}

/** A C4 on `channel` for `seconds` (note off after 1 s), at the host's pace: each engine's loudest moment. */
std::array<float, 8> play (FM1CeptionProcessor& p, int channel, double seconds)
{
    juce::AudioBuffer<float> buf (2, kBlock);
    std::array<float, 8> peaks {};
    for (int i = 0; i < 8; ++i)
        p.takeEnginePeaks (i);

    const int blocks = (int) std::ceil (seconds * kSr / kBlock), offBlock = (int) (kSr / kBlock);
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    for (int b = 0; b < blocks; ++b)
    {
        juce::MidiBuffer midi;
        if (channel > 0 && b == 0)
            midi.addEvent (juce::MidiMessage::noteOn (channel, 60, (juce::uint8) 110), 0);
        if (channel > 0 && b == offBlock)
            midi.addEvent (juce::MidiMessage::noteOff (channel, 60), 0);
        p.processBlock (buf, midi);
        for (int i = 0; i < 8; ++i)
        {
            const auto pk = p.takeEnginePeaks (i);
            peaks[(size_t) i] = juce::jmax (peaks[(size_t) i], pk[0], pk[1]);
        }
        const double due = t0 + (b + 1) * kBlock * 1000.0 / kSr;
        const double now = juce::Time::getMillisecondCounterHiRes();
        if (due > now)
            juce::Thread::sleep ((int) (due - now));
    }
    return peaks;
}

juce::File findFirmware (int argc, char** argv)
{
    if (argc > 1)
        return juce::File (juce::String::fromUTF8 (argv[1]));
    if (const auto env = juce::SystemStats::getEnvironmentVariable ("FM1C_TEST_FIRMWARE", {}); env.isNotEmpty())
        return juce::File (env);
    const auto dir = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("FM1");
    for (const auto* name : { "omni-0.4.fwsc", "x0x-1.1.0.fwsc", "FM-1.fwsc" })
        if (dir.getChildFile (name).existsAsFile())
            return dir.getChildFile (name);
    return dir.getChildFile ("FM-1.fwsc");
}

Fm1eStatus statusOf (FM1CeptionProcessor& p, int slot)
{
    Fm1eStatus st {};
    if (auto h = p.engine (slot))
        fm1e_view (h->get(), nullptr, nullptr, &st);
    return st;
}

/** The editor as PNGs for the web page: a different firmware in each engine (`fws` in turn), every one
    playing a chord: eight tiled, four tiled, four as screens only, the hardware view and the tabbed one. */
int siteShots (const juce::File& dir, const juce::Array<juce::File>& fws)
{
    dir.createDirectory();
    FM1CeptionProcessor p;
    p.prepareToPlay (kSr, kBlock);
    p.setMidiMode (FM1CeptionProcessor::MidiMode::custom);
    using V = FM1CeptionProcessor;

    auto shoot = [&] (int n, int w, int h, const juce::String& file, V::ViewLayout layout = V::ViewLayout::tiled, int options = 0)
    {
        p.setNumEngines (n);
        p.setViewLayout (layout);
        for (const auto o : { V::screensOnly, V::editButtons, V::largeKeyboard })
            p.setViewOption (o, (options & o) != 0);
        p.setSelected (0);
        for (int i = 0; i < n; ++i)
            if (auto e = p.engine (i); e != nullptr && ! e->hasFirmware())
                p.loadFileNow (i, fws[i % fws.size()]);
        juce::Thread::sleep (6000);

        juce::AudioBuffer<float> buf (2, kBlock);
        for (int b = 0; b < 64; ++b)
        {
            juce::MidiBuffer midi;
            if (b == 0)
                for (const int note : { 48, 55, 60, 64, 67 })
                    midi.addEvent (juce::MidiMessage::noteOn (1, note, (juce::uint8) 110), 0);
            p.processBlock (buf, midi);
            juce::Thread::sleep (10);
        }

        std::unique_ptr<juce::AudioProcessorEditor> ed (p.createEditor());
        ed->setSize (w, h);
        for (auto* c : ed->getChildren())
            if (auto* v = dynamic_cast<fm1c::EngineView*> (c))
                v->refresh();
        const auto img = ed->createComponentSnapshot (ed->getLocalBounds(), true, 2.0f);
        juce::FileOutputStream out (dir.getChildFile (file));
        out.setPosition (0);
        out.truncate();
        juce::PNGImageFormat().writeImageToStream (img, out);
        std::cout << "  wrote " << dir.getChildFile (file).getFullPathName() << std::endl;
    };

    shoot (8, 1500, 1040, "eight.png");
    shoot (4, 960, 1330, "four.png");
    shoot (4, 1980, 540, "screens-only.png", V::ViewLayout::tiled, V::screensOnly);
    shoot (4, 1000, 728, "hardware.png", V::ViewLayout::hardware, V::editButtons);
    shoot (4, 480, 688, "tabbed.png", V::ViewLayout::tabbed);
    return 0;
}

/** The editor as PNGs: one engine, then four (one left blank, one with its panel buttons up)
    wide and square. The engines run on in real time with no audio taken, so the screens move. */
int snapshots (const juce::File& dir, const juce::File& fw)
{
    dir.createDirectory();
    FM1CeptionProcessor p;
    p.prepareToPlay (kSr, kBlock);

    // every engine hears every channel, so a chord lights all the meters
    p.setMidiMode (FM1CeptionProcessor::MidiMode::custom);

    auto shoot = [&] (int n, int w, int h, const juce::String& file,
                      FM1CeptionProcessor::ViewLayout layout = FM1CeptionProcessor::ViewLayout::tiled, int options = 0)
    {
        p.setNumEngines (n);
        p.setViewLayout (layout);
        for (const auto o : { FM1CeptionProcessor::screensOnly, FM1CeptionProcessor::editButtons, FM1CeptionProcessor::largeKeyboard,
                                FM1CeptionProcessor::firmwareLabels })
            p.setViewOption (o, (options & o) != 0);
        p.setSelected (n > 1 ? 2 : 0);
        for (int i = 0; i < n; ++i)
            if (auto e = p.engine (i); e != nullptr && ! e->hasFirmware() && (n == 1 || i != 1))
                p.loadFileNow (i, fw);
        juce::Thread::sleep (3000);

        juce::AudioBuffer<float> buf (2, kBlock);
        for (int b = 0; b < 48; ++b)
        {
            juce::MidiBuffer midi;
            if (b == 0)
                for (const int note : { 48, 55, 60, 64 })
                    midi.addEvent (juce::MidiMessage::noteOn (1, note, (juce::uint8) 120), 0);
            p.processBlock (buf, midi);
            juce::Thread::sleep (10);
        }

        std::unique_ptr<juce::AudioProcessorEditor> ed (p.createEditor());
        ed->setSize (w, h);
        int k = 0;
        for (auto* c : ed->getChildren())
            if (auto* v = dynamic_cast<fm1c::EngineView*> (c))
            {
                v->refresh();
                v->setShiftHeld (n > 1 && layout == FM1CeptionProcessor::ViewLayout::tiled && k++ == 2);
            }
        const auto img = ed->createComponentSnapshot (ed->getLocalBounds(), true, 2.0f);
        juce::FileOutputStream out (dir.getChildFile (file));
        out.setPosition (0);
        out.truncate();
        juce::PNGImageFormat().writeImageToStream (img, out);
        std::cout << "  wrote " << dir.getChildFile (file).getFullPathName() << std::endl;
    };

    shoot (1, 480, 664, "one.png");
    shoot (4, 1300, 470, "four-wide.png");
    shoot (4, 760, 900, "four-square.png");
    shoot (4, 480, 688, "four-tabbed.png", FM1CeptionProcessor::ViewLayout::tabbed);
    using V = FM1CeptionProcessor;
    shoot (4, 1980, 540, "four-screens-only.png", V::ViewLayout::tiled, V::screensOnly);
    shoot (1, 492, 882, "one-edit-large-keys.png", V::ViewLayout::tiled, V::editButtons | V::largeKeyboard);
    shoot (1, 492, 660, "one-screen-large-keys.png", V::ViewLayout::tiled, V::screensOnly | V::largeKeyboard);
    shoot (4, 1000, 728, "four-hardware.png", V::ViewLayout::hardware, V::editButtons);
    shoot (2, 1000, 728, "two-hardware-blank.png", V::ViewLayout::hardware);
    // (an .rfm1 names its controls: MENU > View > Firmware Labels)
    shoot (1, 492, 882, "one-labels.png", V::ViewLayout::tiled, V::editButtons | V::largeKeyboard | V::firmwareLabels);
    shoot (1, 1000, 728, "one-hardware-labels.png", V::ViewLayout::hardware, V::firmwareLabels);

    // the firmware library, with a few firmwares rated, sorted and one with a source URL
    {
        const auto tmp = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("fm1c-library-shot");
        tmp.deleteRecursively();
        const auto folder = tmp.getChildFile ("Documents/FM-1 Firmwares");
        folder.getChildFile ("Community").createDirectory();
        fw.copyFileTo (folder.getChildFile ("Community/SHRUB.fwsc"));
        fw.copyFileTo (folder.getChildFile ("Community/SHRUB-0.3.fwsc"));
        // a second firmware for the shot, if $FM1C_SNAPSHOT_EXTRA names one
        const juce::String extra = juce::SystemStats::getEnvironmentVariable ("FM1C_SNAPSHOT_EXTRA", {});
        const juce::File rb = juce::File::isAbsolutePath (extra) ? juce::File (extra) : juce::File();
        if (rb.existsAsFile())
            rb.copyFileTo (folder.getChildFile ("Community/rb338.fwsc"));
        folder.getChildFile ("broken.fwsc").replaceWithText ("x");
        FirmwareLibrary lib (tmp.getChildFile ("library.json"));
        lib.setRoot (folder);
        lib.waitForScan (30000);
        lib.setRating (folder.getChildFile ("Community/SHRUB.fwsc"), 5);
        lib.setCategory (folder.getChildFile ("Community/SHRUB.fwsc"), FirmwareLibrary::Category::synth, "FM");
        lib.setUrl (folder.getChildFile ("Community/SHRUB.fwsc"), "https://github.com/xfer/FM1ShrubOS");
        lib.setRating (folder.getChildFile ("Community/rb338.fwsc"), 3);
        lib.setCategory (folder.getChildFile ("Community/rb338.fwsc"), FirmwareLibrary::Category::groovebox);
        lib.setCustomName (folder.getChildFile ("Community/rb338.fwsc"), "OpenRB-338");
        LibraryView::Engines engines;
        engines.count = [] { return 1; };
        engines.selected = [] { return 0; };
        engines.label = [] (int) { return juce::String ("Engine 1"); };
        engines.load = [] (int, const juce::File&) {};
        LibraryView view (lib, engines);
        lib.dispatchPendingMessages();
        view.setSize (2000, 300);
        view.sortBy (LibraryView::rating, false);
        const auto img = view.createComponentSnapshot (view.getLocalBounds(), true, 2.0f);
        juce::FileOutputStream out (dir.getChildFile ("library.png"));
        out.setPosition (0);
        out.truncate();
        juce::PNGImageFormat().writeImageToStream (img, out);
        std::cout << "  wrote " << dir.getChildFile ("library.png").getFullPathName() << std::endl;
        view.setSize (640, 300);
        const auto narrow = view.createComponentSnapshot (view.getLocalBounds(), true, 2.0f);
        juce::FileOutputStream out2 (dir.getChildFile ("library-narrow.png"));
        out2.setPosition (0);
        out2.truncate();
        juce::PNGImageFormat().writeImageToStream (narrow, out2);
        tmp.deleteRecursively();
    }

    // the Cloud, from fm1-emu's list as the repository has it: one in the library, an older one
    {
        const auto tmp = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("fm1c-cloud-shot");
        tmp.deleteRecursively();
        const auto folder = tmp.getChildFile ("Firmwares");
        folder.getChildFile ("Cloud").createDirectory();
        fw.copyFileTo (folder.getChildFile ("matryoshka-1.7.fwsc"));
        fw.copyFileTo (folder.getChildFile ("Crepuscular Homunculus 0.26.19.fwsc"));
        FirmwareLibrary lib (tmp.getChildFile ("library.json"));
        lib.setRoot (folder);
        lib.waitForScan (30000);
        const auto list = juce::File (__FILE__).getParentDirectory().getParentDirectory().getParentDirectory().getChildFile ("web/firmwares.json");
        CloudCatalog cloud (lib, tmp.getChildFile ("cloud.json"), { juce::URL (list) }, {});
        const auto felucca = folder.getChildFile ("Cloud/Felucca 1.6.1.fwsc"), salt = folder.getChildFile ("Cloud/Felucca [Salt] 0.8.fwsc");
        fw.copyFileTo (felucca);
        fw.copyFileTo (salt);
        lib.adopt (felucca, "felucca@1.6.1", "https://github.com/hugelton/Felucca");
        lib.adopt (salt, "felucca-salt@0.8", "https://github.com/ChanceTheMaker/Felucca");
        lib.dispatchPendingMessages();
        LibraryView::Engines engines;
        engines.count = [] { return 1; };
        engines.selected = [] { return 0; };
        engines.label = [] (int) { return juce::String ("Engine 1"); };
        engines.load = [] (int, const juce::File&) {};
        ScreenCache screens (tmp.getChildFile ("Screens"));
        LibraryView view (lib, engines, &cloud, &screens);
        view.setSize (1480, 520);
        view.showCloud (true);
        cloud.waitForIdle (30000);
        cloud.dispatchPendingMessages();
        // the panel on Felucca, its screens captured as the panel does once it has been shown
        if (const auto* e = cloud.find ("felucca@1.6.1"))
        {
            const auto info = view.infoOf (*e);
            screens.capture (info.shotsKey, info.package);
            screens.waitForIdle (60000);
            view.infoPanel().show (info);
        }
        const auto img = view.createComponentSnapshot (view.getLocalBounds(), true, 2.0f);
        juce::FileOutputStream out (dir.getChildFile ("library-cloud.png"));
        out.setPosition (0);
        out.truncate();
        juce::PNGImageFormat().writeImageToStream (img, out);
        std::cout << "  wrote " << dir.getChildFile ("library-cloud.png").getFullPathName() << std::endl;

        // and the library as the lists describe it, the panel on the one named for Matryoshka
        view.showCloud (false);
        lib.dispatchPendingMessages();
        view.setSize (1800, 520);
        for (int r = 0; r < view.numRows(); ++r)
            if (view.itemAt (r).file.getFileName().startsWith ("matryoshka"))
            {
                const auto info = view.infoOf (view.itemAt (r));
                screens.capture (info.shotsKey, info.package);
                screens.waitForIdle (60000);
                view.infoPanel().show (info);
            }
        const auto described = view.createComponentSnapshot (view.getLocalBounds(), true, 2.0f);
        juce::FileOutputStream out2 (dir.getChildFile ("library-described.png"));
        out2.setPosition (0);
        out2.truncate();
        juce::PNGImageFormat().writeImageToStream (described, out2);
        std::cout << "  wrote " << dir.getChildFile ("library-described.png").getFullPathName() << std::endl;
        tmp.deleteRecursively();
    }
    return 0;
}

juce::String cString (const juce::String& s)
{
    juce::String out ("\"");
    for (const char* p = s.toRawUTF8(); *p != 0; ++p)
    {
        const auto b = (unsigned char) *p;
        if (b == '"' || b == '\\')
            out << '\\' << (char) b;
        else if (b < 0x20 || b >= 0x7f)
            out << '\\' << (char) ('0' + (b >> 6)) << (char) ('0' + ((b >> 3) & 7)) << (char) ('0' + (b & 7));
        else
            out << (char) b;
    }
    return out + "\"";
}

/** CategoryPresets.cpp from a library's categories: each name its firmwares go by (the lists', their
    own), with the category and sub category most of them have. */
int exportPresets (const juce::File& db, const juce::File& out)
{
    juce::TemporaryFile copy (".json");
    if (! db.existsAsFile() || ! db.copyFileTo (copy.getFile()))
    {
        std::cerr << "no library at " << db.getFullPathName() << std::endl;
        return 1;
    }
    struct Votes
    {
        juce::String name;
        std::map<std::pair<juce::String, juce::String>, int> counts;
    };
    std::map<juce::String, Votes> byKey;
    int assigned = 0;
    {
        FirmwareLibrary lib (copy.getFile());
        for (const auto& it : lib.items())
        {
            if (it.category == FirmwareLibrary::Category::none)
                continue;
            ++assigned;
            for (const auto& name : { it.listing.name, it.ownName().first })
                if (const auto key = FirmwareLibrary::normalise (name); key.isNotEmpty())
                {
                    auto& v = byKey[key];
                    if (v.name.isEmpty())
                        v.name = name;
                    ++v.counts[{ FirmwareLibrary::categoryName (it.category), it.subcategory }];
                }
        }
    }
    std::vector<const Votes*> sorted;
    for (const auto& [key, v] : byKey)
        sorted.push_back (&v);
    std::sort (sorted.begin(), sorted.end(), [] (const Votes* a, const Votes* b) { return a->name.compareNatural (b->name) < 0; });

    juce::String text;
    text << "// Written by ./FM1CeptionTests --export-presets (CategoryPresets.h): edit the library, not this.\n"
         << "#include \"CategoryPresets.h\"\n\nnamespace fm1c\n{\nconst CategoryPreset kCategoryPresets[] {\n";
    int split = 0;
    for (const auto* v : sorted)
    {
        const auto best = std::max_element (v->counts.begin(), v->counts.end(),
                                            [] (const auto& a, const auto& b) { return a.second < b.second; });
        if (v->counts.size() > 1)
        {
            ++split;
            std::cout << v->name << ":";
            for (const auto& [as, n] : v->counts)
                std::cout << " " << as.first << " / " << as.second << " (" << n << ")";
            std::cout << std::endl;
        }
        text << "    { " << cString (v->name) << ", " << cString (best->first.first) << ", " << cString (best->first.second) << " },\n";
    }
    text << "};\nconst size_t kNumCategoryPresets = sizeof (kCategoryPresets) / sizeof (kCategoryPresets[0]);\n} // namespace fm1c\n";
    if (! out.replaceWithText (text, false, false, "\n"))
    {
        std::cerr << "could not write " << out.getFullPathName() << std::endl;
        return 1;
    }
    std::cout << sorted.size() << " names from " << assigned << " firmwares (" << split
              << " with more than one assignment: most of theirs) to " << out.getFullPathName() << std::endl;
    return 0;
}

/** Each Cloud row's status as the library window shows it, from a copy of `support` (the
    FM-1Ception folder: its library and kept lists), the library's own folder scanned as it is.
    Nothing is fetched and nothing of `support` written. Rows with any of `filter` in their id. */
int cloudStatus (const juce::File& support, const juce::StringArray& filter)
{
    const auto tmp = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("fm1c-cloud-status");
    tmp.deleteRecursively();
    tmp.createDirectory();
    for (const auto* name : { "FirmwareLibrary.json", "CloudCatalog.json", "CloudCatalog-2.json", "CloudCatalog-3.json",
                              "CloudCatalog-4.json", "CloudCatalog-5.json", "CloudCatalog-hub.json", "CloudCatalog-failures.json" })
        support.getChildFile (name).copyFileTo (tmp.getChildFile (name));
    {
        FirmwareLibrary lib (tmp.getChildFile ("FirmwareLibrary.json"));
        lib.rescan();
        lib.waitForScan (120000);
        CloudCatalog cloud (lib, tmp.getChildFile ("CloudCatalog.json"));
        lib.dispatchPendingMessages();
        for (const auto& e : cloud.entries())
        {
            if (! filter.isEmpty() && std::none_of (filter.begin(), filter.end(), [&e] (const juce::String& f) { return e.id.containsIgnoreCase (f); }))
                continue;
            const auto st = cloud.statusOf (e);
            std::cout << std::left << std::setw (34) << e.key() << std::setw (16) << CloudView::statusText (st)
                      << cloud.fileOf (e).getFileName() << (st == CloudCatalog::Status::failed ? "  (" + cloud.failureOf (e) + ")" : juce::String())
                      << std::endl;
        }
    }
    tmp.deleteRecursively();
    return 0;
}
/** The library window as a PNG from a copy of `support`'s library and lists, its screens read from
    its Screens/ (none captured): `view` "tiles" or "table", `category` a filter ("" for none). */
int libraryShot (const juce::File& support, const juce::File& png, const juce::String& view, const juce::String& category,
                 int width, int height)
{
    auto write = [&png] (const juce::Image& img)
    {
        png.deleteFile();
        juce::FileOutputStream out (png);
        juce::PNGImageFormat().writeImageToStream (img, out);
    };
    if (view == "facts")
    {
        // SOURCE FACTS' page for one repository (`category`: "owner/name")
        const auto* f = FirmwareFacts::get().of (category);
        if (f == nullptr)
        {
            std::cout << "no facts for " << category << std::endl;
            return 1;
        }
        juce::TextLayout layout;
        layout.createLayout (f->describe(), (float) width - 32.0f);
        juce::Image img (juce::Image::ARGB, width * 2, ((int) std::ceil (layout.getHeight()) + 32) * 2, true);
        juce::Graphics g (img);
        g.addTransform (juce::AffineTransform::scale (2.0f));
        g.fillAll (juce::Colour (0xff111214));
        layout.draw (g, juce::Rectangle<float> (16.0f, 16.0f, (float) width - 32.0f, layout.getHeight()));
        write (img);
        std::cout << "wrote " << png.getFullPathName() << std::endl;
        return 0;
    }
    const auto tmp = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("fm1c-library-view");
    tmp.deleteRecursively();
    tmp.createDirectory();
    for (const auto* name : { "FirmwareLibrary.json", "CloudCatalog.json", "CloudCatalog-2.json", "CloudCatalog-3.json",
                              "CloudCatalog-4.json", "CloudCatalog-5.json", "CloudCatalog-hub.json", "CloudCatalog-failures.json" })
        support.getChildFile (name).copyFileTo (tmp.getChildFile (name));
    {
        FirmwareLibrary lib (tmp.getChildFile ("FirmwareLibrary.json"));
        lib.setCloudShown (false);
        lib.rescan();
        lib.waitForScan (120000);
        CloudCatalog cloud (lib, tmp.getChildFile ("CloudCatalog.json"));
        ScreenCache screens (support.getChildFile ("Screens"));
        lib.dispatchPendingMessages();
        LibraryView::Engines engines;
        engines.count = [] { return 1; };
        engines.selected = [] { return 0; };
        engines.label = [] (int) { return juce::String ("Engine 1"); };
        engines.load = [] (int, const juce::File&) {};
        LibraryView v (lib, engines, &cloud, &screens);
        v.setSize (width, height);
        if (view == "cloud" || view == "cloud-rfm1")
        {
            // the Cloud (CLOUD, or CLOUD RFM1), searched for `category`, its first row in the info panel
            v.showTab (view == "cloud" ? LibraryView::Tab::cloud : LibraryView::Tab::cloudRfm1);
            v.showInfo (true);
            cloud.waitForIdle (120000);
            lib.dispatchPendingMessages();
            if (auto* c = v.cloudView())
            {
                c->refill();
                c->setSearch (category);
                if (c->numRows() > 0)
                    v.infoPanel().show (v.infoOf (c->entryAt (0)));
            }
        }
        else
        {
            v.showTiles (view == "tiles");
            if (category.isNotEmpty())
                v.setFilters ({ FirmwareLibrary::categoryFromName (category) }, false, false);
            v.sortBy (LibraryView::dateAdded, false);
        }
        write (v.createComponentSnapshot (v.getLocalBounds(), true, 2.0f));
        std::cout << "wrote " << png.getFullPathName() << " (" << (view.startsWith ("cloud") && v.cloudView() != nullptr ? v.cloudView()->numRows() : v.numRows())
                  << " shown)" << std::endl;
    }
    tmp.deleteRecursively();
    return 0;
}
} // namespace

/** --autosample DIR FIRMWARE [LAST]: the AutoSample window's defaults on FIRMWARE into DIR (programs
    1..LAST if given), the window as DIR/window.png with the programs listed, and what was written. */
int autoSample (const juce::File& dir, const juce::File& fw, int last)
{
    FM1CeptionProcessor p;
    p.prepareToPlay (kSr, kBlock);
    if (p.loadFileNow (0, fw).failed())
        return 1;
    render (p, 3.0);
    fm1c::AutoSampleView view (p.engine (0), p.engine (0)->firmwareName(), 1);
    auto s = view.settings();
    s.programs = last > 1;
    s.lastProgram = last;
    s.parent = dir;
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    view.startWith (s);
    auto& a = *view.sampler();
    using Stage = fm1c::AutoSampler::Stage;
    int printed = 0;
    auto settle = [&]
    {
        for (;;)
        {
            juce::Thread::sleep (100);
            view.poll();
            const auto log = a.log();
            for (; printed < log.size(); ++printed)
                std::cout << "  | " << log[printed] << std::endl;
            const auto st = a.status().stage;
            if (st != Stage::starting && st != Stage::scouting && st != Stage::capturing)
                return a.status();
        }
    };
    auto st = settle();
    if (st.stage == Stage::listed)
    {
        std::cout << "  listed in " << (juce::Time::getMillisecondCounterHiRes() - t0) / 1000.0 << " s" << std::endl;
        a.capture (a.programs());
        st = settle();
    }
    std::cout << "  " << st.text << " in " << (juce::Time::getMillisecondCounterHiRes() - t0) / 1000.0 << " s: "
              << st.folder.getFullPathName() << std::endl;
    view.setSize (720, 700);
    juce::PNGImageFormat png;
    juce::FileOutputStream out (dir.getChildFile ("window.png"));
    out.setPosition (0);
    out.truncate();
    png.writeImageToStream (view.createComponentSnapshot (view.getLocalBounds(), true, 2.0f), out);
    return st.stage == Stage::done ? 0 : 1;
}

/** A RemoteFM1 unit (libremotefm1's fake one, over a loopback) as an engine's panel. */
void remoteFM1()
{
    std::cout << "\n=== RemoteFM1 panel (a fake unit) ===" << std::endl;

    struct Host final : RemoteFM1Link::Host
    {
        std::shared_ptr<EngineHandle> engine = std::make_shared<EngineHandle>();
        int slot = 2;
        float master = 0.2f;   // (the fake's pot starts in the middle: away from it)
        int masterSets = 0;
        std::vector<juce::uint8> midiIn;

        std::shared_ptr<EngineHandle> remoteEngine (int& s) override { s = slot; return engine; }
        float remoteMaster (int) override { return master; }
        void setRemoteMaster (int, float v) override { master = v; ++masterSets; }
        void remoteMidiIn (const juce::uint8* m, int n) override { midiIn.insert (midiIn.end(), m, m + n); }
    };

    rfm_fake_cfg_t cfg;
    rfm_fake_cfg_default (&cfg);
    auto* fake = rfm_fake_new (&cfg);
    Host host;
    {
        RemoteFM1Link link (fake);
        auto run = [&] (int ms, std::function<bool()> until = nullptr)
        {
            const auto end = juce::Time::getMillisecondCounter() + (juce::uint32) ms;
            while (juce::Time::getMillisecondCounter() < end)
            {
                link.step (juce::Time::getMillisecondCounter());
                if (until != nullptr && until())
                    return true;
                juce::Thread::sleep (2);
            }
            return until == nullptr;
        };

        link.attach (&host);
        check (run (3000, [&] { return link.status().state == RemoteFM1Link::State::connected; }),
               "a session starts: " + link.describe (&host));
        check (rfm_fake_touch (fake) & RFM_TOUCH_F_VEL, "the keys' velocity is asked for");

        // the engine has no firmware: the unit says so
        run (300);
        const auto* panel = rfm_fake_panel (fake);
        int lit = 0;
        for (int i = 0; i < FM1E_LCD_W * FM1E_LCD_H; ++i)
            lit += (panel[2 * i] | panel[2 * i + 1]) != 0;
        {
            // LEDs: one that wobbles across a level's edge holds a level, a blink still shows at once
            RemoteFM1Link::LedLevels lv;
            float f[FM1E_LEDS] {};
            const float full = RemoteFM1Link::LedLevels::kFull;
            int changes = 0, prev = -1, lastFaint = -1;
            for (int t = 0; t < 60; ++t)
            {
                f[0] = full * (t % 2 ? 0.01f : 0.02f);     // choralroot's key glow: under faint
                f[1] = full * (t % 2 ? 0.03f : 0.045f);    // a button's faint glow, across faint's edge
                f[2] = full * (t % 3 ? 0.45f : 0.6f);      // across lit's edge
                lv.update (f);
                if (t > 2)
                {
                    changes += prev >= 0 && lv.levelOf (2) != prev;
                    prev = lv.levelOf (2);
                    lastFaint = lv.levelOf (1);
                    changes += lv.levelOf (0) != 0;
                }
            }
            f[3] = full * 1.1f;
            lv.update (f);
            const int blinkOn = lv.levelOf (3);
            f[3] = 0.0f;
            int off = 0;
            while (lv.levelOf (3) > 0 && off < 20)
            {
                lv.update (f);
                ++off;
            }
            check (changes == 0 && lastFaint == 1 && blinkOn == 4 && off <= 5,
                   "the LEDs hold steady (" + juce::String (changes) + " changes) and a blink shows at once (off in "
                       + juce::String (off) + " frames)");
        }
        check (lit > 500, "the unit shows the engine's screen (" + juce::String (lit) + " pixels lit)");
        // its colours, not just its shape: the placeholder's amber title, RGB565 0xFD86, big-endian on the wire
        int amber = 0, swapped = 0;
        for (int i = 0; i < FM1E_LCD_W * FM1E_LCD_H; ++i)
        {
            amber += panel[2 * i] == 0xFD && panel[2 * i + 1] == 0x86;
            swapped += panel[2 * i] == 0x86 && panel[2 * i + 1] == 0xFD;
        }
        check (amber > 100 && swapped == 0,
               "and in its colours (" + juce::String (amber) + " amber pixels, " + juce::String (swapped) + " byte-swapped)");
        check (link.status().slot == 2, "it follows the host's engine");

        const auto before = link.status().events;
        rfm_fake_key_vel (fake, 0, 1, 90);
        rfm_fake_enc (fake, 2, 3);
        run (200);
        rfm_fake_key (fake, 0, 0);
        rfm_fake_button (fake, 8, 1);
        rfm_fake_button (fake, 8, 0);
        run (200);
        check (link.status().events >= before + 4, "keys, buttons and encoders reach the engine ("
                                                       + juce::String (link.status().events - before) + " events)");

        rfm_fake_master (fake, 1023);
        run (100);
        rfm_fake_master (fake, 1000);
        run (100);
        check (host.masterSets == 0, "MASTER far from the parameter is not picked up");
        rfm_fake_master (fake, 100);
        run (100);
        check (host.masterSets > 0 && std::abs (host.master - 100.0f / 1023.0f) < 0.01f,
               "MASTER is picked up once it crosses the parameter's value");

        const juce::uint8 note[] = { 0x90, 60, 100 };
        rfm_fake_trs (fake, note, 3);
        run (200);
        check (host.midiIn.size() == 3 && host.midiIn[1] == 60, "the unit's TRS MIDI in comes through");

        const juce::uint8 key[] = { 0x9F, 53, 100 }, button[] = { 0x9E, 8, 127 }, knob[] = { 0xBE, 18, 65 },
                          played[] = { 0x90, 60, 100 }, ch16cc[] = { 0xBF, 1, 64 };
        check (RemoteFM1Link::isPanelMidi (key, 3) && RemoteFM1Link::isPanelMidi (button, 3)
                   && RemoteFM1Link::isPanelMidi (knob, 3) && ! RemoteFM1Link::isPanelMidi (played, 3)
                   && ! RemoteFM1Link::isPanelMidi (ch16cc, 3),
               "the panel's own MIDI is told from what a keyboard plays");
        check (link.isActive(), "the link says a unit is the panel");

        link.detach (&host);
        check (run (2000, [&] { return rfm_fake_session (fake) == 0 && ! link.isActive(); }),
               "the session ends when the host goes");
    }
    rfm_fake_free (fake);
}

/** The real thing: an FM-1 running RemoteFM1 on this computer as the panel of a processor whose
    engines run `firmwares`, for `seconds`, the session printed every second. With two firmwares
    the selection moves to engine 2 halfway through. */
int remoteLive (int seconds, const juce::Array<juce::File>& firmwares)
{
    FM1CeptionProcessor p;
    p.prepareToPlay (kSr, kBlock);
    p.setNumEngines (juce::jmax (1, firmwares.size()));
    for (int i = 0; i < firmwares.size(); ++i)
    {
        const auto r = p.loadFileNow (i, firmwares[i]);
        std::cout << "engine " << (i + 1) << ": " << firmwares[i].getFileName() << " "
                  << (r.wasOk() ? juce::String ("loaded") : r.getErrorMessage()) << std::endl;
    }
    p.setSelected (0);
    auto& link = p.remoteLink();
    std::cout << "link " << (link.isEnabled() ? "on" : "OFF (MENU > RemoteFM1)") << std::endl;

    juce::AudioBuffer<float> buf (2, kBlock);
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    const int blocks = (int) (seconds * kSr / kBlock);
    int lastSecond = -1;
    for (int b = 0; b < blocks; ++b)
    {
        juce::MidiBuffer midi;
        p.processBlock (buf, midi);
        const int sec = (int) (b * kBlock / kSr);
        if (firmwares.size() > 1 && b == blocks / 2)
        {
            p.setSelected (1);
            std::cout << "-- engine 2 selected" << std::endl;
        }
        if (sec != lastSecond)
        {
            lastSecond = sec;
            const auto s = link.status();
            std::cout << std::setw (3) << sec << "s  " << (s.state == RemoteFM1Link::State::connected ? "on " : "-- ")
                      << "screens " << s.screens << " frames " << s.frames << "/" << s.acks << " err " << s.decodeErrors
                      << " ack " << s.ackMsAvg << "/" << s.ackMsMax << "ms pend " << s.pendingTiles << " kB "
                      << s.bodyBytes / 1024 << " | plain " << s.plainMidi
                      << " heard " << s.unitEvents << " ignored " << s.ignored << " touch " << (int) s.touch
                      << " | keys " << s.keys << " vel " << s.keysWithVel << " (" << s.velMin << ".." << s.velMax << ")"
                      << " press " << s.presses << " btn " << s.buttons << " enc " << s.encoders << " master "
                      << s.masters << (s.masterPicked ? " taken " : " waiting ") << juce::String (s.masterKnob, 2)
                      << std::endl;
        }
        const double due = t0 + (b + 1) * kBlock * 1000.0 / kSr;
        const double now = juce::Time::getMillisecondCounterHiRes();
        if (due > now)
            juce::Thread::sleep ((int) (due - now));
    }
    const auto s = link.status();
    return s.state == RemoteFM1Link::State::connected && s.acks > 0 && s.decodeErrors == 0 ? 0 : 1;
}

int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    if (argc > 2 && juce::String (argv[1]) == "--remote-live")
    {
        juce::Array<juce::File> fws;
        for (int i = 3; i < argc; ++i)
            fws.add (juce::File (juce::String::fromUTF8 (argv[i])));
        return remoteLive (juce::String (argv[2]).getIntValue(), fws);
    }
    RemoteFM1Link::stayOffline();
    FirmwareLibrary::useDatabase (juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("FirmwareLibrary.json"));

    if (argc > 3 && juce::String (argv[1]) == "--export-presets")
        return exportPresets (juce::File (juce::String::fromUTF8 (argv[2])), juce::File (juce::String::fromUTF8 (argv[3])));
    if (argc > 2 && juce::String (argv[1]) == "--cloud-status")
    {
        juce::StringArray filter;
        for (int i = 3; i < argc; ++i)
            filter.add (juce::String::fromUTF8 (argv[i]));
        return cloudStatus (juce::File (juce::String::fromUTF8 (argv[2])), filter);
    }
    if (argc > 3 && juce::String (argv[1]) == "--library-shot")
        return libraryShot (juce::File (juce::String::fromUTF8 (argv[2])), juce::File (juce::String::fromUTF8 (argv[3])),
                            argc > 4 ? juce::String (argv[4]) : juce::String ("tiles"), argc > 5 ? juce::String (argv[5]) : juce::String(),
                            argc > 6 ? juce::String (argv[6]).getIntValue() : 1320, argc > 7 ? juce::String (argv[7]).getIntValue() : 820);
    if (argc > 3 && juce::String (argv[1]) == "--site-shots")
    {
        juce::Array<juce::File> fws;
        for (int i = 3; i < argc; ++i)
            fws.add (juce::File (juce::String::fromUTF8 (argv[i])));
        return siteShots (juce::File (juce::String::fromUTF8 (argv[2])), fws);
    }
    if (argc > 3 && juce::String (argv[1]) == "--autosample")
        return autoSample (juce::File (juce::String::fromUTF8 (argv[2])), juce::File (juce::String::fromUTF8 (argv[3])),
                           argc > 4 ? juce::String (argv[4]).getIntValue() : 1);
    if (argc > 2 && juce::String (argv[1]) == "--snapshot")
        return snapshots (juce::File (juce::String::fromUTF8 (argv[2])), findFirmware (argc - 2, argv + 2));

    remoteFM1();

    std::cout << "\n=== engines come and go ===" << std::endl;
    {
        FM1CeptionProcessor p;
        p.prepareToPlay (kSr, kBlock);
        check (p.getNumEngines() == 1 && p.engine (0) != nullptr && p.engine (1) == nullptr, "one engine to start");
        check (render (p, 0.2).peak == 0.0f, "silent with no firmware");
        check (p.getLatencySamples() > 0, "reports its lead as latency (" + juce::String (p.getLatencySamples()) + " samples)");

        const int before = p.layoutVersion();
        p.setNumEngines (8);
        bool all = true;
        for (int i = 0; i < 8; ++i)
            all = all && p.engine (i) != nullptr;
        check (all && p.layoutVersion() != before, "eight engines, each its own thread");

        p.setNumEngines (3);
        check (p.engine (2) != nullptr && p.engine (3) == nullptr, "back to three");
        p.setNumEngines (0);
        check (p.getNumEngines() == 1, "the count clamps at 1");
        p.setNumEngines (99);
        check (p.getNumEngines() == 8, "and at 8");
        check (render (p, 0.2).peak == 0.0f, "eight blank engines are silent");

        p.releaseResources();
        p.prepareToPlay (kSr, kBlock);
        check (render (p, 0.2).peak == 0.0f, "deactivated and activated again, as a host does");
        p.releaseResources();
    }

    std::cout << "\n=== state round trip ===" << std::endl;
    {
        FM1CeptionProcessor p;
        p.prepareToPlay (kSr, kBlock);
        p.setNumEngines (3);
        p.setClock (1, 160);
        p.setAudioHz (1, 48000);
        p.setReceiveChannel (1, 3);
        p.setFirmwareChannel (2, 5);
        p.setMidiMode (FM1CeptionProcessor::MidiMode::multiChannel);
        p.setSelected (2);
        p.setViewLayout (FM1CeptionProcessor::ViewLayout::tabbed);
        p.setViewOption (FM1CeptionProcessor::screensOnly, true);
        p.setViewOption (FM1CeptionProcessor::largeKeyboard, true);
        p.mainParam().setValueNotifyingHost (p.mainParam().convertTo0to1 (0.5f));
        p.setMuted (0, true);
        p.setSoloed (2, true);
        p.setMultiOut (true);

        juce::MemoryBlock state;
        p.getStateInformation (state);

        FM1CeptionProcessor q;
        q.prepareToPlay (kSr, kBlock);
        q.setStateInformation (state.getData(), (int) state.getSize());
        check (q.getNumEngines() == 3, "engine count");
        check (q.getClock (1) == 160 && q.getClock (0) == (int) fm1e_default_mhz(), "clocks");
        check (q.getAudioHz (1) == 48000 && q.getAudioHz (0) == FM1E_RATE, "audio rates");
        check (q.getReceiveChannel (1) == 3 && q.getFirmwareChannel (2) == 5, "MIDI channels");
        check (std::abs (q.mainParam().convertFrom0to1 (q.mainParam().getValue()) - 0.5f) < 1.0e-4f, "main volume");
        check (q.getMidiMode() == FM1CeptionProcessor::MidiMode::multiChannel, "MIDI mode");
        check (q.getSelected() == 2, "the selected engine");
        check (q.getViewLayout() == FM1CeptionProcessor::ViewLayout::tabbed, "the layout");
        check (q.getViewOptions() == (FM1CeptionProcessor::screensOnly | FM1CeptionProcessor::largeKeyboard), "the view options");
        check (q.isMuted (0) && ! q.isMuted (1) && q.isSoloed (2) && ! q.isSoloed (1), "mutes and solos");
        check (q.isMultiOut(), "multi-out");

        const char junk[] = "not a state at all";
        q.setStateInformation (junk, (int) sizeof (junk));
        check (q.getNumEngines() == 3, "a foreign state is ignored");

        q.setNumEngines (2);
        check (q.getSelected() == 1, "the selection follows the engine count down");
    }

    std::cout << "\n=== mute and solo ===" << std::endl;
    {
        FM1CeptionProcessor p;
        p.setNumEngines (3);
        check (p.isAudible (0) && p.isAudible (1) && p.isAudible (2), "every engine plays to start");
        p.setMuted (1, true);
        check (p.isAudible (0) && ! p.isAudible (1), "a muted engine is silent");
        p.setSoloed (2, true);
        check (! p.isAudible (0) && ! p.isAudible (1) && p.isAudible (2), "a solo silences the rest");
        p.setSoloed (1, true);
        check (! p.isAudible (1) && p.isAudible (2), "mute wins over solo");
        p.soloExclusive (0);
        check (p.isSoloed (0) && ! p.isSoloed (1) && ! p.isSoloed (2), "an exclusive solo clears the others");
        p.soloExclusive (0);
        check (! p.isSoloed (0) && p.isAudible (0) && p.isAudible (2), "and again clears it");
        p.setSoloed (2, true);
        p.setNumEngines (2);
        check (p.isAudible (0), "a solo on a switched-off engine silences nothing");
    }

    std::cout << "\n=== the tabbed window ===" << std::endl;
    {
        FM1CeptionProcessor p;
        p.setNumEngines (4);
        p.setViewLayout (FM1CeptionProcessor::ViewLayout::tabbed);
        std::unique_ptr<juce::AudioProcessorEditor> ed (p.createEditor());
        // the one engine's cell fills the window under the header and tabs
        auto fills = [&ed, &p]
        {
            const float cw = (float) ed->getWidth() - 2.0f * FM1CeptionEditor::kPad;
            const float ch = (float) ed->getHeight() - (float) (FM1CeptionEditor::kHeaderH + FM1CeptionEditor::kTabsH + 2 * FM1CeptionEditor::kPad);
            const bool hw = p.getViewLayout() == FM1CeptionProcessor::ViewLayout::hardware;
            return std::abs (ch - cw * fm1c::EngineView::heightFor (p.getViewOptions(), hw) / fm1c::EngineView::widthFor (hw)) <= 1.5f;
        };
        const auto size = [&ed] { return juce::String (ed->getWidth()) + " x " + juce::String (ed->getHeight()); };
        check (fills(), "four engines, tabbed, open as one engine's shape (" + size() + ")");
        ed->getConstrainer()->setBoundsForComponent (ed.get(), { 0, 0, 1000, 400 }, false, false, false, true);
        check (fills(), "dragged wider, it keeps that shape (" + size() + ")");
        ed->getConstrainer()->setBoundsForComponent (ed.get(), { 0, 0, ed->getWidth(), 500 }, false, false, true, false);
        check (fills(), "and dragged shorter (" + size() + ")");
        check (ed->getConstrainer()->getFixedAspectRatio() > 0.0, "a host resizing the window keeps its ratio");

        using V = FM1CeptionProcessor;
        check (fm1c::EngineView::heightFor (V::screensOnly) == 500.0f
                   && fm1c::EngineView::heightFor (0) == fm1c::EngineView::kH
                   && fm1c::EngineView::heightFor (V::editButtons | V::largeKeyboard) > fm1c::EngineView::kH,
               "Screens Only takes the rows away, the edit buttons and large keyboard add theirs");
        for (const int options : { (int) V::screensOnly, V::editButtons | V::largeKeyboard, V::screensOnly | V::largeKeyboard })
        {
            for (const auto o : { V::screensOnly, V::editButtons, V::largeKeyboard })
                p.setViewOption (o, (options & o) != 0);
            ed.reset (p.createEditor());
            const bool opens = fills();
            ed->getConstrainer()->setBoundsForComponent (ed.get(), { 0, 0, 900, 300 }, false, false, false, true);
            check (opens && fills(), "with view options " + juce::String (options) + " too (" + size() + ")");
        }

        check (fm1c::EngineView::widthFor (true) == 640.0f && fm1c::EngineView::heightFor (V::editButtons, true) == 430.0f,
               "Hardware is the front panel at half size under the strip, whatever the view options");
        p.setViewLayout (V::ViewLayout::hardware);
        ed.reset (p.createEditor());
        check (fills(), "Hardware opens as the front panel's shape (" + size() + ")");
        ed->getConstrainer()->setBoundsForComponent (ed.get(), { 0, 0, 1200, 300 }, false, false, false, true);
        check (fills() && ed->getWidth() == 1200, "and keeps it dragged wider (" + size() + ")");
        ed->getConstrainer()->setBoundsForComponent (ed.get(), { 0, 0, ed->getWidth(), 600 }, false, false, true, false);
        check (fills(), "and shorter (" + size() + ")");
    }

    std::cout << "\n=== firmware library ===" << std::endl;
    {
        using Category = FirmwareLibrary::Category;
        const auto tmp = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("fm1c-library-test");
        tmp.deleteRecursively();
        const auto folder = tmp.getChildFile ("Firmwares");
        const auto db = tmp.getChildFile ("library.json");
        folder.getChildFile ("Synths/Deep").createDirectory();
        const auto real = findFirmware (argc, argv);
        const bool haveFw = real.existsAsFile();
        const auto shrub = folder.getChildFile ("Synths/Deep/shrub.fwsc");
        if (haveFw)
            real.copyFileTo (shrub);
        const auto junk = folder.getChildFile ("junk.fwsc"), moved = folder.getChildFile ("Synths/renamed.fwsc");
        junk.replaceWithText ("not a firmware");
        folder.getChildFile ("readme.txt").replaceWithText ("not one either");
        folder.getChildFile (".hidden.fwsc").replaceWithText ("hidden");
        const size_t expected = haveFw ? 2 : 1;

        auto itemFor = [] (const FirmwareLibrary& lib, const juce::File& f) -> std::optional<FirmwareLibrary::Item>
        {
            for (const auto& it : lib.items())
                if (it.file == f)
                    return it;
            return std::nullopt;
        };

        {
            FirmwareLibrary lib (db);
            check (lib.numItems() == 0 && lib.getRoot() == juce::File(), "a new library is empty, with no folder");
            lib.setRoot (folder);
            check (lib.waitForScan (30000), "it scans the folder");
            check (lib.items().size() == expected,
                   "it finds each .fwsc under it, subfolders and all, and nothing else (" + juce::String ((int) lib.items().size()) + ")");
            const auto j = itemFor (lib, junk);
            check (j.has_value() && ! j->isPackage && j->name() == "junk" && j->added.toMilliseconds() > 0,
                   "a file that is no package shows by its file's name");
            if (haveFw)
            {
                const auto s = itemFor (lib, shrub);
                check (s.has_value() && s->isPackage && s->identity.startsWith ("FM-1_") && s->digest.length() == 32,
                       "a package is read: " + (s ? s->identity + ", named \"" + s->name() + "\"" : juce::String ("missing")));
            }
            lib.setRating (junk, 9);
            check (itemFor (lib, junk)->rating == FirmwareLibrary::kMaxRating && FirmwareLibrary::kMaxRating == 5,
                   "a rating is out of 5 stars");
            lib.setRating (junk, 4);

            lib.setCategory (junk, Category::synth, "FM");
            const bool fm = itemFor (lib, junk)->subcategory == "FM";
            lib.setCategory (junk, Category::groovebox, "FM");
            const bool cleared = itemFor (lib, junk)->category == Category::groovebox && itemFor (lib, junk)->subcategory.isEmpty();
            check (fm && cleared && FirmwareLibrary::subcategoriesOf (Category::synth).contains ("Multi Engine"),
                   "a Synth has a sub category (" + FirmwareLibrary::subcategoriesOf (Category::synth).joinIntoString (", ")
                       + "), one another category has not is none");
            {
                juce::StringArray all;
                bool sorted = FirmwareLibrary::subcategoriesOf (Category::none).isEmpty();
                for (int i = 0; i < FirmwareLibrary::kCategories; ++i)
                {
                    auto subs = FirmwareLibrary::subcategoriesOf ((Category) i);
                    const auto shown = subs.joinIntoString (", ");
                    subs.sortNatural();
                    sorted = sorted && subs.joinIntoString (", ") == shown;
                    if (! subs.isEmpty())
                        all.add (FirmwareLibrary::categoryName ((Category) i) + ": " + shown);
                }
                check (sorted && FirmwareLibrary::kCategories == 11 && all.size() == 4
                           && FirmwareLibrary::categoryFromName ("midi") == Category::midi
                           && FirmwareLibrary::categoryFromName ("Misc") == Category::none,
                       "the categories are mutant.cloud's tags, their sub categories A to Z: " + all.joinIntoString ("; "));
                auto up = [] (const char* c, const char* sub)
                {
                    const auto p = FirmwareLibrary::upgradeCategory (c, sub);
                    return FirmwareLibrary::categoryName (p.category) + (p.subcategory.isNotEmpty() ? " / " + p.subcategory : juce::String());
                };
                check (up ("Ambience", "Generative") == "Generative / Ambient" && up ("Ambience", "Instrument") == "Generative / Instrument"
                           && up ("Groovebox", "Drum Machine") == "Drums" && up ("Groovebox", "Tracker") == "Tracker"
                           && up ("Groovebox", "Workstation") == "Groovebox / Workstation" && up ("Misc", "Chord") == "Chords"
                           && up ("Misc", "Sequencer") == "MIDI" && up ("Misc", "Utility / USB") == "Utility"
                           && up ("Misc", "Educational") == "Game / Educational" && up ("Novelty", "") == "Game / Novelty / Fun"
                           && up ("Synth", "FM") == "Synth / FM",
                       "the categories before the tags become theirs: Ambience / Generative is " + up ("Ambience", "Generative")
                           + ", Misc / Sequencer " + up ("Misc", "Sequencer"));
            }
            {
                const auto presets = tmp.getChildFile ("Presets"), presetDb = tmp.getChildFile ("presets.json");
                const auto beetle = presets.getChildFile ("beetle-1.2.fwsc"), other = presets.getChildFile ("Nobody Knows 1.0.fwsc");
                presets.createDirectory();
                beetle.replaceWithText ("a beetle");
                other.replaceWithText ("an omni");
                bool seeded = false, described = false, kept = false;
                {
                    FirmwareLibrary pl (presetDb);
                    pl.setRoot (presets);
                    pl.waitForScan (30000);
                    const auto b = itemFor (pl, beetle), o = itemFor (pl, other);
                    seeded = b && b->category == Category::tracker && b->subcategory.isEmpty() && o && o->category == Category::none;
                    pl.setCategory (beetle, Category::none);
                    pl.describe ([] (const FirmwareLibrary::Item& it)
                    {
                        FirmwareLibrary::Listing l;
                        if (it.file.getFileName().startsWith ("Nobody"))
                        {
                            l.how = FirmwareLibrary::Listing::How::name;
                            l.ref = "list:fomni";
                            l.name = "FoMni";
                        }
                        return l;
                    });
                    const auto o2 = itemFor (pl, other);
                    described = o2 && o2->category == Category::chords && o2->subcategory.isEmpty()
                             && itemFor (pl, beetle)->category == Category::none;
                }
                {
                    FirmwareLibrary pl (presetDb);
                    pl.rescan();
                    pl.waitForScan (30000);
                    kept = itemFor (pl, beetle).has_value() && itemFor (pl, beetle)->category == Category::none;
                }
                check (seeded && described && kept,
                       "a firmware first found by a known name gets its preset (beetle: Tracker), one first "
                       "described as one then, and one set back to none stays none");
            }
            lib.setCategory (junk, Category::none);
            lib.describe ([] (const FirmwareLibrary::Item&)
            {
                FirmwareLibrary::Listing l;
                l.how = FirmwareLibrary::Listing::How::name;
                l.ref = "list:x";
                l.name = "X";
                l.category = Category::synth;
                return l;
            });
            lib.setSubcategory (junk, "Organic / Pad");
            check (itemFor (lib, junk)->category == Category::synth && itemFor (lib, junk)->subcategory == "Organic / Pad",
                   "a sub category of the Hub's kind for it makes that kind its own category");
            lib.setSubcategory (junk, "Not One");
            check (itemFor (lib, junk)->subcategory.isEmpty() && itemFor (lib, junk)->category == Category::synth,
                   "and one its category has not clears it");
            lib.setSubcategory (junk, "Inst / Sample");
            lib.flush();
            {
                FirmwareLibrary again (db);
                check (itemFor (again, junk).has_value() && itemFor (again, junk)->subcategory == "Inst / Sample",
                       "the library keeps it");
            }
            lib.describe ([] (const FirmwareLibrary::Item&) { return FirmwareLibrary::Listing(); });
            lib.setCategory (junk, Category::utility);
            lib.setUrl (junk, "https://example.com/fw");
            lib.setCustomName (junk, "My Junk");
        }
        {
            const auto text = db.loadFileAsString();
            db.replaceWithText (text.replace ("\"category\": \"Utility\"", "\"category\": \"Novelty\""));
        }
        {
            FirmwareLibrary lib (db);
            const auto j = itemFor (lib, junk);
            check (lib.getRoot() == folder && j.has_value() && j->rating == 4 && j->category == Category::game
                       && j->subcategory == "Novelty / Fun" && j->url == "https://example.com/fw" && j->name() == "My Junk",
                   "the folder, rating, category, URL and name are kept, an old Novelty as Game / Novelty / Fun");

            junk.moveFileTo (moved);
            lib.rescan();
            lib.waitForScan (30000);
            const auto m = itemFor (lib, moved);
            check (m.has_value() && m->rating == 4 && m->name() == "My Junk" && m->added == j->added
                       && ! itemFor (lib, junk).has_value() && lib.items().size() == expected,
                   "moved and renamed in the folder, a firmware keeps what was said of it");

            const auto away = tmp.getChildFile ("Unplugged");
            folder.moveFileTo (away);
            lib.rescan();
            lib.waitForScan (30000);
            check (lib.isRootMissing() && lib.numItems() == 0, "a folder that is not there shows nothing");
            away.moveFileTo (folder);
            lib.rescan();
            lib.waitForScan (30000);
            check (lib.items().size() == expected && itemFor (lib, moved).has_value() && itemFor (lib, moved)->rating == 4,
                   "and forgets nothing: back, it is all there");

            LibraryView::Engines engines;
            engines.count = [] { return 2; };
            engines.selected = [] { return 0; };
            engines.label = [] (int i) { return "Engine " + juce::String (i + 1); };
            engines.load = [] (int, const juce::File&) {};
            LibraryView view (lib, engines);
            view.setSize (1000, 400);
            check (view.numRows() == (int) expected, "the table shows them");
            view.setSearch ("my JUNK");
            check (view.numRows() == 1 && view.itemAt (0).file == moved, "a search finds a firmware by its name");
            view.setSearch ("nothing like it");
            check (view.numRows() == 0, "and nothing that does not match");
            view.setSearch ({});
            if (haveFw)
            {
                view.sortBy (LibraryView::fileName, true);
                const bool up = view.itemAt (0).file == moved;
                view.sortBy (LibraryView::fileName, false);
                check (up && view.itemAt (0).file == shrub, "sorted by file name, either way");
                view.sortBy (LibraryView::rating, true);
                const bool ratedFirst = view.itemAt (0).file == moved;
                view.sortBy (LibraryView::rating, false);
                check (ratedFirst && view.itemAt (0).file == moved, "by rating, the unrated last either way");
            }

            moved.deleteFile();
            check (lib.trash (moved) && ! itemFor (lib, moved).has_value(), "a firmware deleted is forgotten");
            lib.dispatchPendingMessages();
            check (view.numRows() == (int) expected - 1, "and the table hears of it");
        }
        {
            using P = std::pair<juce::String, juce::String>;
            auto split = [] (const char* s) { return FirmwareLibrary::splitVersion (s); };
            check (split ("Crepuscular Homunculus 0.26.19") == P ("Crepuscular Homunculus", "0.26.19")
                       && split ("dub-1.4.3") == P ("dub", "1.4.3") && split ("bass-something-2-0.3") == P ("bass-something-2", "0.3")
                       && split ("felucca v1.8.0") == P ("felucca", "1.8.0") && split ("SHRUB V0.4") == P ("SHRUB", "0.4")
                       && split ("FM-1 Neverhood") == P ("FM-1 Neverhood", "") && split ("FM-1+VA-102") == P ("FM-1+VA-102", "")
                       && split ("os 3f9a2c41d0e7b") == P ("os", "3f9a2c4"),
                   "a name and its version come apart: \"" + split ("bass-something-2-0.3").first + "\" \""
                       + split ("bass-something-2-0.3").second + "\"");
            auto own = [] (const char* file, const char* banner)
            {
                FirmwareLibrary::Item it;
                it.file = juce::File ("/x").getChildFile (file);
                it.parsedName = banner;
                return it.ownName();
            };
            check (own ("shrub.fwsc", "SHRUB V0.4") == P ("SHRUB", "0.4") && own ("FM-1.fwsc", "FELUCCA v1.6.1") == P ("FELUCCA", "1.6.1")
                       && own ("TransitFM1 0.1.3.fwsc", "FM-1 Stock V15") == P ("TransitFM1", "0.1.3")
                       && own ("my_great_synth-2.0.fwsc", "") == P ("my great synth", "2.0"),
                   "its name is its file's, or what it calls itself when its file says no more: \""
                       + own ("FM-1.fwsc", "FELUCCA v1.6.1").first + "\", not a fork's \"" + own ("TransitFM1 0.1.3.fwsc", "FM-1 Stock V15").first + "\"");
        }
        check (LibraryView::openableUrl ("https://a.b/c") == "https://a.b/c" && LibraryView::openableUrl ("javascript:x").isEmpty()
                   && LibraryView::openableUrl ("file:///etc/passwd").isEmpty(),
               "a source URL opens only if it is http(s)");
        const auto font = juce::Font (juce::FontOptions (13.0f));
        const juce::String path ("/Users/someone/Documents/Firmwares/Synths/Deep/Somewhere/far/down");
        const auto cut = LibraryView::middleEllipsis (path, font, 160.0f);
        check (juce::GlyphArrangement::getStringWidth (font, cut) <= 160.0f && cut.startsWith ("/Users") && cut.endsWith ("down")
                   && cut.length() < path.length(),
               "a long path is cut in the middle: " + cut);
        {
            const auto dir = tmp.getChildFile ("Sorting");
            dir.createDirectory();
            FirmwareLibrary lib (tmp.getChildFile ("sorting.json"));
            for (const auto* n : { "Zeta", "Alpha", "Mid", "Beta", "Gamma" })
                dir.getChildFile (juce::String (n) + ".fwsc").replaceWithText (n);
            lib.setRoot (dir);
            lib.waitForScan (30000);
            auto f = [&dir] (const char* n) { return dir.getChildFile (juce::String (n) + ".fwsc"); };
            lib.setCategory (f ("Zeta"), Category::synth, "FM");
            lib.setCategory (f ("Alpha"), Category::synth, "VA / Retro");
            lib.setCategory (f ("Mid"), Category::synth, "FM");
            lib.setCategory (f ("Beta"), Category::synth);
            lib.setCategory (f ("Gamma"), Category::groovebox);
            LibraryView::Engines engines;
            engines.count = [] { return 1; };
            engines.selected = [] { return 0; };
            engines.label = [] (int) { return juce::String ("Engine 1"); };
            engines.load = [] (int, const juce::File&) {};
            LibraryView view (lib, engines);
            auto order = [&view]
            {
                juce::StringArray names;
                for (int r = 0; r < view.numRows(); ++r)
                    names.add (view.itemAt (r).name());
                return names.joinIntoString (" ");
            };
            view.sortBy (LibraryView::category, true);
            const auto up = order();
            view.sortBy (LibraryView::category, false);
            const auto down = order();
            check (up == "Gamma Mid Zeta Alpha Beta" && down == "Mid Zeta Alpha Beta Gamma",
                   "by category, then its sub category (none last), then A to Z: " + up + " | " + down);
        }
        {
            auto item = [] (const char* file, juce::int64 modified)
            {
                FirmwareLibrary::Item it;
                it.file = juce::File ("/x").getChildFile (file);
                it.modified = juce::Time (modified);
                return it;
            };
            const auto v110 = item ("x-1.10.fwsc", 1000), v19 = item ("x-1.9.fwsc", 2000), none = item ("x.fwsc", 3000),
                       bt = item ("x-1.9-bt.fwsc", 500), v19again = item ("x-v1.9.fwsc", 100),
                       hashed = item ("x-1.9-8b94d39.fwsc", 50), hash = item ("x 047d21f6154ff6f86c7d.fwsc", 9000),
                       year = item ("x 2026.10.22.fwsc", 10), semver = item ("x 0.3.2.fwsc", 20);
            auto listed = [&item] (const char* version)
            {
                auto it = item ("x.fwsc", 0);
                it.listing.how = FirmwareLibrary::Listing::How::download;
                it.listing.version = version;
                return it;
            };
            check (FirmwareLibrary::newer (v110, v19) == 1 && FirmwareLibrary::newer (v19, v110) == -1
                       && FirmwareLibrary::newer (none, v110) == 1 && FirmwareLibrary::newer (bt, v19) == 0
                       && FirmwareLibrary::newer (v19, v19again) == 1 && FirmwareLibrary::newer (v19, hashed) == 1
                       && FirmwareLibrary::newer (hash, v110) == 1 && FirmwareLibrary::newer (semver, year) == 1
                       && FirmwareLibrary::newer (listed ("drum-v0.27.0"), listed ("0.26.1")) == 1,
                   "of one name the newer is by version (1.10 after 1.9), else by date updated; 1.9-bt and 1.9 are neither, "
                   "1.9-8b94d39 is 1.9, and a hash or a year is no version to compare");
        }
        if (const auto mine = juce::SystemStats::getEnvironmentVariable ("FM1C_TEST_LIBRARY", {}); mine.isNotEmpty())
        {
            // what Clean Up would delete in a library of one's own (a copy of it: nothing is touched)
            const auto copy = tmp.getChildFile ("mine.json");
            juce::File (mine).copyFileTo (copy);
            FirmwareLibrary lib (copy);
            const auto items = lib.items();
            auto shown = [&items] (const juce::File& f)
            {
                for (const auto& it : items)
                    if (it.file == f)
                        return f.getFileName() + " [" + it.version() + "]";
                return f.getFileName();
            };
            const auto older = lib.olderVersions();
            std::cout << "  Clean Up in " << mine << ": " << older.size() << " of " << items.size() << std::endl;
            for (const auto& o : older)
                std::cout << "    delete " << shown (o.file) << "   keep " << shown (o.keep) << std::endl;
        }
        if (haveFw)
        {
            const auto dir = tmp.getChildFile ("Versions");
            dir.createDirectory();
            const auto old = dir.getChildFile ("shrub-0.4.fwsc"), fresh = dir.getChildFile ("shrub-0.5.fwsc"),
                       variant = dir.getChildFile ("shrub-0.5-bt.fwsc"), outside = tmp.getChildFile ("shrub-elsewhere.fwsc");
            for (const auto& f : { old, fresh, variant, outside })
                real.copyFileTo (f);
            FirmwareLibrary lib (tmp.getChildFile ("versions.json"));
            lib.setRoot (dir);
            lib.waitForScan (30000);
            lib.setRating (old, 3);
            lib.noteLaunch (old);
            lib.noteLaunch (old);
            const auto olderOnes = lib.olderVersions();
            check (olderOnes.size() == 1 && olderOnes[0].file == old && (olderOnes[0].keep == fresh || olderOnes[0].keep == variant),
                   "Clean Up finds the older of one name (shrub 0.4 of 0.4, 0.5, 0.5-bt): "
                       + juce::String ((int) olderOnes.size()));
            if (olderOnes.size() == 1)
            {
                const auto keep = olderOnes[0].keep;
                old.deleteFile();
                const bool replaced = lib.replace (old, keep);
                const auto k = itemFor (lib, keep);
                check (replaced && ! itemFor (lib, old).has_value() && k && k->rating == 3 && k->launches == 2
                           && lib.olderVersions().empty(),
                       "and deletes it, its rating and launches going to the one kept");
            }
            int before = 0, after = 0;
            for (const auto& it : lib.items())
                before += it.launches;
            lib.noteLaunch (outside);
            lib.flush();
            FirmwareLibrary again (tmp.getChildFile ("versions.json"));
            for (const auto& it : again.items())
                after += it.launches;
            check (after == before + 1, "a launch from outside the folder counts for the firmware with its bytes, and is kept");
        }
        tmp.deleteRecursively();
    }

    std::cout << "\n=== the firmware facts ===" << std::endl;
    {
        check (FirmwareFacts::keyOf ("https://github.com/Hugelton/Felucca") == "hugelton/felucca"
                   && FirmwareFacts::keyOf ("github.com/hugelton/Felucca.git") == "hugelton/felucca"
                   && FirmwareFacts::keyOf ("https://github.com/a/b/releases/download/v1/x.fwsc") == "a/b"
                   && FirmwareFacts::keyOf ("Owner/Name") == "owner/name"
                   && FirmwareFacts::keyOf ("https://example.com/a/b").isEmpty() && FirmwareFacts::keyOf ("felucca").isEmpty(),
               "a repository is known by its GitHub path, however its URL says it");

        const FirmwareFacts sample (R"json({"version":1,"scanned":"2026-11-12","firmwares":{
          "a/fork":{"repo":"A/Fork","commit":"0123456789ab","reviewed":true,"summary":"Two engines.","original":false,
            "base":{"repo":"hugelton/Felucca","name":"Felucca","how":"fork","confidence":"high","evidence":"a GitHub fork"},
            "hardware":"felucca-bsp",
            "engines":[{"name":"WAVES","kind":"wavetable","origin":"own"},{"name":"DX","kind":"FM","origin":"msfa"},
                       {"name":"OPS","kind":"FM","origin":"own"}],
            "origins":[{"project":"Mutable Instruments Plaits (eurorack)","license":"MIT","what":"speech","how":"code","confidence":"high"},
                       {"project":"Felucca","what":"its platform","how":"code","confidence":"high","fm1":true},
                       {"project":"Elektron Digitone","how":"technique","confidence":"high"}],
            "techniques":["PolyBLEP oscillators"],
            "findings":[{"kind":"ai","text":"CLAUDE.md at its top level.","confidence":"high"},
                        {"kind":"licence","text":"No licence.","confidence":"high"}],
            "license":"GPL-3.0","midi":["CC"],"languages":{"C":1200,"assembly":10}},
          "b/own":{"repo":"B/Own","original":true,"base":null,"engines":[]},
          "c/on-dinghy":{"repo":"C/On-Dinghy","original":true,"base":{"repo":"zvenson/dinghy","name":"Dinghy","how":"template"}}}})json");
        const auto* fork = sample.of ("https://github.com/a/fork");
        const auto* own = sample.of ("b/own");
        const auto* onTemplate = sample.of ("c/on-dinghy");
        check (sample.size() == 3 && sample.scanned() == "2026-11-12" && fork != nullptr && own != nullptr
                   && sample.of ("https://github.com/c/none") == nullptr,
               "facts read, each found by its repository");
        check (onTemplate != nullptr && onTemplate->builtOn() == "Dinghy (template)", "one on a starter template says so");
        check (fork != nullptr && fork->reviewed && fork->base.has_value() && fork->base->name == "Felucca"
                   && fork->builtOn() == "Felucca (a fork)" && fork->sound() == "FM, wavetable"
                   && fork->codeFrom() == "Mutable Instruments Plaits" && fork->findingKinds() == "AI tools, licence"
                   && fork->languages.size() == 2 && fork->languages[0].first == "C",
               "a firmware's facts: its base, its sound by its engines' kinds, the outside code it holds (not other FM-1 firmwares'), its findings");
        check (own != nullptr && own->builtOn() == "Its own code" && own->sound().isEmpty() && own->codeFrom().isEmpty(),
               "one of its own code");
        check (fork != nullptr && fork->searchText().contains ("Plaits") && fork->searchText().contains ("WAVES")
                   && fork->describe().getText().contains ("CLAUDE.md at its top level")
                   && fork->describe().getText().contains ("OUTSIDE CODE"),
               "they can be searched, and read in full");

        InfoPanel::Info listed;
        LibraryView::addListed (listed, { "synth" }, "Felucca", fork);
        auto row = [&listed] (const juce::String& label)
        {
            for (const auto& [l, v] : listed.facts)
                if (l == label)
                    return v;
            return juce::String();
        };
        check (listed.source == fork && row ("Built on") == "Felucca (a fork)" && row ("Sound") == "FM, wavetable"
                   && row ("Code from") == "Mutable Instruments Plaits" && row ("Findings") == "AI tools, licence",
               "the info panel shows them, with SOURCE FACTS for all of it");
        InfoPanel::Info unknown;
        LibraryView::addListed (unknown, {}, "SLOOP", nullptr);
        check (unknown.source == nullptr && unknown.facts.size() == 1 && unknown.facts[0].second == "SLOOP",
               "one not known shows its list's base");

        const auto& built = FirmwareFacts::get();
        const auto* felucca = built.of ("https://github.com/hugelton/Felucca");
        const auto* aFork = built.of ("https://github.com/vrcvs/Felucca");
        check (built.size() >= 400 && built.scanned().isNotEmpty(), "the built-in facts: " + juce::String (built.size()) + " firmwares");
        check (felucca != nullptr && felucca->reviewed && felucca->summary.isNotEmpty() && ! felucca->engines.empty(),
               "Felucca's, read by hand");
        check (aFork != nullptr && aFork->builtOn() == "Felucca (a fork)", "a fork of it is built on it");
    }

    std::cout << "\n=== the Cloud ===" << std::endl;
    {
        using Entry = CloudCatalog::Entry;
        using Status = CloudCatalog::Status;
        using Category = FirmwareLibrary::Category;
        const auto repo = juce::File (__FILE__).getParentDirectory().getParentDirectory();
        std::vector<Entry> listed;
        juce::String error;
        const bool reads = CloudCatalog::parse (repo.getParentDirectory().getChildFile ("web/firmwares.json").loadFileAsString(), listed, error);
        check (reads && listed.size() >= 50, "fm1-emu's list reads: " + juce::String ((int) listed.size()) + " firmwares " + error);
        auto byId = [&listed] (const juce::String& id) -> const Entry*
        {
            for (const auto& e : listed)
                if (e.id == id)
                    return &e;
            return nullptr;
        };
        const auto* felucca = byId ("felucca");
        const auto* stock = byId ("mvave");
        const auto* april = byId ("april");
        check (felucca != nullptr && felucca->package.startsWith ("https://") && felucca->author.isNotEmpty()
                   && felucca->hubPage() == "https://thefirmwarehub.com/#fw-felucca",
               "an entry has its package, its author and its card on the Hub");
        check (stock != nullptr && stock->bringYourOwn && stock->package.endsWith ("FM-1.fwsc"),
               "the stock firmware is M-VAVE's own download");
        check (april != nullptr && april->package.isEmpty() && april->embedded == "DEFAULT_FIRMWARE" && april->downloadable(),
               "April OS's package is the one its installer page keeps");
        std::vector<Entry> none;
        check (! CloudCatalog::parse ("<html>404</html>", none, error) && none.empty() && error.isNotEmpty(),
               "a page that is not the list is refused (" + error + ")");

        // mutant.cloud's list: its FM-1 firmwares, a package each, its bases and tags
        {
            const juce::String sha (juce::String::repeatedString ("ab", 32));
            const juce::String mutant (R"({
              "bases": { "felucca": { "name": "Felucca", "repo": "hugelton/Felucca" }, "original": { "name": "its own code" } },
              "entries": [
                { "id": "felucca", "kind": "firmware", "name": "Felucca", "repo": "hugelton/Felucca", "devices": ["fm1"], "base": "felucca",
                  "tags": ["synth"], "primaryTag": "synth",
                  "release": { "version": "v1.6", "assets": [ { "name": "felucca-1.6.fwsc", "url": "https://x.io/felucca-1.6.fwsc", "product": "FM-1_900", "sha256": ")" + sha + R"(" } ] } },
                { "id": "tess", "kind": "firmware", "name": "Tess", "repo": "a/tess", "devices": ["fm1", "smk37"], "base": "felucca",
                  "tags": ["sampler", "groovebox"], "primaryTag": "groovebox", "beta": true, "card": "https://x.io/card.png",
                  "links": [ { "label": "Install", "url": "https://x.io/install" }, { "label": "Try in browser", "url": "https://x.io/play" } ],
                  "release": { "version": "2.1", "date": "2026-10-30", "assets": [
                    { "name": "tess-2.1.fwsc", "url": "https://x.io/tess-2.1.fwsc", "product": "FM-1_700" },
                    { "name": "tess-2.1-1core.fwsc", "url": "https://x.io/tess-2.1-1core.fwsc", "product": "FM-1_700" },
                    { "name": "tess-2.1-smk37.fwsc", "url": "https://x.io/tess-2.1-smk37.fwsc", "product": "SMK-37 Pro_700" },
                    { "name": "FM-1-Original-V15.fwsc", "url": "https://x.io/stock.fwsc", "product": "FM-1_015" },
                    { "name": "tess-sounds.bin", "url": "https://x.io/sounds.bin" } ] } },
                { "id": "stock", "kind": "firmware", "name": "M-VAVE stock", "stock": true, "devices": ["fm1"], "base": "original",
                  "release": { "assets": [ { "name": "FM-1_015.fwsc", "url": "https://x.io/FM-1_015.fwsc", "product": "FM-1_015" } ] } },
                { "id": "pageonly", "kind": "firmware", "name": "Page Only", "repo": "b/page", "devices": ["fm1"], "tags": ["midi"], "primaryTag": "midi" },
                { "id": "smkonly", "kind": "firmware", "name": "SMK Only", "devices": ["smk37"] },
                { "id": "editor", "kind": "tool", "name": "An Editor", "devices": ["fm1"] } ] })");
            std::vector<Entry> m;
            const bool readsMutant = CloudCatalog::parse (mutant, m, error);
            auto in = [] (const std::vector<Entry>& es, const juce::String& id) -> const Entry*
            {
                for (const auto& e : es)
                    if (e.id == id)
                        return &e;
                return nullptr;
            };
            juce::StringArray ids;
            for (const auto& e : m)
                ids.add (e.id);
            const auto* fel = in (m, "felucca");
            const auto* tess = in (m, "tess");
            const auto* core = in (m, "tess/1core");
            check (readsMutant && ids.joinIntoString (",") == "felucca,tess,tess/1core,stock,pageonly",
                   "mutant.cloud's list reads its FM-1 firmwares, a package for the FM-1 each: " + ids.joinIntoString (",") + " " + error);
            check (fel != nullptr && fel->isBase && fel->base.isEmpty() && fel->version == "1.6" && fel->category == Category::synth
                       && fel->shownName() == "Felucca (base)" && fel->current && CloudCatalog::digestOf (*fel) == sha.substring (0, 32),
                   "a base is marked one (" + (fel != nullptr ? fel->shownName() : juce::String()) + "), its version without the v, its checksum");
            check (tess != nullptr && ! tess->isBase && tess->base == "Felucca" && tess->category == Category::groovebox
                       && tess->tags.joinIntoString (",") == "groovebox,sampler" && tess->beta && tess->date == "2026-10-30"
                       && tess->card == "https://x.io/card.png" && tess->installer == "https://x.io/install" && tess->links.size() == 2
                       && tess->package == "https://x.io/tess-2.1.fwsc",
                   "one built on it says so, its primary tag first and as its category, its pages and its card");
            check (core != nullptr && core->name == "Tess (1core)" && core->package.endsWith ("1core.fwsc") && core->key() == "tess/1core@2.1",
                   "a release's other package for the FM-1 is an entry of its own: " + (core != nullptr ? core->name : juce::String()));
            const auto* page = in (m, "pageonly");
            check (page != nullptr && ! page->downloadable() && page->category == Category::midi,
                   "one with no package installs from its page");

            std::vector<Entry> emu;
            CloudCatalog::parse (R"({ "firmwares": [
                { "id": "page", "name": "Page Only", "version": "3", "repo": "https://github.com/B/page/", "package": "https://y.io/page-3.fwsc", "hub": "pagehub" },
                { "id": "felucca", "name": "Felucca", "version": "1.5", "repo": "https://github.com/hugelton/Felucca", "package": "https://y.io/felucca-1.5.fwsc" },
                { "id": "extra", "name": "Only fm1-emu", "version": "1", "package": "https://y.io/extra.fwsc" },
                { "id": "mvave", "name": "M-VAVE stock firmware", "version": "015", "byo": true, "package": "https://m-vave.com/FM-1.fwsc" } ] })", emu, error);
            const auto merged = CloudCatalog::merge ({ m, emu });
            const auto* filled = in (merged, "pageonly");
            const auto* kept = in (merged, "felucca");
            check (merged.size() == m.size() + 1 && in (merged, "extra") != nullptr && filled != nullptr
                       && filled->package == "https://y.io/page-3.fwsc" && filled->version == "3" && filled->hub == "pagehub" && ! filled->current
                       && kept != nullptr && kept->version == "1.6" && kept->package.startsWith ("https://x.io/")
                       && in (merged, "mvave") == nullptr && in (merged, "stock") != nullptr,
                   "fm1-emu's list fills in a package mutant.cloud has none for (the same project), and a firmware it lacks; "
                   "M-VAVE's stock firmware is one");
        }

        const auto tmp = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("fm1c-cloud-test");
        tmp.deleteRecursively();
        const auto folder = tmp.getChildFile ("Firmwares"), served = tmp.getChildFile ("served");
        folder.createDirectory();
        served.createDirectory();
        const auto real = findFirmware (argc, argv);
        const bool haveFw = real.existsAsFile();
        if (haveFw)
            real.copyFileTo (served.getChildFile ("grove.fwsc"));
        served.getChildFile ("page-v0.9.25.fwsc").replaceWithText ("<html><body>Not Found</body></html>");
        auto urlOf = [] (const juce::File& f) { return juce::URL (f).toString (false); };
        // The list's firmware is GROVE, not SHRUB: the Cloud leaves out a SHRUB row of any list, as the
        // library keeps shrub.audio's own (CloudCatalog::remerge, ensureLocalShrub).
        const auto listFile = tmp.getChildFile ("list.json");
        auto writeList = [&] (const juce::String& groveVersion, const juce::String& brokenVersion = "1")
        {
            listFile.replaceWithText (
                R"({ "firmwares": [
                    { "id": "grove", "name": "GROVE", "version": ")" + groveVersion + R"(", "author": "xfer",
                      "repo": "https://github.com/xfer/FM1GroveOS", "package": ")" + urlOf (served.getChildFile ("grove.fwsc")) + R"(" },
                    { "id": "broken", "name": "Broken", "version": ")" + brokenVersion + R"(", "package": ")"
                        + urlOf (served.getChildFile ("page-v0.9.25.fwsc")) + R"(" },
                    { "id": "installer", "name": "Installer Only", "version": "1", "installer": "https://example.com/install" },
                    { "id": "shrubos", "name": "SHRUB", "version": "9", "package": "https://example.com/SHRUB.fwsc" },
                    { "name": "no id, skipped" }
                ] })");
        };
        writeList ("0.4");

        FirmwareLibrary lib (tmp.getChildFile ("library.json"));
        lib.setRoot (folder);
        lib.waitForScan (30000);
        const auto cache = tmp.getChildFile ("cloud.json");
        CloudCatalog cloud (lib, cache, { juce::URL (listFile) }, {});
        check (cloud.entries().empty(), "a Cloud with no list kept starts empty");
        cloud.refresh();
        check (cloud.isFetching() && cloud.waitForIdle (30000), "it fetches the list in the background");
        check (cloud.entries().size() == 3 && cloud.getFetchError().isEmpty() && cache.existsAsFile(),
               "and keeps it (" + juce::String ((int) cloud.entries().size()) + " entries) " + cloud.getFetchError());
        const auto* grove = cloud.find ("grove@0.4");
        const auto* broken = cloud.find ("broken@1");
        const auto* installer = cloud.find ("installer@1");
        check (grove != nullptr && broken != nullptr && installer != nullptr && cloud.statusOf (*grove) == Status::get
                   && cloud.statusOf (*installer) == Status::installerOnly,
               "one not in the library is to GET, one with no package installs from its page");
        check (cloud.find ("shrubos@9") == nullptr, "a list's SHRUB is left out: the library keeps shrub.audio's own");

        auto itemFor = [&lib] (const juce::File& f) -> std::optional<FirmwareLibrary::Item>
        {
            for (const auto& it : lib.items())
                if (it.file == f)
                    return it;
            return std::nullopt;
        };
        if (haveFw && grove != nullptr)
        {
            juce::File got;
            cloud.download (*grove, [&got] (const juce::File& f, const juce::String&) { got = f; });
            check (cloud.statusOf (*grove) == Status::downloading && cloud.waitForIdle (30000), "a download runs in the background");
            check (got == folder.getChildFile ("Cloud/GROVE 0.4.fwsc") && got.existsAsFile(),
                   "and goes into Cloud/ in the library's folder: " + got.getFullPathName());
            const auto it = itemFor (got);
            check (it.has_value() && it->cloudId == "grove@0.4" && it->url == "https://github.com/xfer/FM1GroveOS"
                       && it->isPackage && cloud.statusOf (*grove) == Status::inLibrary && cloud.fileOf (*grove) == got,
                   "it joins the library at once, In Library, its project for its source URL");
            lib.rescan();
            lib.waitForScan (30000);
            lib.dispatchPendingMessages();
            const auto again = itemFor (got);
            check (again.has_value() && again->cloudId == "grove@0.4" && cloud.statusOf (*grove) == Status::inLibrary,
                   "and a scan keeps it as the Cloud's");
        }
        if (broken != nullptr)
        {
            juce::String why;
            cloud.download (*broken, [&why] (const juce::File&, const juce::String& e) { why = e; });
            cloud.waitForIdle (30000);
            check (why.isNotEmpty() && cloud.statusOf (*broken) == Status::failed && ! folder.getChildFile ("Cloud/Broken 1.fwsc").exists(),
                   "a page that is no package is not written anywhere (" + why + ")");
            const auto failCache = cache.getSiblingFile (cache.getFileNameWithoutExtension() + "-failures.json");
            check (failCache.existsAsFile(),
                   "a failed download is kept beside the list for the next session");
            CloudCatalog again (lib, cache, { juce::URL (listFile) }, {});
            if (const auto* b = again.find ("broken@1"))
                check (again.statusOf (*b) == Status::failed && again.failureOf (*b).isNotEmpty(),
                       "a new CloudCatalog loads the failure back (" + again.failureOf (*b) + ")");
        }

        writeList ("0.5");
        cloud.refresh();
        cloud.waitForIdle (30000);
        if (haveFw)
            check (cloud.find ("grove@0.5") != nullptr && cloud.statusOf (*cloud.find ("grove@0.5")) == Status::update,
                   "a newer version of one in the library is an UPDATE");

        if (haveFw)
        {
            // the list behind what was downloaded (the Hub's newer one), and a release its list no
            // longer links put in the folder by hand, the list's version "latest"
            writeList ("0.3", "latest");
            cloud.refresh();
            cloud.waitForIdle (30000);
            const auto* older = cloud.find ("grove@0.3");
            check (older != nullptr && cloud.statusOf (*older) == Status::inLibrary
                       && cloud.fileOf (*older) == folder.getChildFile ("Cloud/GROVE 0.4.fwsc"),
                   "one older than the library's download is In Library, not an UPDATE");

            const auto byHand = folder.getChildFile ("Broken 0.9.45.fwsc");
            real.copyFileTo (byHand);
            lib.rescan();
            lib.waitForScan (30000);
            lib.dispatchPendingMessages();
            const auto* latest = cloud.find ("broken@latest");
            check (latest != nullptr && cloud.statusOf (*latest) == Status::inLibrary && cloud.fileOf (*latest) == byHand,
                   "one put in the folder by hand, newer than the package its list links, is In Library");
            byHand.moveFileTo (folder.getChildFile ("Broken 0.9.10.fwsc"));
            lib.rescan();
            lib.waitForScan (30000);
            lib.dispatchPendingMessages();
            check (latest != nullptr && cloud.statusOf (*latest) == Status::update,
                   "and one older than it is an UPDATE");
            folder.getChildFile ("Broken 0.9.10.fwsc").deleteFile();
            lib.rescan();
            lib.waitForScan (30000);
            lib.dispatchPendingMessages();

            writeList ("0.5");
            cloud.refresh();
            cloud.waitForIdle (30000);
        }

        {
            CloudCatalog offline (lib, cache, { juce::URL (tmp.getChildFile ("not-there.json")) }, {});
            check (offline.entries().size() == 3, "the list kept shows with no network");
            offline.refresh();
            offline.waitForIdle (30000);
            check (offline.getFetchError().isNotEmpty() && offline.entries().size() == 3,
                   "and a fetch that fails keeps it (" + offline.getFetchError() + ")");
        }
        {
            CloudCatalog fromWeb (lib, cache, { juce::URL ("https://example.invalid/firmwares.json") }, {});
            juce::String why;
            if (const auto* e = fromWeb.find ("grove@0.5"))
                fromWeb.download (*e, [&why] (const juce::File&, const juce::String& err) { why = err; });
            fromWeb.waitForIdle (30000);
            check (why.contains ("not on the web"), "a list from the web may not point at files on this computer");
        }
        if (haveFw)
        {
            const auto mine = tmp.getChildFile ("Mine"), own = mine.getChildFile ("my own grove.fwsc");
            mine.createDirectory();
            real.copyFileTo (own);
            FirmwareLibrary ml (tmp.getChildFile ("mine.json"));
            ml.setRoot (mine);
            ml.waitForScan (30000);
            const auto digest = ml.items().empty() ? juce::String() : ml.items()[0].digest;
            const auto mineList = tmp.getChildFile ("mine-list.json");
            mineList.replaceWithText (R"({ "bases": {}, "entries": [ { "id": "grovem", "kind": "firmware", "name": "GROVE", "devices": ["fm1"],
                "release": { "version": "v0.4", "assets": [ { "name": "grove-0.4.fwsc", "url": ")" + urlOf (served.getChildFile ("grove.fwsc"))
                                      + R"(", "product": "FM-1_900", "sha256": ")" + digest + juce::String::repeatedString ("0", 32) + R"(" } ] } } ] })");
            CloudCatalog mc (ml, tmp.getChildFile ("mine-cloud.json"), { juce::URL (mineList) }, {});
            mc.refresh();
            mc.waitForIdle (30000);
            ml.dispatchPendingMessages();
            const auto* e = mc.find ("grovem@0.4");
            check (digest.isNotEmpty() && e != nullptr && mc.statusOf (*e) == Status::inLibrary && mc.fileOf (*e) == own,
                   "a firmware put in the folder some other way, byte for byte the list's, is In Library: no second copy to GET");
        }

        // The real lists, over HTTPS: only when asked, as it needs the network. On Linux this is
        // what tells whether JUCE was built with curl (without it, URL has no TLS).
        if (juce::SystemStats::getEnvironmentVariable ("FM1C_TEST_NETWORK", {}).isNotEmpty())
        {
            CloudCatalog live (lib, tmp.getChildFile ("live.json"),
                               { juce::URL (CloudCatalog::kListUrl), juce::URL (CloudCatalog::kFillListUrl) },
                               juce::URL (CloudCatalog::kHubCatalogUrl));
            live.refresh();
            live.waitForIdle (60000);
            check (live.entries().size() > 10 && live.getFetchError().isEmpty(),
                   "the real lists come over HTTPS (" + juce::String ((int) live.entries().size()) + " entries) " + live.getFetchError());
        }

        check (CloudCatalog::resolve (juce::URL ("https://thefirmwarehub.com/catalog.json"), "fw/a-1.fwsc") == "https://thefirmwarehub.com/fw/a-1.fwsc"
                   && CloudCatalog::resolve (juce::URL ("https://x.io/app/install/"), "./b.fwsc") == "https://x.io/app/install/b.fwsc"
                   && CloudCatalog::resolve (juce::URL ("https://x.io/app/index.html"), "/fw/c.fwsc") == "https://x.io/fw/c.fwsc"
                   && CloudCatalog::resolve (juce::URL ("https://x.io/app/"), "//cdn.io/d.fwsc") == "https://cdn.io/d.fwsc",
               "a page's paths resolve as a browser's do");
        const auto named = CloudCatalog::packagesNamedIn (R"(<a href="firmware/os-1.2.fwsc">get</a> fetch('../FM-1.fwsc'); x="os-1.2.fwsc" y.fwscz)");
        check (named.size() == 2 && named[0] == "firmware/os-1.2.fwsc" && named[1] == "os-1.2.fwsc",
               "an installer page's packages are found, M-VAVE's own FM-1.fwsc not among them: " + named.joinIntoString (", "));
        check (CloudCatalog::embeddedIn ("var A = 1; const DEFAULT_FIRMWARE = 'QUJD+/==';", "DEFAULT_FIRMWARE") == "QUJD+/=="
                   && CloudCatalog::embeddedIn ("DEFAULT_FIRMWARE(x)", "DEFAULT_FIRMWARE").isEmpty(),
               "and a package a page keeps inside it");

        // the Hub: fm1-emu's list names a package the Hub has replaced since
        if (haveFw)
        {
            const auto hubDir = tmp.getChildFile ("hub");
            hubDir.getChildFile ("fw").createDirectory();
            real.copyFileTo (hubDir.getChildFile ("fw/shrub-0.6.fwsc"));
            real.copyFileTo (hubDir.getChildFile ("fw/shrub-0.7.fwsc"));
            real.copyFileTo (hubDir.getChildFile ("fw/bad.fwsc"));
            const auto digest = FirmwareLibrary::probe (real).digest;
            const auto hubFile = hubDir.getChildFile ("catalog.json");
            auto writeHub = [&] (const juce::String& shrubPkg, const juce::String& shrubVersion)
            {
                hubFile.replaceWithText (R"({ "firmwares": [
                    { "id": "shrubhub", "version": ")" + shrubVersion + R"(", "pkg": ")" + shrubPkg + R"(", "sha256": ")" + digest + juce::String::repeatedString ("0", 32) + R"(" },
                    { "id": "badhub", "version": "2", "pkg": "fw/bad.fwsc", "sha256": ")" + juce::String::repeatedString ("ab", 32) + R"(" },
                    { "id": "nopkg", "name": "No Package Hub", "author": "someone", "what": "Drums, only on the Hub", "kind": ["drums", "synth"],
                      "repo": "o/n", "version": "1", "pkg": null } ] })");
            };
            writeHub ("fw/shrub-0.6.fwsc", "0.6");
            const auto installerPage = served.getChildFile ("install/index.html");
            installerPage.getParentDirectory().getChildFile ("firmware").createDirectory();
            real.copyFileTo (served.getChildFile ("install/firmware/os-3.fwsc"));
            installerPage.replaceWithText (R"(<html><script src="app.js"></script><a href="firmware/os-3.fwsc">Install</a></html>)");
            juce::MemoryBlock fwBytes;
            real.loadFileAsData (fwBytes);
            const auto keeps = served.getChildFile ("keeps.html");
            keeps.replaceWithText ("<script>const DEFAULT_FIRMWARE = \"" + juce::Base64::toBase64 (fwBytes.getData(), fwBytes.getSize()) + "\";</script>");
            const auto hubList = tmp.getChildFile ("hub-list.json");
            hubList.replaceWithText (
                R"({ "firmwares": [
                    { "id": "stale", "name": "Stale", "version": "0.5", "hub": "shrubhub", "package": ")" + urlOf (hubDir.getChildFile ("fw/shrub-0.5.fwsc")) + R"(" },
                    { "id": "bad", "name": "Bad", "version": "1", "hub": "badhub", "package": ")" + urlOf (hubDir.getChildFile ("fw/gone.fwsc")) + R"(" },
                    { "id": "linked", "name": "Linked", "version": "3", "installer": ")" + urlOf (installerPage) + R"(", "package": ")" + urlOf (served.getChildFile ("gone.fwsc")) + R"(" },
                    { "id": "kept", "name": "Kept", "version": "1", "installer": ")" + urlOf (keeps) + R"(", "embedded": "DEFAULT_FIRMWARE" } ] })");
            FirmwareLibrary hubLib (tmp.getChildFile ("hub-library.json"));
            tmp.getChildFile ("HubFirmwares").createDirectory();
            hubLib.setRoot (tmp.getChildFile ("HubFirmwares"));
            hubLib.waitForScan (30000);
            CloudCatalog withHub (hubLib, tmp.getChildFile ("hub-cloud.json"), { juce::URL (hubList) }, juce::URL (hubFile));
            withHub.refresh();
            withHub.waitForIdle (30000);
            const auto* stale = withHub.find ("stale@0.6");
            check (stale != nullptr && stale->package.endsWith ("fw/shrub-0.6.fwsc") && withHub.getHubError().isEmpty(),
                   "an entry the Hub lists takes the Hub's version and package now");
            juce::File got;
            juce::String why;
            auto get = [&] (const juce::String& key)
            {
                got = juce::File();
                why = {};
                if (const auto* e = withHub.find (key))
                    withHub.download (*e, [&] (const juce::File& f, const juce::String& err) { got = f; why = err; });
                withHub.waitForIdle (30000);
            };
            get ("stale@0.6");
            check (got.existsAsFile() && got.getFileName() == "Stale 0.6.fwsc" && withHub.statusOf (*withHub.find ("stale@0.6")) == CloudCatalog::Status::inLibrary,
                   "and downloads it, its checksum the Hub's " + why);

            // replaced on the Hub after the catalog was read: the download asks the Hub again
            writeHub ("fw/shrub-0.7.fwsc", "0.7");
            hubDir.getChildFile ("fw/shrub-0.6.fwsc").deleteFile();
            hubLib.trash (got);
            withHub.dispatchPendingMessages();
            get ("stale@0.6");
            check (got.getFileName() == "Stale 0.7.fwsc" && withHub.find ("stale@0.7") != nullptr
                       && withHub.statusOf (*withHub.find ("stale@0.7")) == CloudCatalog::Status::inLibrary,
                   "a package gone from the Hub is the Hub's newer one: " + got.getFileName() + " " + why);
            get ("bad@2");
            check (! got.exists() && why.contains ("checksum"), "one that is not what the Hub's checksum says is refused (" + why + ")");
            get ("linked@3");
            check (got.existsAsFile(), "a package gone is the one its installer page links " + why);
            get ("kept@1");
            check (got.existsAsFile() && FirmwareLibrary::probe (got).isPackage, "and one its installer page keeps inside it " + why);

            // what the lists say of what is in the library
            using How = FirmwareLibrary::Listing::How;
            const auto hubRoot = hubLib.getRoot();
            real.copyFileTo (hubRoot.getChildFile ("FM-1 my copy.fwsc"));
            hubRoot.getChildFile ("Linked_v2.fwsc").replaceWithText ("not one");
            hubRoot.getChildFile ("no-package-hub-1.2.fwsc").replaceWithText ("nor this");
            hubRoot.getChildFile ("Unheard Of 1.0.fwsc").replaceWithText ("nor this");
            hubLib.rescan();
            hubLib.waitForScan (30000);
            hubLib.dispatchPendingMessages();
            auto listed = [&hubLib] (const juce::String& fileName)
            {
                for (const auto& it : hubLib.items())
                    if (it.file.getFileName() == fileName)
                        return it;
                return FirmwareLibrary::Item();
            };
            const auto copy = listed ("FM-1 my copy.fwsc");
            check (copy.listing.how == How::checksum && copy.name() == "Stale" && copy.version() == "0.7" && copy.listing.ref == "list:stale",
                   "a package the Hub has byte for byte is the Hub's, whatever its file is named: " + copy.name() + " " + copy.version());
            const auto fetched = listed ("Kept 1.fwsc");
            check (fetched.listing.how == How::download && fetched.name() == "Kept" && fetched.version() == "1",
                   "one downloaded is the entry it was downloaded as");
            const auto byName = listed ("Linked_v2.fwsc");
            check (byName.listing.how == How::name && byName.name() == "Linked" && byName.version() == "2",
                   "one named for a firmware is that firmware, its version its file's: " + byName.name() + " " + byName.version());
            const auto hubOnly = listed ("no-package-hub-1.2.fwsc");
            check (hubOnly.name() == "No Package Hub" && hubOnly.listing.author == "someone" && hubOnly.listing.about == "Drums, only on the Hub"
                       && hubOnly.shownCategory() == FirmwareLibrary::Category::drums && hubOnly.category == FirmwareLibrary::Category::none
                       && hubOnly.url == "https://github.com/o/n" && hubOnly.listing.ref == "hub:nopkg",
                   "the Hub describes its own too: its name, author, what it is, its kind as a category, its project");
            const auto unheard = listed ("Unheard Of 1.0.fwsc");
            check (unheard.listing.how == How::none && unheard.name() == "Unheard Of" && unheard.version() == "1.0",
                   "one no list knows is named for its file, its version apart");
            hubLib.flush();
            {
                FirmwareLibrary reopened (tmp.getChildFile ("hub-library.json"));
                const auto kept = [&reopened]
                {
                    for (const auto& it : reopened.items())
                        if (it.file.getFileName() == "FM-1 my copy.fwsc")
                            return it;
                    return FirmwareLibrary::Item();
                }();
                check (kept.listing == copy.listing, "and the library keeps what they say");
            }

            CloudCatalog again (hubLib, tmp.getChildFile ("hub-cloud.json"), { juce::URL (hubList) }, juce::URL (hubFile));
            check (again.find ("stale@0.7") != nullptr, "the Hub's packages are kept with the list");
            check (again.describe (hubOnly).name == "No Package Hub" && again.describe (copy).how == How::checksum,
                   "and what the Hub says of them");
            withHub.waitForIdle (30000);
        }

        LibraryView::Engines engines;
        engines.count = [] { return 2; };
        engines.selected = [] { return 0; };
        engines.label = [] (int i) { return "Engine " + juce::String (i + 1); };
        engines.load = [] (int, const juce::File&) {};
        {
            CloudView view (cloud, lib, engines);
            view.setSize (1000, 400);
            check (view.numRows() == 3, "the Cloud's table lists them");
            view.setSearch ("XFER");
            check (view.numRows() == 1 && view.entryAt (0).id == "grove", "a search finds a firmware by its author");
            view.setSearch ({});
            view.sortBy (CloudView::status, true);
            check (! haveFw || view.entryAt (0).id == "grove", "sorted by status, an UPDATE first");
        }
        {
            LibraryView view (lib, engines, &cloud);
            view.setSize (1000, 400);
            view.showCloud (true);
            check (view.isCloudShown() && lib.isCloudShown() && view.cloudView() != nullptr, "LOCAL | CLOUD shows the Cloud");
            const int fwscRows = view.cloudView()->numRows();
            view.showTab (LibraryView::Tab::cloudRfm1);
            check (view.isCloudShown() && view.isRfm1Shown() && lib.isRfm1Shown() && view.cloudView()->numRows() == 0,
                   "CLOUD RFM1 lists only .rfm1s (this list has none)");
            lib.flush();
            check (FirmwareLibrary (tmp.getChildFile ("library.json")).isRfm1Shown(), "and the library remembers the tab");
            view.showTab (LibraryView::Tab::cloud);
            check (! view.isRfm1Shown() && ! lib.isRfm1Shown() && fwscRows > 0 && view.cloudView()->numRows() == fwscRows,
                   "CLOUD lists its .fwscs again");
            view.showCloud (false);
            check (! view.isCloudShown() && ! lib.isCloudShown(), "and back");
            LibraryView none (lib, engines);
            none.showCloud (true);
            check (! none.isCloudShown(), "a library with no Cloud has none to show");
        }
        cloud.waitForIdle (30000);

        if (juce::SystemStats::getEnvironmentVariable ("FM1C_TEST_NETWORK", {}).isNotEmpty())
        {
            FirmwareLibrary netLib (tmp.getChildFile ("net-library.json"));
            CloudCatalog net (netLib, tmp.getChildFile ("net-cloud.json"));
            net.refresh();
            net.waitForIdle (60000);
            check (net.entries().size() >= 50 && net.getHubError().isEmpty(),
                   "mutant.cloud's list, with fm1-emu's: " + juce::String ((int) net.entries().size()) + " firmwares " + net.getFetchError()
                       + net.getHubError());
            // every package the list (with the Hub's) names is there: a HEAD-sized look at each
            tmp.getChildFile ("NetFirmwares").createDirectory();
            netLib.setRoot (tmp.getChildFile ("NetFirmwares"));
            netLib.waitForScan (30000);
            juce::StringArray failed;
            int got = 0;
            for (const auto& e : net.entries())
            {
                if (! e.downloadable())
                    continue;
                net.download (e, [&failed, &got, title = e.title()] (const juce::File& f, const juce::String& why)
                {
                    if (f.existsAsFile())
                        ++got;
                    else
                        failed.add (title + ": " + why);
                });
            }
            net.waitForIdle (600000);
            check (failed.isEmpty(), "every firmware downloads: " + juce::String (got) + " did"
                                         + (failed.isEmpty() ? juce::String() : ", not\n      " + failed.joinIntoString ("\n      ")));
        }
        tmp.deleteRecursively();
    }

    std::cout << "\n=== native firmwares (.rfm1) ===" << std::endl;
    {
        using Entry = CloudCatalog::Entry;
        using Category = FirmwareLibrary::Category;
        auto in = [] (const std::vector<Entry>& v, const juce::String& id) -> const Entry*
        {
            for (const auto& e : v)
                if (e.id == id)
                    return &e;
            return nullptr;
        };
        const auto shaA = juce::String::repeatedString ("ab", 32), shaB = juce::String::repeatedString ("CD", 32);
        juce::String error;
        std::vector<Entry> site, release, cards, fwsc, notSite;
        check (CloudCatalog::parse (R"({ "fwCatalog": {}, "firmwares": [
                   { "id": "felucca", "name": "Felucca", "version": "1.8.4", "author": "H", "authorFull": "Leo K", "category": "Synth",
                     "what": "The base", "repo": "hugelton/Felucca", "image": "img/tiles/felucca.png", "editor": "https://e.io/",
                     "rfm1": { "file": "fw/rfm1/felucca-1.8.4.rfm1", "sha256": ")" + shaA + R"(", "size": 1000, "version": "1.8.4" } },
                   { "id": "elasticat", "name": "ElastiCat", "version": "0.6.101",
                     "rfm1": { "file": "fw/rfm1/elasticat-0.6.101.rfm1", "sha256": ")" + shaA + R"(", "size": 10, "virtual": true } },
                   { "id": "emuonly", "name": "Emu Only", "emu": { "pkg": "https://x.io/e.fwsc" } } ] })",
                                    site, error, juce::URL ("https://example.com/catalog.json")),
               "RemoteFM1's catalog reads " + error);
        const auto* fel = in (site, "rfm1/felucca");
        const auto* cat = in (site, "rfm1/elasticat");
        check (site.size() == 2 && fel != nullptr && cat != nullptr && in (site, "rfm1/emuonly") == nullptr,
               "its firmwares with an .rfm1 are rows of their own, \"rfm1/<id>\"");
        check (fel != nullptr && fel->rfm1 && ! fel->fantasy && fel->package == "https://example.com/fw/rfm1/felucca-1.8.4.rfm1"
                   && fel->sha256 == shaA && fel->size == 1000 && fel->version == "1.8.4" && fel->author == "Leo K"
                   && fel->category == Category::synth && fel->card == "https://example.com/img/tiles/felucca.png"
                   && fel->repo == "https://github.com/hugelton/Felucca" && fel->fileName() == "Felucca 1.8.4.rfm1",
               "a row has its file and artwork beside the catalog, its size and checksum, and is saved as an .rfm1");
        check (cat != nullptr && cat->fantasy && cat->formatName() == "Fantasy CFW" && fel != nullptr && fel->formatName() == "RFM1 native",
               "a Fantasy CFW (\"virtual\") says so");

        check (CloudCatalog::parse (R"({ "tag_name": "current", "assets": [
                   { "name": "felucca-1.8.4.rfm1", "size": 1000, "digest": "sha256:)" + shaA + R"(", "browser_download_url": "https://gh.io/felucca-1.8.4.rfm1" },
                   { "name": "elasticat-0.6.103.rfm1", "size": 20, "digest": "sha256:)" + shaB + R"(", "browser_download_url": "https://gh.io/elasticat-0.6.103.rfm1" },
                   { "name": "after_images-3.10.rfm1", "size": 30, "digest": "sha256:)" + shaA + R"(", "browser_download_url": "https://gh.io/after_images-3.10.rfm1" },
                   { "name": "SHA256SUMS", "size": 5, "browser_download_url": "https://gh.io/SHA256SUMS" } ] })", release, error)
                   && release.size() == 3 && in (release, "rfm1/after_images") != nullptr
                   && in (release, "rfm1/after_images")->name == "After Images" && in (release, "rfm1/after_images")->version == "3.10"
                   && in (release, "rfm1/elasticat")->sha256 == shaB.toLowerCase(),
               "the RemoteFM1FW release reads: its .rfm1 assets, named <id>-<version>, with GitHub's digests");
        check (CloudCatalog::parse (R"({ "schema": 1, "firmwares": {
                   "after_images": { "what": "Echoes", "author": "Ana", "category": "Drums", "image": "images/after_images.webp" },
                   "ghost": { "what": "No .rfm1 of it anywhere" } } })", cards, error,
                                    juce::URL ("https://raw.example.com/catalog/catalog.json"))
                   && cards.size() == 2,
               "its cards read");
        CloudCatalog::parse (R"({ "firmwares": [
            { "id": "felucca", "name": "Felucca", "version": "1.5", "repo": "https://github.com/hugelton/Felucca", "package": "https://y.io/felucca-1.5.fwsc" } ] })",
                             fwsc, error);

        auto merged = CloudCatalog::merge ({ fwsc, site, release, cards });
        const auto* asFwsc = in (merged, "felucca");
        const auto* asRfm1 = in (merged, "rfm1/felucca");
        const auto* newer = in (merged, "rfm1/elasticat");
        const auto* carded = in (merged, "rfm1/after_images");
        check (merged.size() == 4 && asFwsc != nullptr && ! asFwsc->rfm1 && asFwsc->package == "https://y.io/felucca-1.5.fwsc"
                   && asRfm1 != nullptr && asRfm1->package.endsWith ("felucca-1.8.4.rfm1"),
               "a firmware's .fwsc and its .rfm1 stay rows of their own: one is never the other's package");
        check (newer != nullptr && newer->version == "0.6.103" && newer->package == "https://gh.io/elasticat-0.6.103.rfm1"
                   && newer->size == 20 && newer->sha256 == shaB.toLowerCase() && newer->fantasy && newer->name == "ElastiCat",
               "the release's newer build replaces the site's, which still names it and says it is a Fantasy CFW");
        check (carded != nullptr && carded->about == "Echoes" && carded->author == "Ana" && carded->category == Category::drums
                   && carded->card == "https://raw.example.com/catalog/images/after_images.webp" && in (merged, "rfm1/ghost") == nullptr,
               "a card fills in a firmware the site has yet to list; one with no .rfm1 is no row");

        {
            // the site's own id may drop the underscores its file keeps ("basssomething2", bass_something_2-0.9.5.rfm1)
            std::vector<Entry> oddSite, oddRelease;
            CloudCatalog::parse (R"({ "fwCatalog": {}, "firmwares": [
                { "id": "basssomething2", "name": "Bass Something 2", "author": "John Brown", "beta": true,
                  "rfm1": { "file": "fw/rfm1/bass_something_2-0.9.5.rfm1", "sha256": ")" + shaA + R"(", "size": 40, "version": "0.9.5" } } ] })",
                                 oddSite, error, juce::URL ("https://example.com/catalog.json"));
            CloudCatalog::parse (R"({ "tag_name": "current", "assets": [
                { "name": "bass_something_2-0.9.5.rfm1", "size": 40, "digest": "sha256:)" + shaA + R"(",
                  "browser_download_url": "https://gh.io/bass_something_2-0.9.5.rfm1" } ] })", oddRelease, error);
            const auto one = CloudCatalog::merge ({ oddSite, oddRelease });
            check (one.size() == 1 && one[0].id == "rfm1/bass_something_2" && one[0].author == "John Brown" && one[0].name == "Bass Something 2",
                   "a firmware the site and the release name differently is one row, keyed by its file");
        }

        CloudCatalog::HubIndex hub;
        hub["felucca"] = { "https://hub.io/felucca-1.6.fwsc", "1.6", shaB, "Felucca", "", "", "https://github.com/hugelton/Felucca", "", Category::synth };
        CloudCatalog::applyHub (merged, hub);
        check (in (merged, "rfm1/felucca")->package.endsWith ("felucca-1.8.4.rfm1") && in (merged, "rfm1/felucca")->hub.isEmpty()
                   && in (merged, "felucca")->package == "https://hub.io/felucca-1.6.fwsc",
               "the Hub's packages are .fwsc: an .rfm1's row keeps its own");

        // with a real .rfm1: $FM1C_TEST_RFM1
        const juce::File cart (juce::SystemStats::getEnvironmentVariable ("FM1C_TEST_RFM1", {}));
        if (! cart.existsAsFile())
        {
            std::cout << "  (set FM1C_TEST_RFM1 to an .rfm1 for the library, Cloud and engine checks)" << std::endl;
        }
        else
        {
            const auto p = FirmwareLibrary::probe (cart);
            check (p.isPackage && FirmwareLibrary::isRfm1Identity (p.identity) && p.name.isNotEmpty() && p.digest.length() == 32,
                   "the library reads " + cart.getFileName() + ": " + p.identity + ", \"" + p.name + "\"");

            const auto tmp = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("fm1c-rfm1-test");
            tmp.deleteRecursively();
            const auto folder = tmp.getChildFile ("Firmwares"), served = tmp.getChildFile ("served");
            folder.createDirectory();
            served.createDirectory();
            cart.copyFileTo (served.getChildFile ("cart.rfm1"));
            const auto sha = p.digest + juce::String::repeatedString ("0", 32);   // (the first half is what is checked)
            const auto url = juce::URL (served.getChildFile ("cart.rfm1")).toString (false);
            const auto listFile = tmp.getChildFile ("catalog.json");
            listFile.replaceWithText (R"({ "fwCatalog": {}, "firmwares": [
                { "id": "good", "name": "Good", "version": "1", "rfm1": { "url": ")" + url + R"(", "sha256": ")" + sha + R"(", "size": )"
                    + juce::String (cart.getSize()) + R"( } },
                { "id": "short", "name": "Short", "version": "1", "rfm1": { "url": ")" + url + R"(", "sha256": ")" + sha + R"(", "size": 12 } },
                { "id": "other", "name": "Other", "version": "1", "rfm1": { "url": ")" + url + R"(", "sha256": ")" + shaA + R"(" } } ] })");

            FirmwareLibrary lib (tmp.getChildFile ("library.json"));
            lib.setRoot (folder);
            lib.waitForScan (30000);
            CloudCatalog cloud (lib, tmp.getChildFile ("cloud.json"), { juce::URL (listFile) }, {});
            cloud.refresh();
            cloud.waitForIdle (30000);
            const auto* good = cloud.find ("rfm1/good@1");
            const auto* shrt = cloud.find ("rfm1/short@1");
            const auto* other = cloud.find ("rfm1/other@1");
            check (good != nullptr && shrt != nullptr && other != nullptr, "a catalog on disk lists them");
            if (good != nullptr && shrt != nullptr && other != nullptr)
            {
                juce::File got;
                juce::String whyShort, whyOther;
                const auto goodEntry = *good, shortEntry = *shrt, otherEntry = *other;
                cloud.download (goodEntry, [&got] (const juce::File& f, const juce::String&) { got = f; });
                cloud.download (shortEntry, [&whyShort] (const juce::File&, const juce::String& e) { whyShort = e; });
                cloud.download (otherEntry, [&whyOther] (const juce::File&, const juce::String& e) { whyOther = e; });
                cloud.waitForIdle (60000);
                lib.dispatchPendingMessages();
                check (got == folder.getChildFile ("Cloud/Good 1.rfm1") && got.existsAsFile(), "a download is kept as an .rfm1: " + got.getFullPathName());
                check (whyShort.contains ("12"), "one not the size its list says is refused: " + whyShort);
                check (whyOther.contains ("checksum"), "and one not its checksum: " + whyOther);
                bool found = false;
                for (const auto& it : lib.items())
                    if (it.file == got)
                        found = it.isRfm1() && it.cloudId == "rfm1/good@1" && it.name() == "Good"
                             && it.ownName().first == p.name.upToLastOccurrenceOf (" ", false, false)
                             && cloud.statusOf (goodEntry) == CloudCatalog::Status::inLibrary;
                check (found, "it joins the library as its list names it (its own name its manifest's), In Library");
                lib.rescan();
                lib.waitForScan (30000);
                lib.dispatchPendingMessages();
                found = false;
                for (const auto& it : lib.items())
                    found = found || (it.file == got && it.isRfm1() && it.isFantasy() == p.identity.startsWith (FirmwareLibrary::kFantasyIdentity));
                check (found, "a scan finds .rfm1 files");
            }

            // the engine runs it
            auto* e = fm1e_create();
            char msg[512] {};
            const auto path = cart.getFullPathName().toStdString();
            const int r = fm1e_load_file (e, path.c_str(), msg, sizeof (msg));
            check (r == 0 && juce::String (msg).contains (p.name), "the engine loads it: " + juce::String (msg));
            std::vector<juce::uint16> lcd (FM1E_LCD_W * FM1E_LCD_H);
            Fm1eStatus st {};
            for (int i = 0; i < 40; ++i)
            {
                juce::Thread::sleep (50);
                fm1e_view (e, lcd.data(), nullptr, &st);
                if (std::any_of (lcd.begin(), lcd.end(), [] (juce::uint16 px) { return px != 0; }))
                    break;
            }
            check (st.booted && ! st.halted && std::any_of (lcd.begin(), lcd.end(), [] (juce::uint16 px) { return px != 0; }),
                   "it boots and draws");
            std::string json (fm1e_labels (e, nullptr, 0), '\0');
            fm1e_labels (e, (uint8_t*) json.data(), json.size());
            const auto labels = juce::JSON::parse (juce::String (json));
            check (labels.isArray() && (labels.size() == 0 || labels.size() == 49),
                   "its labels: " + juce::String (labels.size()) + " named (" + juce::String (json).substring (0, 80) + ")");

            // a preset of it (Save Preset, AutoSample, Capture WT): its state, and booting it back
            char why[512] {};
            const int saved = fm1e_save_state (e, why, sizeof (why));
            std::vector<uint8_t> state (fm1e_state (e, nullptr, 0)), pkg (fm1e_package (e, nullptr, 0)), flash (fm1e_flash (e, nullptr, 0));
            fm1e_state (e, state.data(), state.size());
            fm1e_package (e, pkg.data(), pkg.size());
            fm1e_flash (e, flash.data(), flash.size());
            check (saved == 0 && ! state.empty(), "it saves a machine state (" + juce::String ((int) state.size() / 1024) + " KiB) " + juce::String (why));
            auto* back = fm1e_create();
            fm1e_boot_state (back, p.name.toRawUTF8(), pkg.data(), pkg.size(), flash.data(), flash.size(), state.data(), state.size());
            int restored = 1;
            for (int i = 0; i < 100 && restored == 1; ++i)
            {
                juce::Thread::sleep (50);
                restored = fm1e_restore_result (back, why, sizeof (why));
            }
            std::fill (lcd.begin(), lcd.end(), 0);
            for (int i = 0; i < 40 && std::none_of (lcd.begin(), lcd.end(), [] (juce::uint16 px) { return px != 0; }); ++i)
            {
                juce::Thread::sleep (50);
                fm1e_view (back, lcd.data(), nullptr, &st);
            }
            check (restored == 0 && ! st.halted && std::any_of (lcd.begin(), lcd.end(), [] (juce::uint16 px) { return px != 0; }),
                   "and boots back into it, not afresh " + juce::String (why));
            fm1e_destroy (back);
            fm1e_destroy (e);
            tmp.deleteRecursively();
        }
    }

    std::cout << "\n=== screens ===" << std::endl;
    {
        const juce::Time when (2026, 9, 31, 18, 5);
        check (LibraryView::formatDay (when) == "2026-10-31" && LibraryView::formatDate (when).contains ("6:05 PM"),
               "the table's dates are days (" + LibraryView::formatDay (when) + "), the tooltips' keep the time");
        const auto real = findFirmware (argc, argv);
        const auto tmp = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("fm1c-screens-test");
        tmp.deleteRecursively();
        tmp.createDirectory();
        if (real.existsAsFile())
        {
            juce::MemoryBlock pkg;
            real.loadFileAsData (pkg);
            juce::Image early, late;
            const auto t0 = juce::Time::getMillisecondCounterHiRes();
            const auto why = ScreenCache::captureNow (pkg, early, late);
            const auto ms = juce::Time::getMillisecondCounterHiRes() - t0;
            auto lit = [] (const juce::Image& img)
            {
                int n = 0;
                for (int y = 0; y < img.getHeight(); y += 4)
                    for (int x = 0; x < img.getWidth(); x += 4)
                        n += img.getPixelAt (x, y).getBrightness() > 0.1f ? 1 : 0;
                return n;
            };
            check (why.isEmpty() && early.getWidth() == FM1E_LCD_W && late.getHeight() == FM1E_LCD_H && lit (late) > 20,
                   "a package's screens are captured with no engine, in " + juce::String (ms, 0) + " ms " + why);

            const auto digest = FirmwareLibrary::probe (real).digest;
            const auto junk = tmp.getChildFile ("junk.fwsc");
            junk.replaceWithText ("not a package");
            {
                ScreenCache cache (tmp.getChildFile ("Screens"));
                check (! cache.shotsOf (digest).has(), "none are kept to begin with");
                cache.capture (digest, real);
                check (cache.shotsOf (digest).capturing, "they are captured in the background");
                check (cache.waitForIdle (60000) && cache.shotsOf (digest).has() && cache.shotsOf (digest).late.isValid(),
                       "and come: " + cache.shotsOf (digest).error);
                cache.capture ("junk", junk);
                cache.waitForIdle (60000);
                check (! cache.shotsOf ("junk").has() && cache.shotsOf ("junk").error.isNotEmpty()
                           && tmp.getChildFile ("Screens/junk.failed").existsAsFile(),
                       "one that is no package has none, and why (" + cache.shotsOf ("junk").error + ")");

                const auto cardFile = tmp.getChildFile ("card.png");
                {
                    juce::FileOutputStream out (cardFile);
                    juce::PNGImageFormat().writeImageToStream (late, out);
                }
                const auto cardUrl = juce::URL (cardFile).toString (false);
                check (! cache.cardOf (cardUrl).isValid(), "a card is fetched in the background");
                cache.waitForIdle (30000);
                check (cache.cardOf (cardUrl).isValid() && tmp.getChildFile ("Screens/Cards/card.png").existsAsFile(),
                       "and kept");
            }
            {
                ScreenCache again (tmp.getChildFile ("Screens"));
                check (again.shotsOf (digest).has() && again.shotsOf ("junk").error.isNotEmpty(),
                       "what was captured, and what could not be, is kept for next time");
                again.capture ("fetched", [&pkg] (juce::MemoryBlock& out) { out = pkg; return juce::String(); });
                again.waitForIdle (60000);
                check (again.shotsOf ("fetched").has(), "a package fetched (one of the Cloud's) is captured too");
            }

            // the panel, beside the table
            FirmwareLibrary lib (tmp.getChildFile ("library.json"));
            const auto folder = tmp.getChildFile ("Firmwares");
            folder.createDirectory();
            real.copyFileTo (folder.getChildFile ("SHRUB.fwsc"));
            lib.setRoot (folder);
            lib.waitForScan (30000);
            for (int i = 0; i < 500 && lib.numItems() == 0; ++i)
            {
                lib.dispatchPendingMessages();
                juce::Thread::sleep (2);
            }
            const auto copied = folder.getChildFile ("SHRUB.fwsc");
            // `lib.items()` returns by value: keep the vector so any pointer/references stay valid.
            const auto items = lib.items();
            const FirmwareLibrary::Item* rowItem = nullptr;
            for (const auto& it : items)
                if (it.file == copied)
                {
                    rowItem = &it;
                    break;
                }
            check (rowItem != nullptr && rowItem->isPackage && rowItem->digest == digest,
                   "the scan finds the copied package and its digest matches the probe");
            ScreenCache cache (tmp.getChildFile ("Screens"));
            LibraryView::Engines engines;
            engines.count = [] { return 1; };
            engines.selected = [] { return 0; };
            engines.label = [] (int) { return juce::String ("Engine 1"); };
            engines.load = [] (int, const juce::File&) {};
            LibraryView view (lib, engines, nullptr, &cache);
            view.setSize (1200, 600);
            check (view.isInfoShown() && view.infoPanel().getWidth() == InfoPanel::kWidth, "the info panel shows at the right");
            int row = -1;
            for (int r = 0; r < view.numRows(); ++r)
                if (view.itemAt (r).file == copied)
                {
                    row = r;
                    break;
                }
            check (row >= 0, "the table lists the copied firmware");
            const auto& item = view.itemAt (row);
            const auto info = view.infoOf (item);
            // omni-0.4 (findFirmware's first choice) is known to be SHRUB 0.4 from its package;
            // another firmware is whatever the library makes of it.
            const bool omni = real.getFileName() == "omni-0.4.fwsc";
            const auto title = omni ? juce::String ("SHRUB") : item.name();
            const auto version = omni ? juce::String ("0.4") : item.version();
            check (info.title.upToFirstOccurrenceOf (FirmwareLibrary::kBaseMark, false, false) == title
                       && info.version == version && info.shotsKey == digest && info.package.existsAsFile()
                       && std::any_of (info.facts.begin(), info.facts.end(), [] (const auto& f) { return f.first == "Added" && f.second.length() == 10; }),
                   "with what the firmware is, its dates days, its screens by its digest");
            view.setSize (700, 600);
            check (! view.isInfoShown(), "a window too narrow for it has none");
            view.setSize (1200, 600);
            view.showInfo (false);
            check (! view.isInfoShown() && ! lib.isInfoShown(), "INFO hides it, and the library keeps that");
            view.showInfo (true);

            using Category = FirmwareLibrary::Category;
            view.showTiles (true);
            check (view.areTilesShown() && lib.areTilesShown() && view.numRows() == 1,
                   "the grid button shows the firmwares as tiles, and the library keeps that");
            lib.setCategory (copied, Category::synth);
            lib.dispatchPendingMessages();
            view.setFilters ({ Category::drums }, false, false);
            check (view.numRows() == 0, "a category filter leaves out the others");
            view.setFilters ({ Category::drums, Category::synth }, false, false);
            check (view.numRows() == 1, "and more than one lets in each");
            view.setFilters ({}, true, false);
            check (view.numRows() == 0, "Rated lets in only the rated");
            lib.setRating (copied, 3);
            lib.dispatchPendingMessages();
            check (view.numRows() == 1, "and one rated comes in at once");
            view.setFilters ({}, false, true);
            check (view.numRows() == 1, "New lets in one just added");
            view.setFilters ({}, false, false);
            view.showTiles (false);
            check (! lib.areTilesShown(), "and the table comes back");
        }
        tmp.deleteRecursively();
    }

    std::cout << "\n=== firmware preferences ===" << std::endl;
    {
        const juce::String name ("FM-1Ception smoke test");
        const int rev = prefs::revision().load();
        prefs::setSoftKnobRow (name, 132);
        check (prefs::softKnobRow (name) == 132 && prefs::fileFor (name).existsAsFile(), "a soft knob row is kept per firmware");
        check (prefs::revision().load() != rev, "and the views hear of it");
        prefs::setSoftKnobRow (name, -1);
        check (prefs::softKnobRow (name) == -1 && ! prefs::fileFor (name).existsAsFile(), "removing it leaves no file");
        check (prefs::softKnobRow ("some firmware never seen") == -1, "a firmware with none set has none");
    }

    const auto fw = findFirmware (argc, argv);
    std::cout << "\n=== firmware: " << fw.getFullPathName() << " ===" << std::endl;
    if (! fw.existsAsFile())
    {
        std::cout << "  (no firmware: skipped)" << std::endl;
    }
    else
    {
        std::cout << "  default clock " << fm1e_default_mhz() << " MHz, JIT "
                  << (fm1e_jit_available() ? "on" : "off") << std::endl;

        juce::MemoryBlock state;
        juce::String name;
        bool keepsUp = false;
        {
            FM1CeptionProcessor p;
            p.prepareToPlay (kSr, kBlock);
            const auto r = p.loadFileNow (0, fw);
            check (r.wasOk(), "loads (" + (r.wasOk() ? juce::String ("ok") : r.getErrorMessage()) + ")");
            name = p.engine (0)->firmwareName();
            check (name.isNotEmpty(), "named " + name);

            const auto s = render (p, 5.0, 3.0, 3.0);
            const auto st = statusOf (p, 0);
            check (st.booted && ! st.halted, "boots and keeps running");
            check (s.finite, "no NaN or infinity");
            check (s.peak > 1.0e-3f, "a note sounds (peak " + juce::String (s.peak, 4) + ")");
            std::cout << "  could run " << st.speed << "x real time, " << st.late << " frames late" << std::endl;
            keepsUp = st.speed >= 1.2f && st.late == 0;
            if (! keepsUp)
                std::cout << "  (this firmware is slower than real time on its own: real-time checks skipped)" << std::endl;

            p.getStateInformation (state);

            p.setMuted (0, true);
            check (render (p, 1.5, 0.1, 0.2).peak == 0.0f, "muted, it is silent");
        }
        {
            FM1CeptionProcessor q;
            q.prepareToPlay (kSr, kBlock);
            q.setStateInformation (state.getData(), (int) state.getSize());
            auto h = q.engine (0);
            check (h != nullptr && h->hasFirmware() && h->firmwareName() == name, "the firmware comes back with the project");
        }
        {
            // edits that live only in the machine's RAM: another preset, a knob turned
            FM1CeptionProcessor p;
            p.prepareToPlay (kSr, kBlock);
            p.loadFileNow (0, fw);
            render (p, 6.0);
            auto* e = p.engine (0)->get();
            std::vector<juce::uint16> booted (FM1E_LCD_W * FM1E_LCD_H);
            fm1e_view (e, booted.data(), nullptr, nullptr);
            fm1e_enc (e, 6, 2);
            fm1e_enc (e, 2, -9);
            render (p, 1.0);
            std::vector<juce::uint16> edited (booted.size()), back (booted.size()), plain (booted.size());
            fm1e_view (e, edited.data(), nullptr, nullptr);
            check (edited != booted && p.engine (0)->flash().getSize() == 0, "a preset and a knob changed, in RAM only");

            juce::MemoryBlock project;
            const auto t0 = juce::Time::getMillisecondCounterHiRes();
            p.getStateInformation (project);
            std::cout << "  the project: " << project.getSize() / 1024 << " KB, saved in "
                      << juce::String (juce::Time::getMillisecondCounterHiRes() - t0, 1) << " ms" << std::endl;

            FM1CeptionProcessor q;
            q.prepareToPlay (kSr, kBlock);
            q.setStateInformation (project.getData(), (int) project.getSize());
            int result = 1;
            char why[256] {};
            for (int t = 0; t < 100 && result == 1; ++t)
            {
                juce::Thread::sleep (20);
                result = fm1e_restore_result (q.engine (0)->get(), why, sizeof (why));
            }
            check (result == 0, "the machine comes back with the project" + (result < 0 ? ": " + juce::String::fromUTF8 (why) : juce::String()));
            // the two machines run on unsynchronised, so let the touched knob's highlight time out on
            // both, and leave out what moves by itself on the saved one (SHRUB's wave scopes, its
            // modulation dots), a few pixels around
            render (p, 3.0);
            render (q, 3.0);
            std::vector<bool> moving (edited.size());
            {
                std::vector<juce::uint16> first (edited.size()), now (edited.size());
                fm1e_view (e, first.data(), nullptr, nullptr);
                for (int t = 0; t < 20; ++t)
                {
                    render (p, 0.1);
                    fm1e_view (e, now.data(), nullptr, nullptr);
                    for (int y = 0; y < FM1E_LCD_H; ++y)
                        for (int x = 0; x < FM1E_LCD_W; ++x)
                            if (now[(size_t) (y * FM1E_LCD_W + x)] != first[(size_t) (y * FM1E_LCD_W + x)])
                                for (int dy = -3; dy <= 3; ++dy)
                                    for (int dx = -3; dx <= 3; ++dx)
                                        if (juce::isPositiveAndBelow (x + dx, FM1E_LCD_W) && juce::isPositiveAndBelow (y + dy, FM1E_LCD_H))
                                            moving[(size_t) ((y + dy) * FM1E_LCD_W + x + dx)] = true;
                }
            }
            auto still = [&moving] (const Fm1e* m, std::vector<juce::uint16>& px)
            {
                fm1e_view (m, px.data(), nullptr, nullptr);
                for (size_t i = 0; i < px.size(); ++i)
                    if (moving[i])
                        px[i] = 0;
            };
            still (e, edited);
            still (q.engine (0)->get(), back);
            check (back == edited, "where it was: the preset and the knob as edited, on the screen they were on");

            FM1CeptionProcessor r;
            r.prepareToPlay (kSr, kBlock);
            r.loadFileNow (0, fw);
            render (r, 10.0);
            still (r.engine (0)->get(), plain);
            check (plain != edited, "(which a boot from the flash alone is not)");

            // a preset is the same engine on its own, in a file
            const juce::TemporaryFile tmp (FM1CeptionProcessor::kPresetSuffix);
            const auto saved = p.savePreset (0, tmp.getFile());
            check (saved.wasOk(), "saved as a preset " + saved.getErrorMessage());
            FM1CeptionProcessor u;
            u.prepareToPlay (kSr, kBlock);
            const auto loaded = u.loadPreset (0, tmp.getFile());
            int presetResult = 1;
            for (int t = 0; t < 100 && presetResult == 1; ++t)
            {
                juce::Thread::sleep (20);
                presetResult = fm1e_restore_result (u.engine (0)->get(), why, sizeof (why));
            }
            check (loaded.wasOk() && presetResult == 0, "the preset brings the machine back into another engine");
            render (u, 3.0);
            still (e, edited);
            std::vector<juce::uint16> fromPreset (edited.size());
            still (u.engine (0)->get(), fromPreset);
            check (fromPreset == edited, "where it was, as with the project");
            const juce::TemporaryFile junk (FM1CeptionProcessor::kPresetSuffix);
            junk.getFile().replaceWithText ("not a preset");
            check (u.loadPreset (0, junk.getFile()).failed() && u.engine (0)->hasFirmware(),
                   "a file that is not a preset is refused, and the engine plays on");
        }
        {
            FM1CeptionProcessor p;
            p.prepareToPlay (kSr, kBlock);
            p.setNumEngines (4);
            bool ok = true;
            for (int i = 0; i < 4; ++i)
                ok = ok && p.loadFileNow (i, fw).wasOk();
            check (ok, "four engines load");

            const auto s = render (p, 5.0, 3.0, 3.0);
            check (s.finite && s.peak > 1.0e-3f, "four engines sound together (peak " + juce::String (s.peak, 4) + ")");
            juce::uint64 late = 0;
            for (int i = 0; i < 4; ++i)
            {
                const auto st = statusOf (p, i);
                late += st.late;
                std::cout << "  engine " << (i + 1) << ": " << st.speed << "x real time, " << st.late << " late" << std::endl;
            }
            if (keepsUp)
                check (late == 0, "none of them falls behind");
        }
        {
            FM1CeptionProcessor p;
            p.prepareToPlay (kSr, kBlock);
            p.setNumEngines (3);
            p.loadFileNow (0, fw);
            p.setClock (0, 160);
            p.masterParam (0).setValueNotifyingHost (p.masterParam (0).convertTo0to1 (0.5f));
            render (p, 1.0);
            p.duplicateToAll (0);
            for (int t = 0; t < 100 && ! (p.engine (2)->hasFirmware() && p.engine (1)->hasFirmware()); ++t)
                juce::Thread::sleep (100);
            juce::Thread::sleep (500);
            bool same = true;
            for (int i = 1; i < 3; ++i)
                same = same && p.engine (i)->firmwareName() == name && p.getClock (i) == 160
                       && std::abs (p.masterParam (i).convertFrom0to1 (p.masterParam (i).getValue()) - 0.5f) < 1.0e-4f;
            check (same, "duplicated to all: the firmware, clock and MASTER");
            render (p, 3.0);
            check (statusOf (p, 1).booted && ! statusOf (p, 2).halted, "and the copies run");
        }
        {
            FM1CeptionProcessor p;
            p.enableAllBuses();
            p.prepareToPlay (kSr, kBlock);
            p.setMidiMode (FM1CeptionProcessor::MidiMode::custom);
            p.setNumEngines (2);
            p.loadFileNow (0, fw);
            p.loadFileNow (1, fw);
            render (p, 3.0);
            check (p.getTotalNumOutputChannels() == 16, "eight stereo output pairs");

            auto pairPeak = [] (const std::vector<float>& pk, int pair)
            {
                return juce::jmax (pk[(size_t) pair * 2], pk[(size_t) pair * 2 + 1]);
            };
            auto pk = renderChannels (p, 2.5, 0.0);
            check (pairPeak (pk, 0) > 1.0e-3f && pairPeak (pk, 1) == 0.0f, "Stereo Mix: both engines in the main pair");

            p.setMultiOut (true);
            render (p, 2.0);
            pk = renderChannels (p, 2.5, 0.0);
            check (pairPeak (pk, 0) > 1.0e-3f && pairPeak (pk, 1) > 1.0e-3f && pairPeak (pk, 2) == 0.0f,
                   "Multi-Out: engine 2 in pair 2 (" + juce::String (pairPeak (pk, 1), 4) + ")");

            p.setMuted (0, true);
            render (p, 2.0);
            pk = renderChannels (p, 2.5, 0.1);
            check (pairPeak (pk, 0) == 0.0f && pairPeak (pk, 1) > 1.0e-3f, "muting engine 1 leaves engine 2");
            p.setMuted (0, false);
            p.setSoloed (0, true);
            render (p, 2.0);
            pk = renderChannels (p, 2.5, 0.1);
            check (pairPeak (pk, 0) > 1.0e-3f && pairPeak (pk, 1) == 0.0f, "soloing engine 1 silences engine 2");
        }
        {
            using Mode = FM1CeptionProcessor::MidiMode;
            FM1CeptionProcessor p;
            p.prepareToPlay (kSr, kBlock);
            p.setNumEngines (2);
            p.loadFileNow (0, fw);
            p.loadFileNow (1, fw);
            const auto idle = play (p, 0, 3.0);
            if (idle[0] > 1.0e-4f || idle[1] > 1.0e-4f)
            {
                std::cout << "  (this firmware makes sound with no note: routing checks skipped)" << std::endl;
            }
            else
            {
                auto heard = [] (const std::array<float, 8>& pk, int slot)
                {
                    return juce::String ("engine ") + juce::String (slot + 1) + " " + juce::String (pk[(size_t) slot], 4);
                };
                p.setMidiMode (Mode::selected);
                p.setSelected (1);
                auto pk = play (p, 7, 2.5);
                check (pk[1] > 1.0e-3f && pk[0] < 1.0e-4f,
                       "Selected: Ch 7 plays only the selected engine (" + heard (pk, 0) + ", " + heard (pk, 1) + ")");

                p.setMidiMode (Mode::multiChannel);
                play (p, 0, 2.0);
                pk = play (p, 1, 2.5);
                check (pk[0] > 1.0e-3f && pk[1] < 1.0e-4f, "MultiChannel: Ch 1 plays engine 1 (" + heard (pk, 1) + ")");
                play (p, 0, 2.0);
                pk = play (p, 2, 2.5);
                check (pk[1] > 1.0e-3f && pk[0] < 1.0e-4f, "MultiChannel: Ch 2 plays engine 2 (" + heard (pk, 0) + ")");
                play (p, 0, 2.0);
                pk = play (p, 3, 2.5);
                check (pk[0] < 1.0e-4f && pk[1] < 1.0e-4f, "MultiChannel: Ch 3 plays neither");
            }
        }
        {
            std::cout << "  AutoSample" << std::endl;
            FM1CeptionProcessor p;
            p.prepareToPlay (kSr, kBlock);
            check (p.loadFileNow (0, fw).wasOk(), "AutoSample: the firmware loads");
            render (p, 3.0);
            const auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getNonexistentChildFile ("fm1c-autosample", "");
            fm1c::AutoSampleSettings s;
            s.root = 36;
            s.top = 72;
            s.span = 12;
            s.hold = 5; // a quarter note
            s.tempo = 120.0;
            s.name = "Smoke";
            s.parent = dir;
            check (s.notes() == juce::Array<int> ({ 36, 48, 60, 72 }) && s.holdMs() == 500, "AutoSample: C1..C4 every octave, 500 ms");
            s.span = 7;
            check (s.notes().getLast() == 72 && s.notes().size() == 7, "AutoSample: Top is sampled even off the span");
            s.span = 12;
            const auto t0 = juce::Time::getMillisecondCounterHiRes();
            auto wait = [] (fm1c::AutoSampler& a)
            {
                using Stage = fm1c::AutoSampler::Stage;
                for (int i = 0; i < 1200; ++i)
                {
                    const auto st = a.status().stage;
                    if (st == Stage::done || st == Stage::failed || st == Stage::cancelled || st == Stage::listed)
                        break;
                    juce::Thread::sleep (100);
                }
                return a.status();
            };
            {
                fm1c::AutoSampler a (p.engine (0), s, p.engine (0)->firmwareName());
                const auto st = wait (a);
                check (st.stage == fm1c::AutoSampler::Stage::done && st.written == 1,
                       "AutoSample: four notes rendered and written (" + st.text + ", "
                           + juce::String ((juce::Time::getMillisecondCounterHiRes() - t0) / 1000.0, 1) + " s)");
                const auto sfz = dir.getChildFile ("Smoke/Smoke.sfz").loadFileAsString();
                juce::StringArray lines;
                lines.addLines (sfz);
                juce::StringArray regions;
                for (const auto& l : lines)
                    if (l.startsWith ("<region>"))
                        regions.add (l);
                check (regions.size() == 4 && regions[0].contains ("lokey=0 hikey=41") && regions[3].contains ("lokey=66 hikey=127")
                           && sfz.contains ("default_path=Smoke Samples/"),
                       "AutoSample: one line a region, zones centred, the ends to 0 and 127");
                juce::AudioFormatManager fm;
                fm.registerBasicFormats();
                float peak = 0.0f;
                bool rates = true;
                for (int n : { 36, 48, 60, 72 })
                {
                    const auto f = dir.getChildFile ("Smoke/Smoke Samples/Smoke " + fm1c::AutoSampleSettings::noteName (n) + ".flac");
                    std::unique_ptr<juce::AudioFormatReader> r (fm.createReaderFor (f));
                    if (r == nullptr)
                    {
                        rates = false;
                        continue;
                    }
                    rates &= (int) r->sampleRate == 44100 && r->bitsPerSample == 16 && r->lengthInSamples > 1000;
                    juce::Range<float> ranges[2];
                    r->readMaxLevels (0, r->lengthInSamples, ranges, (int) juce::jmin (2u, r->numChannels));
                    for (unsigned c = 0; c < juce::jmin (2u, r->numChannels); ++c)
                        peak = juce::jmax (peak, std::abs (ranges[c].getStart()), std::abs (ranges[c].getEnd()));
                }
                check (rates, "AutoSample: 16-bit FLAC at 44.1 kHz");
                check (std::abs (juce::Decibels::gainToDecibels (peak) + 1.0f) < 0.1f,
                       "AutoSample: normalised together to -1 dB (" + juce::String (juce::Decibels::gainToDecibels (peak), 2) + " dB)");
            }
            {
                auto c = s;
                c.hold = 0;
                fm1c::AutoSampler a (p.engine (0), c, p.engine (0)->firmwareName());
                juce::Thread::sleep (300);
                a.cancel();
                const auto st = wait (a);
                check (st.stage == fm1c::AutoSampler::Stage::cancelled || st.stage == fm1c::AutoSampler::Stage::failed,
                       "AutoSample: a run cancels");
            }
            check (render (p, 2.0, 0.5).peak > 1.0e-3f, "AutoSample: the engine plays on");
            dir.deleteRecursively();
        }
    }

    std::cout << std::endl
              << (failures == 0 ? "ALL CHECKS PASSED" : juce::String (failures) + " FAILURES").toStdString()
              << std::endl;
    return failures == 0 ? 0 : 1;
}
