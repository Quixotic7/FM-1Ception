#pragma once

#include <JuceHeader.h>
#include "EngineHandle.h"
#include <atomic>

namespace fm1c
{
//==============================================================================
// Capture WT, from the engine menu. C2, C3 and C4 are played into a copy of the
// machine; YIN picks the note whose cycle is the fundamental, and the left
// channel becomes 256 frames of 2048 samples. The run starts as the window
// opens. Done, it asks where to put the wavetable (a 32-bit float WAV, the
// captured note as its root, which Serum reads as 2048-sample frames).
//==============================================================================
class WtCapture : private juce::Thread
{
public:
    struct Status
    {
        bool done = false, failed = false;
        double progress = 0.0;
        juce::String text;
        Fm1eWtInfo info {};
    };

    WtCapture (std::shared_ptr<EngineHandle>, int channel);
    ~WtCapture() override;

    Status status() const;
    /** The table, once status().done and not failed: FM1E_WT_FRAMES * FM1E_WT_CYCLE floats. */
    const float* samples() const { return table.get(); }
    void cancel();

private:
    void run() override;

    std::shared_ptr<EngineHandle> engine;
    const int channel;
    std::atomic<bool> stop { false };
    std::atomic<juce::uint32> permille { 0 }, shownNote { 0 };
    juce::HeapBlock<float> table;
    mutable juce::CriticalSection lock;
    Status state;

    JUCE_DECLARE_NON_COPYABLE (WtCapture)
};

class WtCaptureView : public juce::Component, private juce::Timer
{
public:
    WtCaptureView (std::shared_ptr<EngineHandle>, juce::String firmwareName, int channel);
    ~WtCaptureView() override;

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    void timerCallback() override;
    void save();

    juce::LookAndFeel_V4 lnf;
    std::shared_ptr<EngineHandle> engine;
    const juce::String firmware;
    std::unique_ptr<WtCapture> job;
    juce::Label status;
    double progress = 0.0;
    juce::ProgressBar bar { progress };
    juce::TextButton cancelButton { "Cancel" }, revealButton { "Show in Finder" };
    std::unique_ptr<juce::FileChooser> chooser;
    juce::File saved;
    bool asked = false;

    JUCE_DECLARE_NON_COPYABLE (WtCaptureView)
};

class WtCaptureWindow : public juce::DocumentWindow
{
public:
    WtCaptureWindow (std::shared_ptr<EngineHandle>, const juce::String& firmwareName, int channel, const juce::String& title);
    void closeButtonPressed() override;
    std::function<void()> onClose;

private:
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (WtCaptureWindow)
};
} // namespace fm1c
