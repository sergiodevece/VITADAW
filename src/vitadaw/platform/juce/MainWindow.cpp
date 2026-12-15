#include "vitadaw/platform/juce/MainWindow.h"
#include "vitadaw/platform/juce/ProjectActions.h"
#include "vitadaw/platform/juce/TimelineComponent.h"
#include "vitadaw/platform/juce/AudioSettingsComponent.h"

#include "vitadaw/platform/juce/MixerPanel.h"
#include "vitadaw/platform/juce/InsertWindow.h"
#include "vitadaw/platform/juce/MidiEditor.h"
#include "vitadaw/platform/juce/ExportWindow.h"
#include "vitadaw/platform/juce/SessionInspector.h"
#include "vitadaw/platform/juce/StudioStyle.h"
#include "vitadaw/platform/juce/ExternalPluginWindow.h"
#include "vitadaw/platform/juce/DiagnosticSession.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

namespace vitadaw::platform::juce_adapter {

namespace {
const char* playbackName(transport::PlaybackState state) noexcept {
    if (state == transport::PlaybackState::playing) return "Playing";
    if (state == transport::PlaybackState::paused) return "Paused";
    return "Stopped";
}

juce::String positionText(timeline::Seconds position) {
    const auto totalMilliseconds = static_cast<std::int64_t>(
        std::max(0.0, std::round(position.value * 1000.0)));
    const auto minutes = totalMilliseconds / 60000;
    const auto seconds = (totalMilliseconds / 1000) % 60;
    const auto milliseconds = totalMilliseconds % 1000;
    return juce::String(minutes).paddedLeft('0', 2) + ":" +
           juce::String(seconds).paddedLeft('0', 2) + "." +
           juce::String(milliseconds).paddedLeft('0', 3);
}

juce::String latencyText(const char* name, std::optional<std::uint32_t> frames,
                         std::optional<double> milliseconds, bool estimated = false) {
    juce::String text{name};
    text << ": ";
    if (!frames || !milliseconds) return text + "Unknown";
    if (estimated) text << "~";
    text << static_cast<int>(*frames) << " samples / "
         << juce::String(*milliseconds, 2) << " ms";
    if (estimated) text << " (Estimated)";
    else text << " (Reported)";
    return text;
}

juce::String loopbackFramesText(std::optional<std::uint64_t> frames,
                                double sampleRate) {
    if (!frames) return "Unknown";
    juce::String text{static_cast<juce::int64>(*frames)};
    text << " frames";
    if (std::isfinite(sampleRate) && sampleRate > 0.0)
        text << " / " << juce::String(static_cast<double>(*frames) / sampleRate * 1000.0, 3)
             << " ms";
    return text;
}

juce::String loopbackSignedFramesText(std::optional<std::int64_t> frames,
                                      double sampleRate) {
    if (!frames) return "Unknown";
    juce::String text;
    if (*frames >= 0) text << "+";
    text << static_cast<juce::int64>(*frames) << " frames";
    if (std::isfinite(sampleRate) && sampleRate > 0.0)
        text << " / " << juce::String(static_cast<double>(*frames) / sampleRate * 1000.0, 3)
             << " ms";
    return text;
}

juce::String loopbackPeakText(float peak) {
    if (!std::isfinite(peak) || peak < 0.0F) return "Invalid";
    if (peak == 0.0F) return "-inf dBFS";
    return juce::String(20.0 * std::log10(static_cast<double>(peak)), 1) + " dBFS";
}

juce::String loopbackSnrText(double snr) {
    if (std::isinf(snr) && snr > 0.0) return "inf dB";
    if (!std::isfinite(snr)) return "Unknown";
    return juce::String(snr, 1) + " dB";
}
} // namespace

class AudioStatusComponent final : public juce::Component {
public:
    std::function<void()> documentLoaded;

    bool sessionAvailable() {
        if (stale_ || confirming_ || projectActions_.busy() || fileChooser_) return false;
        if (external_ && external_->isBusy()) {
            showResult({commands::CommandStatus::rejected,"Wait for external processing or cancel it first"});
            external_->toFront(true);
            return false;
        }
        if (midi_ && midi_->isVisible()) { midi_->toFront(true); return false; }
        if (exports_ && exports_->isVisible()) {
            exports_->toFront(true);
            showResult({commands::CommandStatus::rejected,"Close Export before changing sessions"});
            return false;
        }
        return true;
    }
    void newProject() { if (sessionAvailable()) projectActions_.newProject(); }
    void recoverProject() { if (sessionAvailable()) projectActions_.open(true); }
    void requestQuit() {
        if (midi_ && midi_->isVisible()) { midi_->closeButtonPressed(); return; }
        if (sessionAvailable()) projectActions_.requestQuit();
    }
    void serviceAutosave(application::AutosaveSchedule& schedule) {
        projectActions_.serviceAutosave(schedule);
    }

    AudioStatusComponent(commands::ICommandDispatcher& dispatcher,
                         application::DawApplication& application)
        : dispatcher_(dispatcher), application_(application),
          timeline_(dispatcher, application), mixer_(application) {
        setLookAndFeel(&style_);
        setWantsKeyboardFocus(true);
        addChildComponent(inspector_);
        addAndMakeVisible(inspect_);
        addAndMakeVisible(pluginButton_);
        inspect_.setClickingTogglesState(true);
        inspect_.onClick=[this] {
            if (inspect_.getToggleState()) {
                mixerButton_.setToggleState(false,juce::dontSendNotification);
                detailsButton_.setToggleState(false,juce::dontSendNotification);
            }
            resized();
        };
        pluginButton_.onClick=[this] {
            if (!sessionAvailable()) return;
            if (!external_) {
                external_=std::make_unique<ExternalPluginWindow>(dispatcher_,application_);
                external_->onImported=[this] { timeline_.refreshModel(false); updateHistoryControls(); };
            }
            external_->setVisible(true);
            external_->toFront(true);
        };
        playButton_.setColour(juce::TextButton::buttonColourId,juce::Colour{0xff206056});
        exportButton_.setColour(juce::TextButton::buttonColourId,juce::Colour{0xff30557b});
        resultLabel_.setColour(juce::Label::textColourId,juce::Colour{0xff89d7ca});
        for (auto* b:{&create_,&recover_,&exportButton_,&midiButton_}) addAndMakeVisible(*b);
        create_.onClick=[this] {newProject();};
        recover_.onClick=[this] {recoverProject();};
        exportButton_.onClick=[this] {
            if (stale_ || projectActions_.busy() || fileChooser_) return;
            if (exports_ && exports_->isVisible()) exports_->toFront(true);
            else exports_=std::make_unique<ExportWindow>(application_);
        };
        midiButton_.onClick=[this] {
            if (!sessionAvailable()) return;
            midi_=std::make_unique<MidiEditorWindow>(dispatcher_,application_,timeline_.selectedTrackId());
            midi_->trackPrinted=[this] {timeline_.refreshModel(false); updateHistoryControls();};
        };
        mixer_.editInserts=[this](processors::InsertTarget destination) {
            inserts_=std::make_unique<InsertWindow>(dispatcher_,application_,destination);
        };
        brand_.setText("VITA  /  DAW", juce::dontSendNotification);
        brand_.setFont(juce::FontOptions{18.0F,juce::Font::bold});
        brand_.setColour(juce::Label::textColourId, juce::Colour{0xff69deca});
        addAndMakeVisible(brand_);
        projectName_.setJustificationType(juce::Justification::centred);
        addAndMakeVisible(projectName_);
        for(auto* b : {&mixerButton_,&detailsButton_,&addAux_}) addAndMakeVisible(*b);
        addChildComponent(mixer_);
        mixer_.issue = [this](const commands::Command& c){ dispatch(c); };
        addAux_.onClick = [this] {
            auto n = application_.project().routing().buses().size()+1;
            dispatch(commands::AddBus{"Aux " + std::to_string(n)});
        };
        mixerButton_.setClickingTogglesState(true);
        mixerButton_.onClick = [this] { inspect_.setToggleState(false,juce::dontSendNotification); resized(); };
        detailsButton_.setClickingTogglesState(true);
        detailsButton_.onClick = [this] { inspect_.setToggleState(false,juce::dontSendNotification); resized(); };
        for(auto* e:{&bpm_,&bar_,&signature_}) {
            addAndMakeVisible(*e);
            e->setJustification(juce::Justification::centred);
        }
        bpm_.setTitle("Tempo in BPM");
        bpm_.setInputRestrictions(7,"0123456789.");
        bpm_.setText(juce::String(application.project().musicalTime().tempo.events.front().bpm.value,2),false);
        bar_.setTitle("Event bar");
        bar_.setInputRestrictions(7,"0123456789");
        bar_.setText("1",false);
        signature_.setTitle("Time signature");
        signature_.setInputRestrictions(5,"0123456789/");
        const auto initial = application.project().musicalTime().signatures.events.front().signature;
        signature_.setText(juce::String(initial.numerator)+"/"+juce::String(initial.denominator),false);
        for (auto* label : {&statusLabel_, &transportLabel_, &meterLabel_, &inputMeterLabel_,
                            &resultLabel_}) {
            label->setColour(juce::Label::textColourId, juce::Colours::white);
            label->setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(*label);
        }
        for (auto* label : {&inputLatencyLabel_, &outputLatencyLabel_,
                            &monitoringLatencyLabel_, &recordingPlacementLabel_,
                            &loopbackInstructionLabel_, &loopbackResultLabel_,
                            &loopbackDetailLabel_, &loopbackTrialsLabel_}) {
            label->setColour(juce::Label::textColourId, juce::Colours::lightgrey);
            label->setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(*label);
        }
        loopbackTrialsLabel_.setJustificationType(juce::Justification::topLeft);
        loopbackTrialsLabel_.setFont(juce::FontOptions{11.5F});
        audioSettingsButton_.onClick = [this] {
            audioSettingsWindow_ = std::make_unique<AudioSettingsWindow>(dispatcher_, application_);
        };
        addAndMakeVisible(audioSettingsButton_);

        timeline_.commandCompleted = [this](const commands::CommandResult& result) {
            showResult(result);
            updateHistoryControls();
        };
        addAndMakeVisible(timeline_);

        importButton_.onClick = [this] {
            if (application_.project().tracks().empty()) {
                chooseWav(std::nullopt);
            } else if (const auto selected = timeline_.selectedTrackId()) {
                chooseWav(*selected);
            } else {
                showResult({commands::CommandStatus::rejected,
                            "Select a target track before importing audio",
                            commands::CommandError::selectTargetTrack});
            }
        };
        addMonoTrack_.onClick = [this] {
            dispatch(commands::AddAudioTrack{
                {}, media::AudioChannelLayout::mono});
        };
        addStereoTrack_.onClick = [this] {
            dispatch(commands::AddAudioTrack{
                {}, media::AudioChannelLayout::stereo});
        };
        deleteTrack_.onClick = [this] {
            const auto selected = timeline_.selectedTrackId();
            if (!selected) {
                showResult({commands::CommandStatus::rejected,
                            "Select a track before deleting it",
                            commands::CommandError::selectTargetTrack});
                return;
            }
            dispatch(commands::DeleteAudioTrack{*selected});
        };
        moveTrackUp_.onClick = [this] { reorderSelectedTrack(false); };
        moveTrackDown_.onClick = [this] { reorderSelectedTrack(true); };
        for (auto* button : {&importButton_, &addMonoTrack_,
                             &addStereoTrack_, &deleteTrack_,
                             &moveTrackUp_, &moveTrackDown_})
            addAndMakeVisible(*button);

        playButton_.onClick = [this] { dispatch(commands::Play{}); };
        pauseButton_.onClick = [this] { dispatch(commands::Pause{}); };
        stopButton_.onClick = [this] { dispatch(commands::Stop{}); };
        armButton_.onClick = [this] {
            const auto selected = timeline_.selectedTrackId();
            if (!selected) {
                showResult({commands::CommandStatus::rejected,
                            "Select a track before arming it",
                            commands::CommandError::selectTargetTrack});
                return;
            }
            dispatch(commands::SetTrackRecordArmed{
                *selected, application_.armedTrack() != selected});
        };
        addAndMakeVisible(duplicateTrack_);
        addAndMakeVisible(punch_);
        duplicateTrack_.onClick=[this] {
            if (const auto selected=timeline_.selectedTrackId())
                dispatch(commands::AddAudioTrack::duplicate(*selected));
        };
        punch_.onClick=[this] { dispatch(commands::Record{true}); };
        punch_.setTitle("Punch into an empty locator range. Stop after the end locator.");
        addAndMakeVisible(armSecond_);
        armSecond_.onClick = [this] {
            if (const auto selected = timeline_.selectedTrackId())
                dispatch(commands::SetTrackRecordArmed{*selected,application_.secondArmedTrack()!=selected,true});
        };
        recordButton_.onClick = [this] { dispatch(commands::Record{}); };
        undoButton_.onClick = [this] { dispatch(commands::Undo{}); };
        redoButton_.onClick = [this] { dispatch(commands::Redo{}); };
        saveButton_.onClick = [this] { dispatch(commands::SaveProject{}); };
        saveAsButton_.onClick = [this] { chooseProject(true); };
        loadProjectButton_.onClick = [this] { chooseProject(false); };
        tempo100_.onClick = [this] {
            dispatch(commands::SetTempo{application_.project().musicalTime().tempo.events.front().id, {bpm_.getText().getDoubleValue()}});
        };
        tempoChange_.onClick = [this] {
            const auto bar = bar_.getText().getLargeIntValue()-1;
            const auto tick = application_.musicalTime().tickAt({{bar},{0},{0}});
            if (bar<0 || !tick) return showResult({commands::CommandStatus::rejected,"Invalid bar"});
            const musical::TempoBpm value{bpm_.getText().getDoubleValue()};
            for (const auto& event:application_.project().musicalTime().tempo.events)
                if (event.tick==tick.value) return dispatch(commands::SetTempo{event.id,value});
            dispatch(commands::AddTempoChange{tick.value,value});
        };
        signatureChange_.onClick = [this] {
            const auto bar = bar_.getText().getLargeIntValue()-1;
            const auto text=signature_.getText();
            const auto n=text.upToFirstOccurrenceOf("/",false,false).getIntValue();
            const auto d=text.fromFirstOccurrenceOf("/",false,false).getIntValue();
            if (bar<0 || text!=juce::String(n)+"/"+juce::String(d))
                return showResult({commands::CommandStatus::rejected,"Use a valid bar and time signature"});
            const musical::TimeSignature value{static_cast<unsigned>(n),static_cast<unsigned>(d)};
            for (const auto& event:application_.project().musicalTime().signatures.events)
                if (event.bar.value==bar) return dispatch(commands::SetTimeSignature{event.id,value});
            dispatch(commands::AddTimeSignatureChange{{bar},value});
        };
        startBar_.setText("2", false);
        endBar_.setText("4", false);
        startBarLabel_.setText("Start Bar", juce::dontSendNotification);
        endBarLabel_.setText("End Bar", juce::dontSendNotification);
        for (auto* label : {&startBarLabel_, &endBarLabel_}) {
            label->setColour(juce::Label::textColourId, juce::Colours::white);
            addAndMakeVisible(*label);
        }
        startBar_.setInputRestrictions(8, "0123456789");
        endBar_.setInputRestrictions(8, "0123456789");
        applyLoop_.onClick = [this] {
            const auto start = startBar_.getText().getLargeIntValue();
            const auto end = endBar_.getText().getLargeIntValue();
            if (start <= 0 || end <= start) {
                showResult({commands::CommandStatus::rejected,
                            "Loop bars must satisfy 1 <= start < end"});
                return;
            }
            const auto startTick = application_.musicalTime().tickAt(
                {{start - 1}, {0}, {0}});
            const auto endTick = application_.musicalTime().tickAt(
                {{end - 1}, {0}, {0}});
            if (!startTick || !endTick) {
                showResult({commands::CommandStatus::rejected,
                            "Loop bars cannot be represented by the current meter map"});
                return;
            }
            dispatch(commands::SetLoopRangeMusical{startTick.value,
                                                    endTick.value});
        };
        loopEnabled_.setClickingTogglesState(true);
        loopEnabled_.onClick = [this] {
            dispatch(commands::SetLoopEnabled{loopEnabled_.getToggleState()});
        };
        metronomeEnabled_.setClickingTogglesState(true);
        metronomeEnabled_.onClick = [this] {
            dispatch(commands::SetMetronomeEnabled{
                metronomeEnabled_.getToggleState()});
        };
        metronomeLevel_.setRange(-100.0, 0.0, 0.1);
        metronomeLevel_.setValue(-12.0, juce::dontSendNotification);
        metronomeLevel_.setTextValueSuffix(" dB");
        metronomeLevel_.onValueChange = [this] {
            dispatch(commands::SetMetronomeLevel{{
                static_cast<float>(metronomeLevel_.getValue())}});
        };
        monitorButton_.setClickingTogglesState(false);
        monitorButton_.onClick = [this] {
            // The button is set from the confirmed read model only; this
            // action asks Command System to toggle rather than changing audio.
            dispatch(commands::ToggleInputMonitoring{});
        };
        monitorGain_.setRange(-100.0, 0.0, 0.1);
        monitorGain_.setValue(-12.0, juce::dontSendNotification);
        monitorGain_.setTextValueSuffix(" dB");
        monitorGain_.onValueChange = [this] {
            dispatch(commands::SetMonitorGain{{
                static_cast<float>(monitorGain_.getValue())}});
        };
        recordingOffset_.setTextValueSuffix(" frames");
        recordingOffset_.onValueChange = [this] {
            dispatch(commands::SetRecordingOffset{
                static_cast<std::int64_t>(std::llround(recordingOffset_.getValue()))});
        };
        loopbackRun_.onClick = [this] {
            if (loopbackInput_.getSelectedId() <= 0 ||
                loopbackOutput_.getSelectedId() <= 0) {
                showResult({commands::CommandStatus::rejected,
                            "Select one physical output and one physical input"});
                return;
            }
            dispatch(commands::StartLoopbackLatencyTest{
                static_cast<std::uint32_t>(loopbackInput_.getSelectedId() - 1),
                static_cast<std::uint32_t>(loopbackOutput_.getSelectedId() - 1)});
        };
        loopbackCancel_.onClick = [this] {
            dispatch(commands::CancelLoopbackLatencyTest{});
        };
        loopbackInstructionLabel_.setText(
            "Loopback: physically connect the selected Output to Input; Monitoring must be OFF.",
            juce::dontSendNotification);
        for (auto* editor : {&startBar_, &endBar_}) addAndMakeVisible(*editor);
        addAndMakeVisible(applyLoop_);
        addAndMakeVisible(loopEnabled_);
        addAndMakeVisible(metronomeEnabled_);
        addAndMakeVisible(metronomeLevel_);
        addAndMakeVisible(monitorButton_);
        addAndMakeVisible(monitorGain_);
        addAndMakeVisible(recordingOffset_);
        addAndMakeVisible(recordingPlacementLabel_);
        addAndMakeVisible(loopbackInstructionLabel_);
        addAndMakeVisible(loopbackInput_);
        addAndMakeVisible(loopbackOutput_);
        addAndMakeVisible(loopbackRun_);
        addAndMakeVisible(loopbackCancel_);
        addAndMakeVisible(loopbackResultLabel_);
        addAndMakeVisible(loopbackDetailLabel_);
        for (auto* button : {&tempo100_, &tempoChange_, &signatureChange_}) addAndMakeVisible(*button);
        for (auto* button : {&playButton_, &pauseButton_, &stopButton_, &undoButton_, &redoButton_,
                             &saveButton_, &saveAsButton_, &loadProjectButton_})
            addAndMakeVisible(*button);
        addAndMakeVisible(armButton_);
        addAndMakeVisible(recordButton_);
        updateHistoryControls();
    }

    bool checkViews(const juce::File& destination) {
        setSize(1110,630);
        setTransportState(application_.transport(),application_.project().sampleRate());
        setMeterState(application_.meterSnapshot());
        auto snapshot = [&](const char* path) {
            const auto file = destination.getChildFile(path);
            if (file.exists()) return false;
            auto out = file.createOutputStream();
            if (!out || !juce::PNGImageFormat{}.writeImageToStream(
                    createComponentSnapshot(getLocalBounds()),*out)) return false;
            out->flush();
            return out->getStatus().wasOk();
        };
        if (!timeline_.isVisible() || !snapshot("arrange.png")) return false;
        addMonoTrack_.onClick();
        addStereoTrack_.onClick();
        // Direct fixture setup must not answer a user-facing confirmation.
        if (dispatcher_.dispatch(commands::AddBus{"Aux 1"}).status!=commands::CommandStatus::accepted)
            return false;
        if (application_.project().tracks().size()!=2 ||
            application_.project().routing().buses().size()!=1) return false;
        if (!checkDiagnosticSession(application_,dispatcher_,destination)) return false;
        setSize(1250,758);
        setTransportState(application_.transport(),application_.project().sampleRate());
        setMeterState(application_.meterSnapshot());
        if (!snapshot("session.png")) return false;
        inspect_.setToggleState(true,juce::dontSendNotification);
        inspect_.onClick();
        if (!inspector_.isVisible() || !snapshot("inspector.png")) return false;
        mixerButton_.setToggleState(true,juce::dontSendNotification);
        mixerButton_.onClick();
        setTransportState(application_.transport(),application_.project().sampleRate());
        if (!mixer_.isVisible() || !snapshot("mixer.png")) return false;
        detailsButton_.setToggleState(true,juce::dontSendNotification);
        detailsButton_.onClick();
        return !mixer_.isVisible() && loopbackRun_.isVisible() && snapshot("diagnostics.png");
    }

    ~AudioStatusComponent() override { setLookAndFeel(nullptr); }
    void setTransportState(const transport::TransportState& state,
                           timeline::SampleRate projectSampleRate) {
        const auto position = timeline::projectPositionToSeconds(state.position,
                                                                  projectSampleRate);
        const auto duration = timeline::projectFramesToSeconds(state.duration,
                                                                projectSampleRate);
        juce::String text;
        text << "Transport: "
             << playbackName(state.playback)
             << " | " << positionText(position) << " / "
             << juce::String(duration.value, 3) << " s"
             << " | Frames: " << juce::String(state.position.value)
             << " | Project: " << juce::String(projectSampleRate.hertz(), 0) << " Hz";
        transportLabel_.setText(text, juce::dontSendNotification);
        const auto musicalPosition = application_.musicalTime().musicalPositionAt(state.position);
        if (musicalPosition) {
            const auto& p = musicalPosition.value;
            text << " | Bars: " << juce::String(p.bar.value + 1) << "|" << juce::String(p.beat.value + 1) << "|" << juce::String(p.tick.value);
            transportLabel_.setText(text, juce::dontSendNotification);
        }
        if (locatorRevision_!=application_.musicalRevision()) {
            locatorRevision_=application_.musicalRevision();
            appliedRange_.clear();
            if (const auto range=application_.project().loopRange()) {
                auto showBar=[&](auto tick,juce::TextEditor& editor)->juce::String {
                    const auto& map=application_.musicalTime();
                    const auto at=map.exactProjectFrameAtTick(tick);
                    if (!at) return "?";
                    const auto pos=map.musicalPositionAt(at.value);
                    if (!pos) return "?";
                    const auto& m=pos.value;
                    editor.setText(m.beat.value==0 && m.tick.value==0 ? juce::String(m.bar.value+1) : juce::String{},false);
                    return juce::String(m.bar.value+1)+"|"+juce::String(m.beat.value+1)+"|"+juce::String(m.tick.value);
                };
                appliedRange_="   /   Range "+showBar(range->start,startBar_)+" - "+showBar(range->end,endBar_);
            }
        }
        if (appliedRange_.isNotEmpty()) text<<appliedRange_;
        transportLabel_.setText(text,juce::dontSendNotification);
        for (auto* button : {&tempo100_, &tempoChange_, &signatureChange_})
            button->setEnabled(state.playback == transport::PlaybackState::stopped);
        const auto stopped = state.playback == transport::PlaybackState::stopped;
        const auto recordingPhase = application_.recordingPhase();
        const auto recordingCanStop = recordingPhase == audio::RecordingPhase::prepared ||
                                      recordingPhase == audio::RecordingPhase::capturing;
        const auto recordingBusy = recordingCanStop ||
                                   recordingPhase == audio::RecordingPhase::finalizing;
        const auto selected = timeline_.selectedTrackId();
        const auto armed = application_.armedTrack();
        armButton_.setButtonText(armed && selected == armed ? "Disarm 1" : "Arm 1");
        const auto second = application_.secondArmedTrack();
        armSecond_.setButtonText(second && selected == second ? "Disarm 2" : "Arm 2");
        armSecond_.setEnabled(stopped && !recordingBusy && armed && selected && selected!=armed);
        if (second && armed) {
            const auto bytes=application_.activeMediaBytes();
            constexpr std::size_t budget=512U*1024U*1024U-44;
            const auto rate=application_.deviceLatencyReadModel().sampleRateHz;
            text << "   |   Dual mono";
            if (rate>0) text << "   /   RAM limit ~" << juce::String(static_cast<double>(
                budget-std::min(bytes,budget))/20.0/rate,0) << " s";
            transportLabel_.setText(text,juce::dontSendNotification);
        }
        armButton_.setEnabled(stopped && !recordingBusy && selected.has_value());
        recordButton_.setButtonText(recordingCanStop ? "Stop Record" : "Record");
        recordButton_.setEnabled(recordingCanStop ||
                                 (!recordingBusy && stopped && armed.has_value()));
        recordButton_.setColour(juce::TextButton::buttonColourId,
                                recordingBusy ? juce::Colours::darkred
                                              : juce::Colour{0xff9d2028});
        if (recordingPhase != displayedRecordingPhase_) {
            displayedRecordingPhase_ = recordingPhase;
            if (recordingPhase == audio::RecordingPhase::failed)
                resultLabel_.setText("Error: " + juce::String(application_.recordingError()),
                                     juce::dontSendNotification);
            else if (recordingPhase == audio::RecordingPhase::complete)
                resultLabel_.setText("OK: Recording committed" +
                                     (application_.recordingError().empty()
                                          ? juce::String{}
                                          : " | " + juce::String(application_.recordingError())),
                                     juce::dontSendNotification);
        }
        duplicateTrack_.setEnabled(selected && stopped && !recordingBusy);
        punch_.setEnabled(stopped && !recordingBusy && armed && !application_.loopEnabled());
        pluginButton_.setEnabled(stopped && !recordingBusy);
        midiButton_.setEnabled(stopped && !recordingBusy);
        exportButton_.setEnabled(stopped && !recordingBusy);
        create_.setEnabled(stopped && !recordingBusy);
        recover_.setEnabled(stopped && !recordingBusy);
        addMonoTrack_.setEnabled(stopped);
        addStereoTrack_.setEnabled(stopped);
        deleteTrack_.setEnabled(stopped);
        importButton_.setEnabled(stopped);
        startBar_.setEnabled(stopped);
        endBar_.setEnabled(stopped);
        applyLoop_.setEnabled(stopped);
        loopEnabled_.setEnabled(stopped);
        loopEnabled_.setToggleState(application_.loopEnabled(),
                                    juce::dontSendNotification);
        const auto metronome = application_.metronomeReadModel();
        metronomeEnabled_.setToggleState(metronome.enabled,
                                         juce::dontSendNotification);
        metronomeLevel_.setValue(metronome.level.value,
                                 juce::dontSendNotification);
        updateMonitoringControls();
        updateDeviceLatencyControls();
        updateLoopbackControls(state.playback);
        if (audioSettingsWindow_) audioSettingsWindow_->updateAvailability();
        timeline_.setTransportState(state);
        updateHistoryControls();
    }

    void setAudioDeviceState(const audio::AudioDeviceState& state) {
        juce::String text;
        if (state.status == audio::AudioDeviceStatus::active) {
            text << "Input: " << (state.info.inputDeviceName.empty() ? "None" : state.info.inputDeviceName)
                 << " | Output: " << state.info.outputDeviceName << " | "
                 << juce::String(state.info.sampleRate, 0) << " Hz | "
                 << static_cast<int>(state.info.bufferSizeFrames) << " frames | "
                 << static_cast<int>(state.info.availableInputChannels) << " in / "
                 << static_cast<int>(state.info.availableOutputChannels) << " out";
        } else if (state.status == audio::AudioDeviceStatus::error) {
            text << "Audio device error: " << state.errorMessage;
        } else {
            text << "Audio device closed";
        }
        statusLabel_.setText(text, juce::dontSendNotification);
    }

    void setMeterState(const mixer::MeterSnapshot& meters) {
        mixer_.update(meters);
        inspector_.refresh(application_,timeline_.selectedTrackId());
        const auto& session=application_.session();
        const auto title=session.projectFilePath.empty() ? juce::String("Untitled") :
            juce::String(session.projectFilePath.filename().string());
        projectName_.setText(title+(session.dirty() ? "   *" : ""),juce::dontSendNotification);
        juce::String text{"Meters: Master "};
        text << juce::String(meters.master.left, 3) << " / "
             << juce::String(meters.master.right, 3);
        const auto visibleTracks = std::min<std::size_t>(meters.trackCount, 4);
        for (std::size_t index = 0; index < visibleTracks; ++index) {
            text << " | T" << static_cast<int>(meters.tracks[index].track.value)
                 << " " << juce::String(meters.tracks[index].peak.left, 3)
                 << " / " << juce::String(meters.tracks[index].peak.right, 3);
        }
        meterLabel_.setText(text, juce::dontSendNotification);
    }

    void paint(juce::Graphics& graphics) override {
        graphics.fillAll(juce::Colour{0xff141820});
        graphics.setColour(juce::Colour{0xff1f2631});
        graphics.fillRect(0,0,getWidth(),82);
        graphics.setColour(juce::Colour{0xff354252});
        graphics.drawHorizontalLine(81,0.0F,static_cast<float>(getWidth()));
    }

    bool keyPressed(const juce::KeyPress& k) override {
        if (k.getModifiers().isCommandDown()) {
            switch(k.getKeyCode()) {
                case 'S': if(k.getModifiers().isShiftDown()) chooseProject(true);
                          else dispatch(commands::SaveProject{});
                          return true;
                case 'O': if (k.getModifiers().isShiftDown()) recoverProject();
                          else chooseProject(false);
                          return true;
                case 'N': newProject(); return true;
                case 'E': exportButton_.triggerClick(); return true;
                case 'I': importButton_.triggerClick(); return true;
                case 'Z': if(k.getModifiers().isShiftDown()) dispatch(commands::Redo{});
                          else dispatch(commands::Undo{});
                          return true;
            }
        }
        if(k.getKeyCode()==juce::KeyPress::spaceKey) {
            if(application_.transport().playback==transport::PlaybackState::playing)
                dispatch(commands::Pause{});
            else dispatch(commands::Play{});
            return true;
        }
        return false;
    }

    void resized() override {
        auto bounds=getLocalBounds().reduced(12,6);
        auto item=[](auto& r,juce::Component& c,int w) {
            c.setBounds(r.removeFromLeft(w).reduced(2,2));
        };
        auto top=bounds.removeFromTop(34);
        item(top, brand_,136);
        item(top,create_,55);
        item(top,loadProjectButton_,62);
        item(top,saveButton_,62);
        item(top,saveAsButton_,86);
        item(top,recover_,79);
        audioSettingsButton_.setBounds(top.removeFromRight(112).reduced(2));
        detailsButton_.setBounds(top.removeFromRight(112).reduced(2));
        mixerButton_.setBounds(top.removeFromRight(88).reduced(2));
        exportButton_.setBounds(top.removeFromRight(76).reduced(2));
        midiButton_.setBounds(top.removeFromRight(62).reduced(2));
        projectName_.setBounds(top);
        auto tr=bounds.removeFromTop(38);
        item(tr,playButton_,64); item(tr,pauseButton_,65); item(tr,stopButton_,61);
        item(tr,recordButton_,96); item(tr,armButton_,85); item(tr,armSecond_,85);
        item(tr,monitorButton_,118);
        item(tr,monitorGain_,175);
        item(tr,metronomeEnabled_,112); item(tr,metronomeLevel_,163);
        bounds.removeFromTop(6);
        auto time=bounds.removeFromTop(28);
        inspect_.setBounds(time.removeFromRight(94).reduced(1,1));
        pluginButton_.setBounds(time.removeFromRight(88).reduced(1,1));
        transportLabel_.setBounds(time);
        auto tools=bounds.removeFromTop(32);
        item(tools,importButton_,106); item(tools,addMonoTrack_,88);
        item(tools,addStereoTrack_,88); item(tools,addAux_,72);
        item(tools,deleteTrack_,100); item(tools,moveTrackUp_,58); item(tools,moveTrackDown_,63);
        item(tools,duplicateTrack_,101);
        item(tools,undoButton_,147); item(tools,redoButton_,147);
        item(tools,punch_,109);
        auto loop=bounds.removeFromTop(31);
        item(loop,bpm_,73); item(loop,tempo100_,110);
        item(loop,bar_,56); item(loop,tempoChange_,123);
        item(loop,signature_,53); item(loop,signatureChange_,120);
        item(loop,startBarLabel_,72); item(loop,startBar_,54);
        item(loop,endBarLabel_,66); item(loop,endBar_,54);
        item(loop,applyLoop_,98); item(loop,loopEnabled_,105);
        bounds.removeFromTop(7);
        resultLabel_.setBounds(bounds.removeFromBottom(24));
        statusLabel_.setBounds(bounds.removeFromBottom(22));
        auto meters=bounds.removeFromBottom(22);
        inputMeterLabel_.setBounds(meters.removeFromRight(336));
        meterLabel_.setBounds(meters);
        const auto diagnostic=detailsButton_.getToggleState();
        const auto mixing=mixerButton_.getToggleState() && !diagnostic;
        const auto inspecting=inspect_.getToggleState();
        inspector_.setVisible(inspecting);
        timeline_.setVisible(!mixing && !diagnostic && !inspecting);
        mixer_.setVisible(mixing);
        mixerButton_.setEnabled(!diagnostic);
        for(auto* c:std::initializer_list<juce::Component*>{
            &inputLatencyLabel_,&outputLatencyLabel_,&monitoringLatencyLabel_,&recordingPlacementLabel_,
            &loopbackInstructionLabel_,&loopbackResultLabel_,&loopbackDetailLabel_,&loopbackTrialsLabel_,
            &recordingOffset_,&loopbackInput_,&loopbackOutput_,&loopbackRun_,&loopbackCancel_})
            c->setVisible(diagnostic);
        if(diagnostic) {
            auto latency=bounds.removeFromTop(30);
            item(latency,inputLatencyLabel_,270); item(latency,outputLatencyLabel_,270);
            monitoringLatencyLabel_.setBounds(latency);
            auto offset=bounds.removeFromTop(30);
            item(offset,recordingOffset_,215); recordingPlacementLabel_.setBounds(offset);
            loopbackInstructionLabel_.setBounds(bounds.removeFromTop(32));
            auto probe=bounds.removeFromTop(34);
            item(probe,loopbackOutput_,280); item(probe,loopbackInput_,280);
            item(probe,loopbackRun_,110); item(probe,loopbackCancel_,100);
            loopbackResultLabel_.setBounds(bounds.removeFromTop(36));
            loopbackDetailLabel_.setBounds(bounds.removeFromTop(30));
            loopbackTrialsLabel_.setBounds(bounds);
        } else if(mixing) {
            mixer_.setBounds(bounds);
            mixer_.update(application_.meterSnapshot());
        } else if(inspecting) {
            inspector_.setBounds(bounds);
            inspector_.refresh(application_,timeline_.selectedTrackId());
        } else timeline_.setBounds(bounds);
    }

private:
    void reorderSelectedTrack(bool down) {
        const auto selected = timeline_.selectedTrackId();
        if (!selected) {
            showResult({commands::CommandStatus::rejected,
                        "Select a track before reordering it",
                        commands::CommandError::selectTargetTrack});
            return;
        }
        const auto& tracks = application_.project().tracks();
        const auto found = std::find_if(
            tracks.begin(), tracks.end(),
            [&](const auto& track) { return track.id == *selected; });
        if (found == tracks.end()) return;
        const auto index = static_cast<std::size_t>(found - tracks.begin());
        if ((!down && index == 0) || (down && index + 1 == tracks.size())) {
            showResult({commands::CommandStatus::accepted,
                        "Track order unchanged"});
            return;
        }
        const auto anchor = down ? tracks[index + 1].id : tracks[index - 1].id;
        dispatch(commands::ReorderAudioTrack{
            *selected, anchor,
            down ? commands::TrackPlacement::after
                 : commands::TrackPlacement::before});
    }

    void updateHistoryControls() {
        auto actionName=[](std::string_view command) {
            auto text=juce::String(command.data(),command.size()).fromLastOccurrenceOf(".",false,false);
            juce::String result;
            for (auto c:text) {
                if (juce::CharacterFunctions::isUpperCase(c)) result+=" ";
                result+=juce::String::charToString(juce::CharacterFunctions::toLowerCase(c));
            }
            return result;
        };
        const auto undo = application_.undoLabel();
        const auto redo = application_.redoLabel();
        undoButton_.setButtonText(undo.empty() ? "Undo" :
                                  "Undo " + actionName(undo));
        redoButton_.setButtonText(redo.empty() ? "Redo" :
                                  "Redo " + actionName(redo));
        undoButton_.setEnabled(application_.canUndo());
        redoButton_.setEnabled(application_.canRedo());
    }

    void updateMonitoringControls() {
        const auto monitoring = application_.inputMonitoringReadModel();
        // Do not display a requested Enable as applied while its preflight or
        // RT publication is pending. The next timer tick uses confirmed state.
        monitorButton_.setToggleState(monitoring.enabled, juce::dontSendNotification);
        monitorButton_.setButtonText(monitoring.enabled ? "Monitor ON" : "Monitor OFF");
        monitorGain_.setValue(monitoring.gain.value, juce::dontSendNotification);

        if (monitoring.inputAvailable) {
            inputPeakLeft_ = std::max(monitoring.inputPeak.left, inputPeakLeft_ * 0.82F);
            inputPeakRight_ = std::max(monitoring.inputPeak.right, inputPeakRight_ * 0.82F);
        } else {
            inputPeakLeft_ *= 0.82F;
            inputPeakRight_ *= 0.82F;
        }
        juce::String text{"Input peak (pre-gain): "};
        text << juce::String(inputPeakLeft_, 3) << " / " << juce::String(inputPeakRight_, 3);
        if (!monitoring.routeSupported) text << " | Monitor route limited";
        else if (!monitoring.inputAvailable) text << " | Input unavailable";
        if (monitoring.lifecycleForcedOff) text << " | Monitoring forced OFF";
        inputMeterLabel_.setText(text, juce::dontSendNotification);
    }

    void updateDeviceLatencyControls() {
        const auto device = application_.deviceLatencyReadModel();
        if (device.inputChannelNames != displayedInputChannels_) {
            const auto selected = loopbackInput_.getSelectedId();
            displayedInputChannels_ = device.inputChannelNames;
            loopbackInput_.clear(juce::dontSendNotification);
            for (std::size_t index = 0; index < displayedInputChannels_.size(); ++index)
                loopbackInput_.addItem("Input " + juce::String(static_cast<int>(index + 1U)) +
                                           ": " + juce::String(displayedInputChannels_[index]),
                                       static_cast<int>(index + 1U));
            if (!displayedInputChannels_.empty())
                loopbackInput_.setSelectedId(
                    selected > 0 && selected <= loopbackInput_.getNumItems() ? selected : 1,
                    juce::dontSendNotification);
        }
        if (device.outputChannelNames != displayedOutputChannels_) {
            const auto selected = loopbackOutput_.getSelectedId();
            displayedOutputChannels_ = device.outputChannelNames;
            loopbackOutput_.clear(juce::dontSendNotification);
            for (std::size_t index = 0; index < displayedOutputChannels_.size(); ++index)
                loopbackOutput_.addItem("Output " + juce::String(static_cast<int>(index + 1U)) +
                                            ": " + juce::String(displayedOutputChannels_[index]),
                                        static_cast<int>(index + 1U));
            if (!displayedOutputChannels_.empty())
                loopbackOutput_.setSelectedId(
                    selected > 0 && selected <= loopbackOutput_.getNumItems() ? selected : 1,
                    juce::dontSendNotification);
        }
        inputLatencyLabel_.setText(latencyText("Input Latency", device.inputLatencyFrames,
                                                device.inputLatencyMilliseconds),
                                   juce::dontSendNotification);
        outputLatencyLabel_.setText(latencyText("Output Latency", device.outputLatencyFrames,
                                                 device.outputLatencyMilliseconds),
                                    juce::dontSendNotification);
        std::optional<std::uint32_t> estimatedFrames;
        if (device.inputLatencyFrames && device.outputLatencyFrames) {
            const auto total = static_cast<std::uint64_t>(*device.inputLatencyFrames) +
                               static_cast<std::uint64_t>(*device.outputLatencyFrames);
            if (total <= std::numeric_limits<std::uint32_t>::max())
                estimatedFrames = static_cast<std::uint32_t>(total);
        }
        monitoringLatencyLabel_.setText(
            latencyText("Monitoring Latency", estimatedFrames,
                        device.estimatedMonitoringLatencyMilliseconds, true),
                                    juce::dontSendNotification);
        const auto placement = application_.recordingPlacementReadModel();
        const auto maximum = static_cast<double>(application_.project().sampleRate().hertz() * 2.0);
        recordingOffset_.setRange(-maximum, maximum, 1.0);
        recordingOffset_.setValue(static_cast<double>(placement.manualOffsetProjectFrames.value),
                                  juce::dontSendNotification);
        juce::String placementText{"Recording Offset: "};
        placementText << placement.manualOffsetProjectFrames.value << " frames | Effective Compensation: "
                      << placement.effectiveCompensationProjectFrames.value << " project frames";
        if (placement.reportedInputLatencyDeviceFrames) {
            placementText << " | Reported Input: "
                          << static_cast<juce::int64>(placement.reportedInputLatencyDeviceFrames->value)
                          << " device frames";
        } else {
            placementText << " | Reported Input: Unknown";
        }
        if (placement.lastCommittedUnappliedEarlyFrames != 0) {
            placementText << " | Last placement clamped at frame 0: "
                          << static_cast<juce::int64>(placement.lastCommittedUnappliedEarlyFrames)
                          << " frames unapplied";
        }
        recordingPlacementLabel_.setText(placementText, juce::dontSendNotification);
    }

    void updateLoopbackControls(transport::PlaybackState playback) {
        const auto loopback = application_.loopbackLatencyReadModel();
        const auto monitoring = application_.inputMonitoringReadModel();
        const auto recording = application_.recordingPhase();
        const auto recordingBusy = recording == audio::RecordingPhase::prepared ||
                                   recording == audio::RecordingPhase::capturing ||
                                   recording == audio::RecordingPhase::finalizing;
        const auto device = application_.deviceLatencyReadModel();
        const auto ready = !loopback.busy() && device.configurationAvailable &&
                           playback == transport::PlaybackState::stopped && !recordingBusy &&
                           !monitoring.enabled && loopbackInput_.getSelectedId() > 0 &&
                           loopbackOutput_.getSelectedId() > 0;
        loopbackInput_.setEnabled(!loopback.busy() && device.configurationAvailable);
        loopbackOutput_.setEnabled(!loopback.busy() && device.configurationAvailable);
        loopbackRun_.setEnabled(ready);
        loopbackCancel_.setEnabled(loopback.busy());
        monitorButton_.setEnabled(!loopback.busy());
        monitorGain_.setEnabled(!loopback.busy());
        recordingOffset_.setEnabled(!loopback.busy());

        const auto& configuration = loopback.configuration;
        juce::String summary{"Loopback Status: "};
        summary << audio::loopbackStatusName(loopback.status)
                << " | Quality: " << static_cast<int>(loopback.validTrials) << "/"
                << static_cast<int>(audio::loopbackTrialCount) << " valid"
                << " | Buffer: " << static_cast<int>(configuration.bufferSizeFrames)
                << " | Rate: " << juce::String(configuration.sampleRateHz, 0) << " Hz";
        if (loopback.sessionId != 0)
            summary << " | Route: Out " << static_cast<int>(configuration.outputChannel + 1U)
                    << " -> In " << static_cast<int>(configuration.inputChannel + 1U);
        if (!loopback.diagnostic.empty()) summary << " | " << loopback.diagnostic;
        loopbackResultLabel_.setText(summary, juce::dontSendNotification);

        const auto as64 = [](std::optional<std::uint32_t> value)
            -> std::optional<std::uint64_t> {
            return value ? std::optional<std::uint64_t>{*value} : std::nullopt;
        };
        juce::String detail{"Reported Input Latency: "};
        detail << loopbackFramesText(as64(configuration.reportedInputFrames),
                                     configuration.sampleRateHz)
               << " | Reported Output Latency: "
               << loopbackFramesText(as64(configuration.reportedOutputFrames),
                                     configuration.sampleRateHz)
               << " | Reported RTT: "
               << loopbackFramesText(configuration.reportedRoundTripFrames,
                                     configuration.sampleRateHz)
               << " | Measured Physical RTT: "
               << loopbackFramesText(loopback.measuredRoundTripFrames,
                                     configuration.sampleRateHz)
               << " | Residual (Measured - Reported): "
               << loopbackSignedFramesText(loopback.residualFrames,
                                           configuration.sampleRateHz)
               << " | Min/Max/Jitter: "
               << loopbackFramesText(loopback.minimumFrames, configuration.sampleRateHz)
               << " / " << loopbackFramesText(loopback.maximumFrames,
                                               configuration.sampleRateHz)
               << " / " << loopbackFramesText(loopback.jitterFrames,
                                               configuration.sampleRateHz);
        loopbackDetailLabel_.setText(detail, juce::dontSendNotification);

        juce::String trials;
        for (std::size_t index = 0; index < loopback.trials.size(); ++index) {
            const auto& trial = loopback.trials[index];
            if (index != 0) trials << "\n";
            trials << "T" << static_cast<int>(index + 1U) << " "
                   << audio::loopbackQualityName(trial.quality)
                   << " | peak " << loopbackPeakText(trial.peak)
                   << " | score " << juce::String(trial.correlation, 3)
                   << " | second " << juce::String(trial.secondCorrelation, 3)
                   << " | ratio " << juce::String(trial.ambiguityRatio, 3)
                   << " | SNR " << loopbackSnrText(trial.signalToNoiseDb)
                   << " | polarity " << (trial.polarityInverted ? "inverted" : "normal")
                   << " | delay " << loopbackFramesText(trial.measuredFrames,
                                                          configuration.sampleRateHz)
                   << " | clipped " << (trial.clipped ? "yes" : "no");
        }
        loopbackTrialsLabel_.setText(trials, juce::dontSendNotification);
    }

    void chooseWav(std::optional<tracks::TrackId> track) {
        if (stale_ || fileChooser_ || projectActions_.busy()) return;
        fileChooser_ = std::make_unique<juce::FileChooser>(
            "Select a WAV file", juce::File{}, "*.wav");
        constexpr auto flags = juce::FileBrowserComponent::openMode |
                               juce::FileBrowserComponent::canSelectFiles;
        juce::Component::SafePointer<AudioStatusComponent> safe{this};
        fileChooser_->launchAsync(flags, [safe, track](const juce::FileChooser& chooser) {
            if (!safe) return;
            const auto file = chooser.getResult();
            if (file != juce::File{}) {
                const auto fullPath = file.getFullPathName();
#if JUCE_WINDOWS
                const std::filesystem::path nativePath{fullPath.toWideCharPointer()};
#else
                const std::filesystem::path nativePath{fullPath.toStdString()};
#endif
                if (track) {
                    safe->dispatch(commands::ImportAudioToTrack{nativePath, *track, {0}});
                } else {
                    safe->dispatch(commands::ImportAudioFile{nativePath, {0}});
                }
            }
            juce::MessageManager::callAsync([safe] {
                if (safe) safe->fileChooser_.reset();
            });
        });
    }

    void chooseProject(bool save) {
        if (save) projectActions_.saveAs();
        else if (sessionAvailable()) projectActions_.open();
    }

    void showResult(const commands::CommandResult& result) {
        resultLabel_.setColour(juce::Label::textColourId,result.status==commands::CommandStatus::accepted ?
            juce::Colour{0xff89d7ca}:juce::Colour{0xffffa69f});
        const auto prefix = result.status == commands::CommandStatus::accepted
                                ? juce::String{"OK: "}
                                : juce::String{"Error: "};
        const auto message = result.message.empty()
            ? persistence::codeName(result.persistence.code)
            : result.message.c_str();
        resultLabel_.setText(prefix + juce::String(message), juce::dontSendNotification);
    }

    void dispatch(const commands::Command& command) {
        if (stale_) return;
        if (std::holds_alternative<commands::SaveProject>(command)) {
            projectActions_.save();
            return;
        }
        const bool barrier = std::holds_alternative<commands::AddBus>(command) ||
            std::holds_alternative<commands::ImportAudioFile>(command) ||
            std::holds_alternative<commands::ImportAudioToTrack>(command) ||
            std::visit([](const auto& value) {
                using T = std::decay_t<decltype(value)>;
                return std::is_same_v<T,commands::SetTrackGain> || std::is_same_v<T,commands::SetTrackPan> ||
                    std::is_same_v<T,commands::SetTrackMute> || std::is_same_v<T,commands::SetTrackSolo> ||
                    std::is_same_v<T,commands::SetMasterGain> || std::is_same_v<T,commands::SetBusGain> ||
                    std::is_same_v<T,commands::SetBusPan> || std::is_same_v<T,commands::SetBusMute> ||
                    std::is_same_v<T,commands::SetBusSolo> || std::is_same_v<T,commands::SetBusOutputDestination> ||
                    std::is_same_v<T,commands::SetTrackOutputDestination> || std::is_same_v<T,commands::AddTrackSend> ||
                    std::is_same_v<T,commands::AddBusSend> || std::is_same_v<T,commands::RemoveSend> ||
                    std::is_same_v<T,commands::SetSendLevel> || std::is_same_v<T,commands::SetSendMute>;
            },command);
        if (barrier && (application_.canUndo() || application_.canRedo()) &&
            allowedRevision_!=application_.timelineRevision()) {
            if (confirming_) return;
            confirming_=true;
            const auto revision=application_.timelineRevision();
            juce::Component::SafePointer<AudioStatusComponent> safe{this};
            juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::WarningIcon,
                "This operation clears Undo and Redo",
                "The audio files will stay intact. Continue with this change and clear edit history?",
                "Apply change","Cancel",this,juce::ModalCallbackFunction::create([safe,command,revision](int result){
                    if(!safe) return;
                    safe->confirming_=false;
                    if(result==1 && !safe->stale_ && revision==safe->application_.timelineRevision()) {
                        safe->allowedRevision_=revision;
                        safe->dispatch(command);
                        if (safe) safe->allowedRevision_.reset();
                    }
                }));
            return;
        }
        const auto transportBefore = application_.transport();
        const auto result = dispatcher_.dispatch(command);
        if (std::holds_alternative<commands::Stop>(command))
            timeline_.stopCommandCompleted(transportBefore, result);
        timeline_.refreshModel(false);
        updateHistoryControls();
        showResult(result);
    }

    commands::ICommandDispatcher& dispatcher_;
    application::DawApplication& application_;
    StudioStyle style_;
    SessionInspector inspector_;
    juce::TextButton inspect_{"Inspector"}, pluginButton_{"Plugins"};
    std::unique_ptr<ExternalPluginWindow> external_;
    juce::Label statusLabel_, transportLabel_, meterLabel_, inputMeterLabel_, resultLabel_;
    juce::Label inputLatencyLabel_, outputLatencyLabel_, monitoringLatencyLabel_, recordingPlacementLabel_;
    juce::Label loopbackInstructionLabel_, loopbackResultLabel_, loopbackDetailLabel_,
        loopbackTrialsLabel_;
    TimelineComponent timeline_;
    MixerPanel mixer_;
    juce::TextButton create_{"New"}, recover_{"Recover"}, exportButton_{"Export"}, midiButton_{"MIDI"};
    std::unique_ptr<InsertWindow> inserts_;
    std::unique_ptr<ExportWindow> exports_;
    std::unique_ptr<MidiEditorWindow> midi_;
    juce::TextButton mixerButton_{"Mixer"}, detailsButton_{"Diagnostics"}, addAux_{"+ Aux"};
    juce::Label brand_,projectName_;
    juce::TextEditor bpm_,bar_,signature_;
    juce::TextButton importButton_{"Import WAV..."};
    juce::TextButton addMonoTrack_{"+ Mono"};
    juce::TextButton addStereoTrack_{"+ Stereo"};
    juce::TextButton deleteTrack_{"Delete Track"};
    juce::TextButton moveTrackUp_{"Up"};
    juce::TextButton moveTrackDown_{"Down"};
    juce::TextButton playButton_{"Play"}, pauseButton_{"Pause"}, stopButton_{"Stop"};
    juce::TextButton duplicateTrack_{"Copy track"},punch_{"Punch range"};
    juce::TextButton armSecond_{"Arm 2"};
    juce::TextButton armButton_{"Arm Track"}, recordButton_{"Record"};
    juce::TextButton undoButton_{"Undo"}, redoButton_{"Redo"};
    juce::TextButton saveButton_{"Save"}, saveAsButton_{"Save As..."};
    juce::TextButton loadProjectButton_{"Open"};
    juce::TextButton tempo100_{"Set start BPM"};
    juce::TextButton tempoChange_{"BPM at bar"};
    juce::TextButton signatureChange_{"Meter at bar"};
    juce::TextEditor startBar_, endBar_;
    juce::Label startBarLabel_, endBarLabel_;
    juce::TextButton applyLoop_{"Set loop"};
    juce::ToggleButton loopEnabled_{"Enable Loop"};
    juce::ToggleButton metronomeEnabled_{"Metronome"};
    juce::Slider metronomeLevel_{juce::Slider::LinearHorizontal,
                                 juce::Slider::TextBoxRight};
    juce::ToggleButton monitorButton_{"Monitor OFF"};
    juce::Slider monitorGain_{juce::Slider::LinearHorizontal,
                              juce::Slider::TextBoxRight};
    juce::Slider recordingOffset_{juce::Slider::LinearHorizontal,
                                  juce::Slider::TextBoxRight};
    juce::TextButton audioSettingsButton_{"Audio setup"};
    std::unique_ptr<AudioSettingsWindow> audioSettingsWindow_;
    juce::ComboBox loopbackInput_, loopbackOutput_;
    juce::TextButton loopbackRun_{"Run Test"}, loopbackCancel_{"Cancel"};
    std::vector<std::string> displayedInputChannels_, displayedOutputChannels_;
    float inputPeakLeft_{};
    float inputPeakRight_{};
    audio::RecordingPhase displayedRecordingPhase_{audio::RecordingPhase::idle};
    std::unique_ptr<juce::FileChooser> fileChooser_;
    std::uint64_t locatorRevision_{UINT64_MAX};
    juce::String appliedRange_;
    bool stale_{},confirming_{};
    std::optional<std::uint64_t> allowedRevision_;
    ProjectActions projectActions_{dispatcher_, application_,
        [this](const auto& result) { showResult(result); },
        [this] {
            stale_=true;
            setEnabled(false);
            if (inserts_) inserts_->setVisible(false);
            if (audioSettingsWindow_) audioSettingsWindow_->setVisible(false);
            if (external_) external_->setVisible(false);
            if (documentLoaded) documentLoaded();
        }};
};

bool checkDesktopViews(commands::ICommandDispatcher& dispatcher,
                       application::DawApplication& app, const juce::File& directory) {
    AudioStatusComponent panel{dispatcher,app};
    return panel.checkViews(directory);
}

MainWindow::MainWindow(const audio::AudioDeviceState& initialAudioState,
                       commands::ICommandDispatcher& commandDispatcher,
                       application::DawApplication& application)
    : DocumentWindow("VitaDAW", juce::Colour{0xff17191d},
                     DocumentWindow::allButtons),
      dispatcher_(commandDispatcher), application_(application),
      audioState_(initialAudioState) {
    setUsingNativeTitleBar(true);
    content_ = new AudioStatusComponent(dispatcher_, application_);
    content_->documentLoaded = [this] { rebuildPending_ = true; };
    content_->setAudioDeviceState(initialAudioState);
    setContentOwned(content_, true);
    setResizeLimits(1110,630,8192,8192);
    if (juce::Desktop::getInstance().getDisplays().getPrimaryDisplay()) centreWithSize(1250, 758);
    else setBounds(0,0,1250,758);
    setResizable(true, false);
    setVisible(true);
}

void MainWindow::closeButtonPressed() { content_->requestQuit(); }
void MainWindow::newProject() { content_->newProject(); }
void MainWindow::recoverProject() { content_->recoverProject(); }

void MainWindow::setAudioDeviceState(const audio::AudioDeviceState& state) {
    audioState_ = state;
    content_->setAudioDeviceState(state);
}

void MainWindow::setTransportState(const transport::TransportState& state,
                                   timeline::SampleRate projectSampleRate) {
    if (rebuildPending_) {
        auto next = std::make_unique<AudioStatusComponent>(dispatcher_, application_);
        next->documentLoaded = [this] { rebuildPending_ = true; };
        next->setAudioDeviceState(audioState_);
        content_ = next.get();
        setContentOwned(next.release(), false);
        rebuildPending_ = false;
    }
    content_->setTransportState(state, projectSampleRate);
    content_->serviceAutosave(autosave_);
}

void MainWindow::setMeterState(const mixer::MeterSnapshot& meters) {
    content_->setMeterState(meters);
}

} // namespace vitadaw::platform::juce_adapter
