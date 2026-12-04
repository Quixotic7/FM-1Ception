#pragma once

#include <JuceHeader.h>
#include "FirmwarePrefs.h"
#include "fm1ception_engine.h"

//==============================================================================
// The shared folder Fantasy CFWs (.rfm1s that ask for it, ElastiCat's samples)
// read and write: RemoteFM1/'s audio, code/<id> and data/<id>. The default is
// where FM1VST keeps it, so both desktop hosts see the same samples:
//
//   macOS    ~/Music/RemoteFM1          Windows  Documents\RemoteFM1
//
// The user's choice (MENU > RemoteFM1 > Fantasy CFW Folder) is kept for the whole app, in
//
//   macOS    ~/Library/Application Support/Xfer Records/FM-1Ception/RFM1.json
//   Windows  %APPDATA%\Xfer Records\FM-1Ception\RFM1.json
//
// and given to the engine (fm1e_set_rfm1_folder) for every engine in the process.
//==============================================================================
namespace fm1c::rfm1
{
inline juce::File settingsFile()
{
    return prefs::folder().getParentDirectory().getChildFile ("RFM1.json");
}

/** The folder the user chose; none: the default. */
inline juce::File chosenFolder()
{
    const auto v = juce::JSON::parse (settingsFile());
    const auto path = v.getProperty ("folder", {}).toString();
    return juce::File::isAbsolutePath (path) ? juce::File (path) : juce::File();
}

/** The folder Fantasy CFWs use now. */
inline juce::File folder()
{
    std::string path (fm1e_rfm1_folder (nullptr, 0), '\0');
    fm1e_rfm1_folder ((uint8_t*) path.data(), path.size());
    return juce::File (juce::String::fromUTF8 (path.data(), (int) path.size()));
}

/** Gives the engine the user's choice (once a process is enough; again after a change). */
inline void apply()
{
    const auto f = chosenFolder();
    fm1e_set_rfm1_folder (f == juce::File() ? nullptr : f.getFullPathName().toRawUTF8());
}

/** `f` from now on; none: back to the default. */
inline void choose (const juce::File& f)
{
    auto* o = new juce::DynamicObject();
    if (f != juce::File())
        o->setProperty ("folder", f.getFullPathName());
    if (settingsFile().getParentDirectory().createDirectory())
        settingsFile().replaceWithText (juce::JSON::toString (juce::var (o)));
    apply();
}
} // namespace fm1c::rfm1
