#include "DeviceWindow.h"
#include "Theme.h"
#include <thread>

namespace fm1c
{
namespace
{
juce::File devicePrefsFile()
{
    auto base = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory);
   #if JUCE_MAC
    base = base.getChildFile ("Application Support");
   #endif
    return base.getChildFile ("Xfer Records").getChildFile ("FM-1Ception").getChildFile ("device.json");
}

juce::var readDevicePrefs()
{
    const auto f = devicePrefsFile();
    return f.existsAsFile() ? juce::JSON::parse (f) : juce::var();
}

void writeDevicePrefs (const juce::var& v)
{
    const auto f = devicePrefsFile();
    f.getParentDirectory().createDirectory();
    f.replaceWithText (juce::JSON::toString (v));
}

juce::String readBridgePath()
{
    return readDevicePrefs().getProperty ("bridgePackage", {}).toString();
}

void saveBridgePath (const juce::File& file)
{
    auto v = readDevicePrefs();
    auto* obj = v.getDynamicObject();
    if (obj == nullptr)
    {
        juce::DynamicObject::Ptr root (new juce::DynamicObject());
        v = juce::var (root.get());
        obj = root.get();
    }
    obj->setProperty ("bridgePackage", file.getFullPathName());
    writeDevicePrefs (v);
}

bool readOfferRestoreOnGuest()
{
    const auto v = readDevicePrefs().getProperty ("offerRestoreOnGuest", true);
    return v.isBool() ? (bool) v : true;
}
} // namespace

DeviceView::DeviceView()
{
    setOpaque (true);
    lnf.setColour (juce::Label::textColourId, theme::silk);
    lnf.setColour (juce::TextEditor::backgroundColourId, theme::tray);
    lnf.setColour (juce::TextEditor::textColourId, theme::silk);
    lnf.setColour (juce::TextEditor::outlineColourId, theme::bodyBot);
    lnf.setColour (juce::TextButton::buttonColourId, theme::btnTop);
    lnf.setColour (juce::TextButton::textColourOffId, theme::silk);
    setLookAndFeel (&lnf);

    title.setFont (theme::font (14.0f, true));
    title.setColour (juce::Label::textColourId, theme::amber);
    addAndMakeVisible (title);
    addAndMakeVisible (identity);
    addAndMakeVisible (port);
    mirrorCaption.setFont (theme::font (12.0f, false));
    addAndMakeVisible (mirrorCaption);
    addAndMakeVisible (packageLabel);
    addAndMakeVisible (summary);
    log.setMultiLine (true);
    log.setReadOnly (true);
    log.setScrollbarsShown (true);
    addAndMakeVisible (log);
    addAndMakeVisible (bar);

    probeBtn.onClick = [this] { probeClicked (false); };
    pickBtn.onClick = [this] { pickPackageClicked(); };
    pickBridgeBtn.onClick = [this] { pickBridgeClicked(); };
    flashBtn.onClick = [this] { flashClicked(); };
    restoreBtn.onClick = [this] { restoreBridgeClicked(); };
    addAndMakeVisible (probeBtn);
    addAndMakeVisible (pickBtn);
    addAndMakeVisible (pickBridgeBtn);
    addAndMakeVisible (flashBtn);
    addAndMakeVisible (restoreBtn);

    const auto bridge = readBridgePath();
    if (bridge.isNotEmpty())
        bridgePackage = juce::File (bridge);
    discoverDefaultBridgePackage();
    updateSummary();
    appendLog ("USB-MIDI flash (M-UPGRADE). Keep USB connected through step 2.");
    appendLog ("Hands off knobs and buttons until the LCD leaves UPDATING (Bridge ignores panel MIDI).");
    appendLog ("Shrub.audio only OTAs stock M-VAVE or Shrub. Bridge (FM-1_902) needs this app, or M-Flasher.");
    appendLog ("If step 1 dies immediately: M-Flasher the latest FM-1CeptionBridge_DEV.fwsc once, power-cycle, flash again.");
    if (const char* bid = fm1d_engine_build_id())
        appendLog (juce::String ("Engine: ") + juce::String (bid));
}

DeviceView::~DeviceView()
{
    stopShrub();
    stopMirror();
    setLookAndFeel (nullptr);
}

void DeviceView::paint (juce::Graphics& g)
{
    g.fillAll (theme::room);
    if (mirrorImage.isValid() && ! mirrorRect.isEmpty())
    {
        g.setColour (theme::bodyBot);
        g.fillRect (mirrorRect.expanded (1));
        g.drawImage (mirrorImage, mirrorRect.toFloat(), juce::RectanglePlacement::stretchToFit);
    }
}

void DeviceView::resized()
{
    auto r = getLocalBounds().reduced (12);
    title.setBounds (r.removeFromTop (24));
    r.removeFromTop (6);
    identity.setBounds (r.removeFromTop (20));
    port.setBounds (r.removeFromTop (18));
  mirrorCaption.setBounds (r.removeFromTop (18));
    r.removeFromTop (6);
    const int side = mirrorImage.isValid() ? juce::jmin (r.getWidth(), 248) : 0;
    mirrorRect = side > 0 ? r.removeFromTop (side).withWidth (side) : juce::Rectangle<int>();
    if (side > 0)
        r.removeFromTop (6);

    auto row = r.removeFromTop (28);
    probeBtn.setBounds (row.removeFromLeft (100));
    row.removeFromLeft (8);
    flashBtn.setBounds (row.removeFromLeft (140));
    row.removeFromLeft (8);
    restoreBtn.setBounds (row.removeFromLeft (130));

    r.removeFromTop (10);
    packageLabel.setBounds (r.removeFromTop (18));
    summary.setBounds (r.removeFromTop (20));
    auto picks = r.removeFromTop (28);
    pickBridgeBtn.setBounds (picks.removeFromRight (160));
    picks.removeFromRight (8);
    pickBtn.setBounds (picks);

    r.removeFromTop (8);
    bar.setBounds (r.removeFromTop (18));
    r.removeFromTop (8);
    log.setBounds (r);
}

std::vector<DeviceView::EngineFirmware> DeviceView::currentFirmwares() const
{
    return queryFirmwares ? queryFirmwares() : std::vector<EngineFirmware> {};
}

void DeviceView::setPackage (juce::File f)
{
    package = std::move (f);
    packageSlot = -1;
    const int selected = querySelected ? querySelected() : -1;
    const auto list = currentFirmwares();
    for (const auto& e : list)
        if (e.file == package && e.slot == selected)
            packageSlot = e.slot;
    if (packageSlot < 0)
        for (const auto& e : list)
            if (e.file == package)
            {
                packageSlot = e.slot;
                break;
            }
    updateSummary();
}

void DeviceView::applyEngineDefault()
{
    const auto list = currentFirmwares();
    const int selected = querySelected ? querySelected() : -1;
    juce::File chosen;
    auto take = [&] (int slot)
    {
        for (const auto& e : list)
            if (e.slot == slot && e.file.existsAsFile())
            {
                chosen = e.file;
                return true;
            }
        return false;
    };
    if (! take (selected))
        for (const auto& e : list)
            if (e.file.existsAsFile())
            {
                chosen = e.file;
                break;
            }
    if (chosen.existsAsFile())
        setPackage (std::move (chosen));
    else
    {
        package = juce::File();
        packageSlot = -1;
        updateSummary();
    }
}

void DeviceView::updateSummary()
{
    packageLabel.setText ("Package", juce::dontSendNotification);
    juce::String from;
    for (const auto& e : currentFirmwares())
        if (e.slot == packageSlot && e.file == package)
            from = e.label;
    if (package == juce::File())
    {
        summary.setText ("(none chosen)", juce::dontSendNotification);
        pickBtn.setButtonText ("Choose...");
        pickBtn.setTooltip ({});
    }
    else
    {
        summary.setText (from.isNotEmpty() ? from : package.getFileName(), juce::dontSendNotification);
        pickBtn.setButtonText (package.getFileName());
        pickBtn.setTooltip (package.getFullPathName());
    }
    flashBtn.setEnabled (! working && package.existsAsFile());
    restoreBtn.setEnabled (! working && bridgePackage.existsAsFile());
}

void DeviceView::appendLog (const juce::String& line)
{
    log.moveCaretToEnd();
    log.insertTextAtCaret (line + "\n");
}

void DeviceView::setBusy (bool on)
{
    working = on;
    probeBtn.setEnabled (! on);
    pickBtn.setEnabled (! on);
    pickBridgeBtn.setEnabled (! on);
    flashBtn.setEnabled (! on && package.existsAsFile());
    restoreBtn.setEnabled (! on && bridgePackage.existsAsFile());
    if (! on)
        progress = 0.0;
}

void DeviceView::applyProbe (Fm1dProbe probe, bool ok)
{
    const bool offerRestore = offerRestoreAfterProbe;
    setBusy (false);
    offerRestoreAfterProbe = false;
    if (ok && probe.found)
    {
        identity.setText ("Identity: " + juce::String (probe.identity), juce::dontSendNotification);
        port.setText ("Port: " + juce::String (probe.port), juce::dontSendNotification);
        mirrorPort = juce::String (probe.port);
        if (probe.loader)
        {
            stopShrub();
            stopMirror();
            shrubProbe = {};
            lastGuestMode = -1;
            appendLog ("Mode: update loader — finish or power-cycle before another flash.");
        }
        else if (probe.bridge)
        {
            stopShrub();
            stopMirror();
            shrubProbe = {};
            lastGuestMode = -1;
            const int mode = queryGuestMode ? queryGuestMode() : FM1D_GUEST_OTHER;
            fm1d_screen_guest_mode (mode);
            appendLog ("Mode: FM-1CeptionBridge — sending the selected engine's screen");
            fm1d_screen_bind (probe.port, 1);
        }
        else
        {
            // One picture. SHRUB in the engine, on a SHRUB unit: the unit draws itself and keeps SEQ.
            // Any other firmware: the engine's screen only, and SHRUB does not draw.
            const int mode = queryGuestMode ? queryGuestMode()
                                            : (queryEngine && queryEngine() != nullptr ? FM1D_GUEST_SHRUB : FM1D_GUEST_OTHER);
            shrubProbe = probe;
            lastGuestMode = mode;
            if (mode == FM1D_GUEST_OTHER)
            {
                stopShrub();
                stopMirror();
                fm1d_screen_guest_mode (FM1D_GUEST_OTHER);
                appendLog ("Mode: panel — this firmware is not SHRUB, so SHRUB is not drawn");
                fm1d_screen_bind (probe.port, 0);
                startTimerHz (4);
            }
            else if (mode == FM1D_GUEST_SHRUB)
            {
                stopMirror();
                fm1d_screen_guest_mode (FM1D_GUEST_SHRUB);
                fm1d_screen_abort (probe.port);
                appendLog ("Mode: SHRUB on the unit — its own screen, not the remote one");
                startShrub (probe, offerRestore);
            }
            else
            {
                stopShrub();
                stopMirror();
                fm1d_screen_guest_mode (FM1D_GUEST_NONE);
                fm1d_screen_abort (probe.port);
                appendLog ("Mode: idle — load a firmware in the selected engine");
                startTimerHz (4);
            }
        }
    }
    else
    {
        identity.setText ("Not found", juce::dontSendNotification);
        port.setText (juce::String(), juce::dontSendNotification);
        stopShrub();
        stopMirror();
        shrubProbe = {};
        lastGuestMode = -1;
        appendLog (probe.error[0] ? juce::String (probe.error) : juce::String ("Scan failed."));
    }
}

void DeviceView::stopShrub()
{
    shrubUp = false;
    shrubAnnounced = false;
    stopTimer();
    fm1d_shrub_set_engine (nullptr);
    fm1d_shrub_stop();
}

void DeviceView::startShrub (const Fm1dProbe& probe, bool offerRestore)
{
    stopMirror();
    shrubProbe = probe;
    shrubOfferRestore = offerRestore;
    shrubAnnounced = false;
    shrubUp = true;
    if (queryEngine)
        fm1d_shrub_set_engine (queryEngine());
    startTimerHz (4);
    if (! fm1d_shrub_start (probe.port, probe.identity, this, &DeviceView::shrubStatusCb))
    {
        shrubUp = false;
        stopTimer();
        appendLog ("Could not open the FM-1 for Shrub's editor link.");
        startMirror (probe.port);
        if (shrubOfferRestore)
            maybePromptRestoreBridge (probe);
    }
}

void DeviceView::applyShrubStatus (int connected, const juce::String& text)
{
    if (! shrubUp)
        return;
    if (connected == 0)
    {
        shrubUp = false;
        stopTimer();
        fm1d_shrub_set_engine (nullptr);
        appendLog (text);
        startMirror (shrubProbe.port);
        if (shrubOfferRestore)
            maybePromptRestoreBridge (shrubProbe);
        return;
    }
    mirrorCaption.setText (text, juce::dontSendNotification);
    if (! shrubAnnounced)
    {
        shrubAnnounced = true;
        appendLog (text);
    }
}

void DeviceView::timerCallback()
{
    if (working || fm1d_busy() || ! shrubProbe.found || shrubProbe.bridge || shrubProbe.loader)
        return;
    if (shrubUp && queryEngine)
        fm1d_shrub_set_engine (queryEngine());
    const int mode = queryGuestMode ? queryGuestMode()
                                    : (queryEngine && queryEngine() != nullptr ? FM1D_GUEST_SHRUB : FM1D_GUEST_OTHER);
    if (mode == lastGuestMode)
        return;
    lastGuestMode = mode;
    if (mode == FM1D_GUEST_OTHER)
    {
        shrubUp = false;
        shrubAnnounced = false;
        fm1d_shrub_set_engine (nullptr);
        fm1d_shrub_stop();
        stopMirror();
        fm1d_screen_guest_mode (FM1D_GUEST_OTHER);
        appendLog ("The engine is no longer SHRUB — the unit is a panel, and SHRUB is not drawn");
        fm1d_screen_bind (shrubProbe.port, 0);
    }
    else if (mode == FM1D_GUEST_SHRUB)
    {
        stopMirror();
        fm1d_screen_guest_mode (FM1D_GUEST_SHRUB);
        fm1d_screen_abort (shrubProbe.port);
        appendLog ("The engine is SHRUB — back to the unit's own screen");
        startShrub (shrubProbe, false);
    }
    else
    {
        shrubUp = false;
        shrubAnnounced = false;
        fm1d_shrub_set_engine (nullptr);
        fm1d_shrub_stop();
        stopMirror();
        fm1d_screen_guest_mode (FM1D_GUEST_NONE);
        fm1d_screen_abort (shrubProbe.port);
        appendLog ("No firmware in the selected engine — unit released");
    }
}

void DeviceView::shrubStatusCb (void* self, int connected, const char* text)
{
    if (self == nullptr)
        return;
    const juce::String line (text != nullptr ? text : "");
    juce::Component::SafePointer<DeviceView> safe (static_cast<DeviceView*> (self));
    juce::MessageManager::callAsync ([safe, connected, line]
    {
        if (safe != nullptr)
            safe->applyShrubStatus (connected, line);
    });
}

void DeviceView::stopMirror()
{
    fm1d_mirror_stop();
    mirrorPort.clear();
    mirrorImage = juce::Image();
    mirrorCaption.setText (juce::String(), juce::dontSendNotification);
    resized();
    repaint();
}

void DeviceView::startMirror (const char* port)
{
    if (port == nullptr || port[0] == '\0' || working || fm1d_busy())
        return;
    mirrorImage = juce::Image (juce::Image::ARGB, FM1D_LCD, FM1D_LCD, true);
    mirrorCaption.setText ("Big Screen + screen reader…", juce::dontSendNotification);
    resized();
    if (! fm1d_mirror_start (port, this, &DeviceView::mirrorPixelsCb, &DeviceView::mirrorCaptionCb, &DeviceView::mirrorPresetCb))
    {
        appendLog ("Live mirror could not open MIDI (close other apps using this port).");
        mirrorImage = juce::Image();
    }
}

void DeviceView::applyMirrorPixels (const std::vector<uint16_t>& px, uint32_t w, uint32_t h)
{
    if (w == 0 || h == 0 || px.size() < w * h)
        return;
    if (! mirrorImage.isValid() || (uint32_t) mirrorImage.getWidth() != w || (uint32_t) mirrorImage.getHeight() != h)
        mirrorImage = juce::Image (juce::Image::ARGB, (int) w, (int) h, true);
    juce::Image::BitmapData data (mirrorImage, juce::Image::BitmapData::writeOnly);
    for (uint32_t y = 0; y < h; ++y)
    {
        for (uint32_t x = 0; x < w; ++x)
        {
            const uint16_t v = px[y * w + x];
            const uint8_t r = (uint8_t) (((v >> 11) & 0x1f) * 255 / 31);
            const uint8_t g = (uint8_t) (((v >> 5) & 0x3f) * 255 / 63);
            const uint8_t b = (uint8_t) ((v & 0x1f) * 255 / 31);
            data.setPixelColour ((int) x, (int) y, juce::Colour (r, g, b));
        }
    }
    repaint();
}

void DeviceView::mirrorPixelsCb (void* self, const uint16_t* px, uint32_t w, uint32_t h)
{
    if (self == nullptr || px == nullptr)
        return;
    const size_t n = (size_t) w * (size_t) h;
    std::vector<uint16_t> copy (px, px + n);
    juce::Component::SafePointer<DeviceView> safe (static_cast<DeviceView*> (self));
    juce::MessageManager::callAsync ([safe, copy = std::move (copy), w, h]() mutable
    {
        if (safe != nullptr)
            safe->applyMirrorPixels (copy, w, h);
    });
}

void DeviceView::mirrorCaptionCb (void* self, const char* text)
{
    if (self == nullptr || text == nullptr)
        return;
    juce::Component::SafePointer<DeviceView> safe (static_cast<DeviceView*> (self));
    juce::MessageManager::callAsync ([safe, msg = juce::String (text)]
    {
        if (safe != nullptr)
            safe->mirrorCaption.setText (msg, juce::dontSendNotification);
    });
}

void DeviceView::mirrorPresetCb (void* self, const char* text)
{
    mirrorCaptionCb (self, text);
}

void DeviceView::discoverDefaultBridgePackage()
{
    if (bridgePackage.existsAsFile())
        return;
    const juce::String names[] {
        "FM-1CeptionBridge_DEV.fwsc",
        "FM-1CeptionBridge.fwsc",
        "FM-1CeptionBridge_MUPGRADE.fwsc",
    };
    juce::Array<juce::File> roots;
    roots.add (juce::File::getSpecialLocation (juce::File::currentApplicationFile).getParentDirectory());
    roots.add (juce::File::getSpecialLocation (juce::File::currentApplicationFile)
                   .getParentDirectory().getParentDirectory().getChildFile ("Installers"));
    const auto repo = juce::File (__FILE__).getParentDirectory()
                          .getParentDirectory().getParentDirectory()
                          .getChildFile ("fm1-bridge");
    roots.add (repo);
    roots.add (repo.getChildFile ("dist"));
    for (const auto& root : roots)
    {
        if (! root.isDirectory())
            continue;
        for (const auto& name : names)
        {
            const auto f = root.getChildFile (name);
            if (f.existsAsFile())
            {
                bridgePackage = f;
                saveBridgePath (bridgePackage);
                return;
            }
        }
        auto matches = root.findChildFiles (juce::File::findFiles, false, "*Bridge*.fwsc");
        if (! matches.isEmpty())
        {
            bridgePackage = matches.getFirst();
            saveBridgePath (bridgePackage);
            return;
        }
    }
}

void DeviceView::maybePromptRestoreBridge (const Fm1dProbe& probe)
{
    if (probe.found == 0 || probe.bridge != 0 || probe.loader != 0 || ! readOfferRestoreOnGuest())
        return;
    if (! bridgePackage.existsAsFile())
        return;

    juce::Component::SafePointer<DeviceView> safe (this);
    const auto id = juce::String (probe.identity);
    juce::AlertWindow::showAsync (juce::MessageBoxOptions::makeOptionsOkCancel (juce::MessageBoxIconType::QuestionIcon,
                                                                                "Restore FM-1CeptionBridge?",
                                                                                "This FM-1 is running " + id + ".\n\nRestore the Bridge home firmware now?",
                                                                                "Restore", "Not now", this),
                                  juce::ModalCallbackFunction::create ([safe] (int r)
                                  {
                                      if (safe != nullptr && r == 1)
                                          safe->restoreBridgeClicked();
                                  }));
}

void DeviceView::openAndScan()
{
    discoverDefaultBridgePackage();
    updateSummary();
    offerRestoreAfterProbe = true;
    probeClicked (true);
}

void DeviceView::probeClicked (bool offerRestoreBridge)
{
    if (working || fm1d_busy())
        return;
    stopShrub();
    stopMirror();
    shrubProbe = {};
    lastGuestMode = -1;
    juce::Thread::sleep (200);
    offerRestoreAfterProbe = offerRestoreBridge;
    setBusy (true);
    appendLog ("Scanning USB-MIDI...");
    juce::Component::SafePointer<DeviceView> safe (this);
    std::thread ([safe]
    {
        Fm1dProbe probe {};
        const bool ok = fm1d_probe (&probe);
        juce::MessageManager::callAsync ([safe, probe, ok]
        {
            if (safe)
                safe->applyProbe (probe, ok);
        });
    }).detach();
}

void DeviceView::pickPackageClicked()
{
    juce::PopupMenu menu;
    juce::Component::SafePointer<DeviceView> safe (this);
    for (const auto& e : currentFirmwares())
    {
        if (! e.file.existsAsFile())
            continue;
        const bool on = e.slot == packageSlot && e.file == package;
        menu.addItem (e.label, true, on, [safe, f = e.file, slot = e.slot]
        {
            if (safe == nullptr)
                return;
            safe->packageSlot = slot;
            safe->package = f;
            safe->updateSummary();
        });
    }
    if (menu.getNumItems() == 0)
    {
        browsePackage();
        return;
    }
    menu.addSeparator();
    menu.addItem ("Choose...", [safe]
    {
        if (safe != nullptr)
            safe->browsePackage();
    });
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&pickBtn));
}

void DeviceView::browsePackage()
{
    auto chooser = std::make_shared<juce::FileChooser> ("Firmware package", package != juce::File() ? package : juce::File(),
                                                        "*.fwsc");
    chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                          [this, chooser] (const juce::FileChooser& c)
                          {
                              if (c.getResults().isEmpty())
                                  return;
                              packageSlot = -1;
                              setPackage (c.getResult());
                          });
}

void DeviceView::pickBridgeClicked()
{
    auto chooser = std::make_shared<juce::FileChooser> ("FM-1CeptionBridge package", bridgePackage != juce::File() ? bridgePackage : juce::File(),
                                                        "*.fwsc");
    chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                          [this, chooser] (const juce::FileChooser& c)
                          {
                              if (c.getResults().isEmpty())
                                  return;
                              bridgePackage = c.getResult();
                              saveBridgePath (bridgePackage);
                              updateSummary();
                              appendLog ("Bridge package: " + bridgePackage.getFileName());
                          });
}

void DeviceView::flashClicked()
{
    if (! package.existsAsFile() || working || fm1d_busy())
        return;
    stopShrub();
    stopMirror();
    shrubProbe = {};
    lastGuestMode = -1;
    setBusy (true);
    progress = 0.0;
    appendLog ("Flashing " + package.getFileName() + "...");
    const auto path = package.getFullPathName();
    fm1d_install (path.toRawUTF8(), 0, 1, &DeviceView::progressCb, &DeviceView::statusCb, &DeviceView::doneCb, this);
}

void DeviceView::restoreBridgeClicked()
{
    if (! bridgePackage.existsAsFile() || working || fm1d_busy())
        return;
    stopShrub();
    stopMirror();
    shrubProbe = {};
    lastGuestMode = -1;
    setBusy (true);
    progress = 0.0;
    appendLog ("Restoring Bridge...");
    const auto path = bridgePackage.getFullPathName();
    fm1d_install (path.toRawUTF8(), 1, 1, &DeviceView::progressCb, &DeviceView::statusCb, &DeviceView::doneCb, this);
}

void DeviceView::progressCb (void* self, float p)
{
    juce::MessageManager::callAsync ([self, p]
    {
        if (auto* v = static_cast<DeviceView*> (self))
            v->progress = (double) juce::jlimit (0.0f, 1.0f, p);
    });
}

void DeviceView::statusCb (void* self, const char* text)
{
    if (text == nullptr)
        return;
    juce::MessageManager::callAsync ([self, msg = juce::String (text)]
    {
        if (auto* v = static_cast<DeviceView*> (self))
            v->appendLog (msg);
    });
}

void DeviceView::doneCb (void* self, int success, const char* text)
{
    juce::MessageManager::callAsync ([self, success, msg = juce::String (text != nullptr ? text : "")]
    {
        if (auto* v = static_cast<DeviceView*> (self))
            v->installFinished (success, msg);
    });
}

void DeviceView::installFinished (int success, juce::String message)
{
    setBusy (false);
    progress = success ? 1.0 : 0.0;
    appendLog (message);
    if (success)
        probeClicked();
    else if (message.containsIgnoreCase ("step 1") || message.containsIgnoreCase ("timeout") || message.containsIgnoreCase ("request"))
        appendLog ("Installer tip: M-Flasher can flash the same .fwsc file (Bridge: fm1-bridge/dist/FM-1CeptionBridge_DEV.fwsc).");
}

DeviceWindow::DeviceWindow()
    : DocumentWindow ("Attached FM-1", theme::header, DocumentWindow::closeButton)
{
    setUsingNativeTitleBar (true);
    setResizable (true, true);
    setResizeLimits (520, 520, 900, 900);
    setContentOwned (new DeviceView(), true);
    centreWithSize (560, 420);
}

void DeviceWindow::closeButtonPressed()
{
    setVisible (false);
    if (auto cb = onClose)
        cb();
}
} // namespace fm1c