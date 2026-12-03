#pragma once

#include <JuceHeader.h>
#include <functional>
#include <vector>
#include "fm1ception_device.h"

namespace fm1c
{
//==============================================================================
// MENU > Attached FM-1: probe USB-MIDI, flash a .fwsc (library or Bridge home package).
//==============================================================================
class DeviceView : public juce::Component, private juce::Timer
{
public:
    DeviceView();
    ~DeviceView() override;

    void paint (juce::Graphics&) override;
    void resized() override;

    /** One engine that is running a .fwsc we can flash. */
    struct EngineFirmware
    {
        int slot = -1;
        juce::String label;
        juce::File file;
    };

    /** Engines that currently have a firmware, and which engine is focused. */
    std::function<std::vector<EngineFirmware>()> queryFirmwares;
    std::function<int()> querySelected;
    /** The focused engine, when it is running Shrub. Null otherwise. */
    std::function<void*()> queryEngine;
    /** Focused engine's Fm1dGuestMode (NONE, OTHER, SHRUB). */
    std::function<int()> queryGuestMode;

    /** Queue this firmware for the next Flash to Device click (from the library). */
    void setPackage (juce::File f);

    /** No explicit file: the focused engine's .fwsc, else the first engine that has one. */
    void applyEngineDefault();

    /** Scan USB; optionally offer Restore Bridge when a guest firmware is running. */
    void openAndScan();

    std::function<void()> onClose;

private:
    void updateSummary();
    void appendLog (const juce::String& line);
    void setBusy (bool);
    void applyProbe (Fm1dProbe probe, bool ok);
    void installFinished (int success, juce::String message);
    void maybePromptRestoreBridge (const Fm1dProbe& probe);
    void discoverDefaultBridgePackage();
    std::vector<EngineFirmware> currentFirmwares() const;

    void probeClicked (bool offerRestoreBridge = false);
    void pickPackageClicked();
    void browsePackage();
    void pickBridgeClicked();
    void flashClicked();
    void restoreBridgeClicked();

    void stopMirror();
    void startMirror (const char* port);
    void stopShrub();
    void startShrub (const Fm1dProbe& probe, bool offerRestore);
    void applyShrubStatus (int connected, const juce::String& text);
    void timerCallback() override;
    void applyMirrorPixels (const std::vector<uint16_t>& px, uint32_t w, uint32_t h);

    static void progressCb (void* self, float p);
    static void statusCb (void* self, const char* text);
    static void doneCb (void* self, int success, const char* text);
    static void mirrorPixelsCb (void* self, const uint16_t* px, uint32_t w, uint32_t h);
    static void mirrorCaptionCb (void* self, const char* text);
    static void mirrorPresetCb (void* self, const char* text);
    static void shrubStatusCb (void* self, int connected, const char* text);

    juce::LookAndFeel_V4 lnf;
    juce::Label title { {}, "Attached FM-1" };
    juce::Label identity { {}, "Not scanned" };
    juce::Label port { {}, "" };
    juce::Label mirrorCaption { {}, "" };
    juce::Image mirrorImage;
    juce::Label packageLabel { {}, "Package" };
    juce::Label summary;
    juce::TextEditor log;
    double progress = 0.0;
    juce::ProgressBar bar { progress };
    juce::TextButton probeBtn { "Scan USB" };
    juce::TextButton pickBtn { "Choose..." };
    juce::TextButton pickBridgeBtn { "Bridge package..." };
    juce::TextButton flashBtn { "Flash to device" };
    juce::TextButton restoreBtn { "Restore Bridge" };
    juce::File package;
    int packageSlot = -1;
    juce::File bridgePackage;
    bool working = false;
    bool offerRestoreAfterProbe = false;
    juce::String mirrorPort;
    juce::Rectangle<int> mirrorRect;
    bool shrubUp = false;
    bool shrubAnnounced = false;
    bool shrubOfferRestore = false;
    int lastGuestMode = -1;
    Fm1dProbe shrubProbe {};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DeviceView)
};

class DeviceWindow : public juce::DocumentWindow
{
public:
    DeviceWindow();
    void closeButtonPressed() override;
    DeviceView& view() { return *static_cast<DeviceView*> (getContentComponent()); }

    std::function<void()> onClose;

private:
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DeviceWindow)
};
} // namespace fm1c