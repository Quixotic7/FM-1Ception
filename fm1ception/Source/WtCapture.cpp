#include "WtCapture.h"
#include "AutoSampler.h"
#include "Theme.h"

namespace fm1c
{
namespace
{
juce::File tablesFolder()
{
   #if JUCE_MAC
    const juce::File presets ("/Library/Audio/Presets/Xfer Records/Serum 2 Presets");
   #else
    const auto presets = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory)
                             .getChildFile ("Xfer").getChildFile ("Serum 2 Presets");
   #endif
    return presets.getChildFile ("Tables").getChildFile ("FM-1");
}

juce::String safeName (const juce::String& s)
{
    juce::String out;
    for (auto c : s.trim())
        out += juce::CharacterFunctions::isLetterOrDigit (c) || c == ' ' || c == '-' || c == '_'
                   ? juce::String::charToString (c) : " ";
    while (out.contains ("  "))
        out = out.replace ("  ", " ");
    out = out.trim();
    return out.isEmpty() ? juce::String ("Wavetable") : out;
}

juce::String describe (const Fm1eWtInfo& i)
{
    auto text = AutoSampleSettings::noteName (i.note) + ", " + juce::String (i.period, 1) + " samples a cycle";
    if (i.octave > 0)
        text += " (an octave above where the pitch reading first locked)";
    else if (i.octave < 0)
        text += " (an octave below where the pitch reading first locked)";
    return text;
}
} // namespace

//==============================================================================
WtCapture::WtCapture (std::shared_ptr<EngineHandle> h, int ch)
    : juce::Thread ("Capture WT"), engine (std::move (h)), channel (ch)
{
    table.malloc ((size_t) FM1E_WT_FRAMES * FM1E_WT_CYCLE);
    startThread();
}

WtCapture::~WtCapture()
{
    cancel();
    stopThread (60000);
}

WtCapture::Status WtCapture::status() const
{
    const juce::ScopedLock sl (lock);
    auto s = state;
    if (! s.done)
    {
        s.progress = permille.load() / 1000.0;
        const int note = (int) shownNote.load();
        s.text = note > 0 ? (s.progress < 0.18 ? "Listening to " : "Capturing ") + AutoSampleSettings::noteName (note)
                          : "Listening";
    }
    return s;
}

void WtCapture::cancel() { stop.store (true); }

void WtCapture::run()
{
    char msg[512] = {};
    Fm1eWtInfo info {};
    const int r = fm1e_wt_capture (engine->get(), (juce::uint8) channel, &stop, &permille, &shownNote,
                                   table.get(), &info, msg, sizeof msg);
    const juce::ScopedLock sl (lock);
    state.done = true;
    state.progress = 1.0;
    if (r == 0)
        state.text = describe (info);
    else
    {
        state.failed = true;
        state.text = msg[0] ? juce::String (msg) : juce::String ("The capture failed");
    }
    state.info = info;
}

//==============================================================================
WtCaptureView::WtCaptureView (std::shared_ptr<EngineHandle> h, juce::String fw, int channel)
    : engine (std::move (h)), firmware (std::move (fw))
{
    setLookAndFeel (&lnf);
    lnf.setColour (juce::Label::textColourId, theme::silk);
    lnf.setColour (juce::TextButton::buttonColourId, theme::btnBot);
    lnf.setColour (juce::TextButton::textColourOffId, theme::silk);
    status.setJustificationType (juce::Justification::centredLeft);
    status.setFont (theme::font (14.0f));
    status.setText ("Listening", juce::dontSendNotification);
    addAndMakeVisible (status);
    addAndMakeVisible (bar);
    addAndMakeVisible (cancelButton);
    addAndMakeVisible (revealButton);
    revealButton.setVisible (false);
    cancelButton.onClick = [this] { if (job) job->cancel(); };
    revealButton.onClick = [this] { if (saved.existsAsFile()) saved.revealToUser(); };
    setSize (460, 168);
    job = std::make_unique<WtCapture> (engine, channel);
    startTimerHz (15);
}

WtCaptureView::~WtCaptureView()
{
    stopTimer();
    job.reset();
    setLookAndFeel (nullptr);
}

void WtCaptureView::paint (juce::Graphics& g)
{
    g.fillAll (theme::room);
}

void WtCaptureView::resized()
{
    auto r = getLocalBounds().reduced (16);
    status.setBounds (r.removeFromTop (48));
    r.removeFromTop (8);
    bar.setBounds (r.removeFromTop (18));
    r.removeFromTop (16);
    auto buttons = r.removeFromTop (28);
    cancelButton.setBounds (buttons.removeFromLeft (110));
    buttons.removeFromLeft (8);
    revealButton.setBounds (buttons.removeFromLeft (140));
}

void WtCaptureView::timerCallback()
{
    if (job == nullptr)
        return;
    const auto st = job->status();
    progress = st.progress;
    status.setText (st.text, juce::dontSendNotification);
    if (! st.done)
        return;
    stopTimer();
    cancelButton.setVisible (false);
    if (st.failed || asked)
        return;
    asked = true;
    tablesFolder().createDirectory();
    const auto start = tablesFolder().getChildFile (safeName (firmware) + " WT.wav");
    chooser = std::make_unique<juce::FileChooser> ("Save wavetable", start, "*.wav");
    juce::Component::SafePointer<WtCaptureView> safe (this);
    chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles |
                              juce::FileBrowserComponent::warnAboutOverwriting,
                          [safe, info = st.info] (const juce::FileChooser& fc)
                          {
                              if (safe == nullptr)
                                  return;
                              auto file = fc.getResult();
                              if (file == juce::File())
                              {
                                  safe->status.setText ("Not saved. " + describe (info), juce::dontSendNotification);
                                  return;
                              }
                              if (! file.hasFileExtension ("wav"))
                                  file = file.withFileExtension ("wav");
                              const int n = FM1E_WT_FRAMES * FM1E_WT_CYCLE;
                              juce::AudioBuffer<float> buf (1, n);
                              buf.copyFrom (0, 0, safe->job->samples(), n);
                              std::unique_ptr<juce::OutputStream> out = file.createOutputStream();
                              juce::WavAudioFormat wav;
                              auto writer = out == nullptr ? nullptr
                                                           : wav.createWriterFor (out, juce::AudioFormatWriterOptions()
                                                                                              .withSampleRate (info.rate)
                                                                                              .withNumChannels (1)
                                                                                              .withBitsPerSample (32)
                                                                                              .withSampleFormat (juce::AudioFormatWriterOptions::SampleFormat::floatingPoint)
                                                                                              .withMetadata ("MidiUnityNote", juce::String (info.note))
                                                                                              .withMetadata ("NumSampleLoops", "0")
                                                                                              .withMetadata (juce::WavAudioFormat::riffInfoComment2,
                                                                                                             "<!>2048 00000000 wavetable (www.xferrecords.com)"));
                              if (writer == nullptr || ! writer->writeFromAudioSampleBuffer (buf, 0, n))
                              {
                                  safe->status.setText ("Could not write " + file.getFullPathName(), juce::dontSendNotification);
                                  return;
                              }
                              writer.reset();
                              safe->saved = file;
                              safe->revealButton.setVisible (true);
                              safe->status.setText ("Saved " + file.getFileName() + "\n" + describe (info), juce::dontSendNotification);
                          });
}

//==============================================================================
WtCaptureWindow::WtCaptureWindow (std::shared_ptr<EngineHandle> h, const juce::String& fw, int channel, const juce::String& title)
    : juce::DocumentWindow (title, theme::room, juce::DocumentWindow::closeButton, true)
{
    setUsingNativeTitleBar (true);
    setContentOwned (new WtCaptureView (std::move (h), fw, channel), true);
    centreWithSize (getWidth(), getHeight());
    setVisible (true);
    toFront (true);
}

void WtCaptureWindow::closeButtonPressed()
{
    if (onClose)
        onClose();
}
} // namespace fm1c
