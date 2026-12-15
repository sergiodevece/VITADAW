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
#include "vitadaw/platform/juce/ChannelInspector.h"
#include "vitadaw/platform/juce/SuiteBrowser.h"
#include "vitadaw/platform/juce/AutomationLane.h"
#include <algorithm>
#include "vitadaw/platform/juce/RecordingRecoveryDialog.h"
#include "vitadaw/platform/juce/StudioDemo.h"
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

class AudioStatusComponent final : public juce::Component, public juce::FileDragAndDropTarget {
public:
    std::function<void()> documentLoaded;

    bool mayOpenDialogs() {
        if(application::closeAction(application_.recordingPhase(),false)!=application::CloseAction::waitForRecording)
            return true;
        showResult({commands::CommandStatus::rejected,"Finish the take with Stop before opening a dialog."});
        return false;
    }
    bool sessionAvailable() {
        if(!mayOpenDialogs())return false;
        if (stale_ || projectActions_.busy() || captureRecovery_.busy() || fileChooser_) return false;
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
        application_.enableStudioMixHistory();
        setLookAndFeel(&style_);
        setWantsKeyboardFocus(true);
        addChildComponent(inspector_);
        addAndMakeVisible(inspect_);
        addAndMakeVisible(pluginButton_);
        for(juce::Component* c:std::initializer_list<juce::Component*>{&channel_,&browser_,&automation_,&counter_,&levels_,
               &fileMenu_,&trackMenu_,&back_,&browseButton_,&arrangeButton_,&laneButton_,&tempoButton_,&inputButton_})
            addAndMakeVisible(c);
        for(auto* b:{&inspect_,&browseButton_,&laneButton_,&tempoButton_,&inputButton_}) {
            b->setClickingTogglesState(true);b->onClick=[this]{resized();};
        }
        inspect_.setToggleState(true,juce::dontSendNotification);
        inspect_.onClick=[this]{
            wantsInspector_=inspect_.getToggleState();
            if(inspect_.getToggleState()&&getWidth()<1180)browseButton_.setToggleState(false,juce::dontSendNotification);
            switchMode(0);
        };
        browseButton_.onClick=[this]{
            if(browseButton_.getToggleState()){
                if(getWidth()<1180)inspect_.setToggleState(false,juce::dontSendNotification);
                if(workspace_>1)switchMode(0);
            }
            resized();
        };
        for(auto* b:{&inspect_,&browseButton_,&laneButton_,&arrangeButton_,&mixerButton_,&midiButton_,&pluginButton_,&tempoButton_,&inputButton_})
            b->setComponentID("nav");
        inspect_.setTooltip("Return to Arrange and edit the selected channel   I");
        laneButton_.onClick=[this]{
            if(laneButton_.getToggleState())switchMode(0);
            resized();
        };
        tempoButton_.onClick=[this]{inputButton_.setToggleState(false,juce::dontSendNotification);resized();};
        inputButton_.onClick=[this]{tempoButton_.setToggleState(false,juce::dontSendNotification);resized();};
        arrangeButton_.setToggleState(true,juce::dontSendNotification);
        arrangeButton_.onClick=[this]{switchMode(0);};
        fileMenu_.onClick=[this]{projectMenu();};
        trackMenu_.onClick=[this]{trackMenu();};
        back_.onClick=[this]{dispatch(commands::GoToStart{});};
        channel_.issue=[this](const auto& c){dispatch(c);};
        channel_.warn=[this](juce::String t){showResult({commands::CommandStatus::rejected,t.toStdString()});};
        channel_.openRack=[this](tracks::TrackId id){mixer_.editInserts(id);};
        mixer_.focusTrack=[this](tracks::TrackId id){timeline_.selectTrack(id);};
        mixer_.selectedTrack=[this]{return timeline_.selectedTrackId();};
        mixer_.editMonitorFX=[this]{pluginButton_.triggerClick();};
        mixer_.editAutomation=[this](tracks::TrackId id){
            timeline_.selectTrack(id);laneButton_.setToggleState(true,juce::dontSendNotification);switchMode(0);
        };
        automation_.commandCompleted=[this](const commands::CommandResult& r){
            showResult(r);timeline_.refreshModel(false);updateHistoryControls();channel_.refresh();
        };
        timeline_.selectionChanged=[this]{channel_.refresh();refreshLane();};
        browser_.external=[this](juce::File file){
            if(!pluginButton_.isEnabled())return;
            pluginButton_.onClick();
            if(external_&&external_->isVisible()&&!external_->isBusy()&&file!=juce::File{})
                external_->selectBundle(file);
        };
        browser_.native=[this](int kind){
            const auto id=timeline_.selectedTrackId();
            if(!id)return showResult({commands::CommandStatus::rejected,"Select an audio track to insert an effect."});
            const auto* chain=console::chainFor(application_,*id);
            if(!chain || !console::canAddInsert(chain->processors.size()))
                return showResult({commands::CommandStatus::rejected,"Insert chain full. Existing inserts are preserved."});
            dispatch(commands::AddProcessor{*id,{kind==1?processors::gainer80Type:processors::labTType}});
        };
        for(auto* b:std::initializer_list<juce::Button*>{&fileMenu_,&trackMenu_,&inspect_,&mixerButton_,&arrangeButton_,&browseButton_,&laneButton_,
                &tempoButton_,&inputButton_,&pluginButton_,&audioSettingsButton_,&exportButton_,&midiButton_})
            b->setMouseClickGrabsKeyboardFocus(false);
        bpm_.setTooltip("Initial tempo. In Tempo map, Return edits the chosen event bar.");
        signature_.setTooltip("Initial meter. In Tempo map, Return edits the chosen event bar.");
        bpm_.onReturnKey=[this]{
            if(tempo100_.isEnabled()) {
                if(tempoButton_.getToggleState())tempoChange_.onClick();
                else tempo100_.onClick();
            }
            bpm_.giveAwayKeyboardFocus();
        };
        signature_.onReturnKey=[this]{
            if(signatureChange_.isEnabled()){if(!tempoButton_.getToggleState())bar_.setText("1",false);signatureChange_.onClick();}
            signature_.giveAwayKeyboardFocus();
        };
        for(auto* e:{&startBar_,&endBar_}){
            e->setJustification(juce::Justification::centred);e->setSelectAllWhenFocused(true);
            e->setTooltip("Cycle locators, in bars. Press Return to set both.");
            e->onReturnKey=[this,e]{if(applyLoop_.isEnabled())applyLoop_.onClick();e->giveAwayKeyboardFocus();};
        }
        for(auto* e:{&bpm_,&bar_,&signature_})e->setSelectAllWhenFocused(true);
        mixerButton_.setTooltip("Show or hide console   X");
        laneButton_.setTooltip("Show or hide automation   A");browseButton_.setTooltip("Audio Pro and plug-ins   B");
        exportButton_.setTooltip("Export audio   Cmd E");audioSettingsButton_.setTooltip("Audio device and buffer");
        projectName_.setMinimumHorizontalScale(.85f);
        resultLabel_.setMinimumHorizontalScale(.9f);
        pluginButton_.onClick=[this] {
            const auto track=timeline_.selectedTrackId();
            openExternal(track ? processors::InsertTarget{*track} : processors::InsertTarget{processors::MasterTarget{}});
        };
        channel_.editInstance=mixer_.editInstance=[this](processors::InsertTarget destination,
                                                        processors::ProcessorInstanceId id) {
            if(!mayOpenDialogs()) return;
            if (!id.isValid()) return openExternal(destination);
            const auto* chain=console::chainFor(application_,destination);
            if (!chain || !console::insertIndex(*chain,id)) return;
            const auto* slot=application_.project().findProcessor(id);
            if (!slot) return;
            if (slot->type.identifier==processors::externalEffectType) {
                if (ExternalPluginWindow::insertIsLive(id)) {
                    if(!ExternalPluginWindow::showInsertEditor(id))
                        showResult({commands::CommandStatus::rejected,"This plug-in has no accessible editor"});
                } else openExternal(destination,slot);
                return;
            }
            inserts_=std::make_unique<InsertWindow>(dispatcher_,application_,destination,id);
            inserts_->setLookAndFeel(&style_);
        };
        playButton_.setColour(juce::TextButton::buttonColourId,juce::Colour{0xff206056});
        exportButton_.setColour(juce::TextButton::buttonColourId,juce::Colour{0xff30557b});
        resultLabel_.setColour(juce::Label::textColourId,juce::Colour{0xff89d7ca});
        for (auto* b:{&create_,&recover_,&exportButton_,&midiButton_}) addAndMakeVisible(*b);
        create_.onClick=[this] {newProject();};
        recover_.onClick=[this] {recoverProject();};
        exportButton_.onClick=[this] {
            if (stale_ || projectActions_.busy() || captureRecovery_.busy() || fileChooser_) return;
            if (exports_ && exports_->isVisible()) exports_->toFront(true);
            else exports_=std::make_unique<ExportWindow>(application_,timeline_.selectedTimeRange());
        };
        midiButton_.onClick=[this] {
            if (!sessionAvailable()) return;
            midi_=std::make_unique<MidiEditorWindow>(dispatcher_,application_,timeline_.selectedTrackId());
            midi_->setLookAndFeel(&style_);
            midi_->trackPrinted=[this] {timeline_.refreshModel(false); updateHistoryControls();};
        };
        timeline_.openMidiEditor=[this](tracks::TrackId id) {
            if (timeline_.selectedTrackId()==id && midiButton_.isEnabled()) midiButton_.onClick();
        };
        mixer_.editInserts=[this](processors::InsertTarget destination) {
            if(!mayOpenDialogs())return;
            inserts_=std::make_unique<InsertWindow>(dispatcher_,application_,destination);
            inserts_->setLookAndFeel(&style_);
        };
        brand_.setText("VitaDAW", juce::dontSendNotification);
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
        mixerButton_.onClick=[this]{switchMode(mixerButton_.getToggleState()?0:1);};
        detailsButton_.onClick=[this]{switchMode(detailsButton_.getToggleState()?0:2);};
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
            if(!mayOpenDialogs())return;
            audioSettingsWindow_ = std::make_unique<AudioSettingsWindow>(dispatcher_, application_);
            audioSettingsWindow_->setLookAndFeel(&style_);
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
        punch_.onClick=[this] {
            if(!checkLocators())return;
            dispatch(commands::Record{true});
        };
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
        startBar_.setText("1", false);
        endBar_.setText("5", false);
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
            if(loopEnabled_.getToggleState()&&application_.project().loopRange()&&!checkLocators()){
                loopEnabled_.setToggleState(application_.loopEnabled(),juce::dontSendNotification);return;
            }
            if(loopEnabled_.getToggleState()&&!application_.project().loopRange()) {
                applyLoop_.onClick();
                if(!application_.project().loopRange()){loopEnabled_.setToggleState(false,juce::dontSendNotification);return;}
            }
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
        for (auto* button : std::initializer_list<juce::Component*>{&playButton_, &pauseButton_, &stopButton_, &undoButton_, &redoButton_,
                             &saveButton_, &saveAsButton_, &loadProjectButton_})
            addAndMakeVisible(*button);
        addAndMakeVisible(armButton_);
        addAndMakeVisible(recordButton_);
        updateHistoryControls();
        setSize(1250,730);
        if(!application_.project().tracks().empty()){
            timeline_.selectTrack(application_.project().tracks().front().id);timeline_.fitSession();
        }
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
        if(!addMonoTrack_.isVisible()||!addMonoTrack_.isEnabled())return false;
        addMonoTrack_.onClick();
        if(timeline_.selectedTrackId()!=application_.project().tracks().front().id)return false;
        addStereoTrack_.onClick();
        const auto testTrack=application_.project().tracks().back().id;
        if(timeline_.selectedTrackId()!=testTrack)return false;
        timeline_.selectTrack(application_.project().tracks().front().id);
        duplicateTrack_.onClick();
        if(application_.project().tracks().size()!=3 ||
           timeline_.selectedTrackId()!=application_.project().tracks()[1].id ||
           timeline_.selectedTrackId()==testTrack)return false;
        undoButton_.onClick();
        if(application_.project().tracks().size()!=2||application_.project().tracks().back().id!=testTrack)return false;
        std::cerr<<"PASS duplicate non-final track selects its copy and leaves the next track intact"<<std::endl;
        switchMode(1);
        if(!addAux_.isVisible()||addMonoTrack_.isVisible())return false;
        addAux_.onClick();
        if(application_.project().routing().buses().size()!=1)return false;
        undoButton_.onClick();
        if(!application_.project().routing().buses().empty())return false;
        redoButton_.onClick();
        if(application_.project().routing().buses().size()!=1)return false;
        dispatch(commands::SetTrackGain{testTrack,{-3}});
        undoButton_.onClick();
        if(application_.project().findTrack(testTrack)->mix.gain.value!=0)return false;
        std::cerr<<"PASS add mono and stereo, linked selection, direct aux, undo/redo and reversible fader"<<std::endl;
        switchMode(0);
        // Direct fixture setup must not answer a user-facing confirmation.

        if (application_.project().tracks().size()!=2 ||
            application_.project().routing().buses().size()!=1) return false;
        if (!checkDiagnosticSession(application_,dispatcher_,destination)) return false;
        return viewWorkspace(destination);
    }
    bool viewWorkspace(const juce::File& destination) {
        auto image=[&](juce::Image img, const char* name) {
            const auto file = destination.getChildFile(name);
            if(!img.isValid()||file.exists())return false;
            auto out=file.createOutputStream();
            if(!out||!juce::PNGImageFormat{}.writeImageToStream(img,*out))return false;
            out->flush();return out->getStatus().wasOk();
        };
        auto snap=[&](const char* name){
            setTransportState(application_.transport(),application_.project().sampleRate());
            setMeterState(application_.meterSnapshot());
            return image(createComponentSnapshot(getLocalBounds()),name);
        };
        auto panel=[&](juce::Component& c,int w,int h,const char* name){
            c.setLookAndFeel(&style_);c.setSize(w,h);
            const auto ok=image(c.createComponentSnapshot(c.getLocalBounds()),name);
            c.setLookAndFeel(nullptr);return ok;
        };
        timeline_.refreshModel(true);
        const auto id=application_.project().tracks().front().id;
        timeline_.selectTrack(id);
        setSize(1392,808);
        wantsInspector_=false;switchMode(0);timeline_.fitSession();
        if(!snap("session.png"))return false;
        wantsInspector_=true;inspect_.setToggleState(true,juce::dontSendNotification);
        resized();timeline_.fitSession();
        // Exercise the real hit test. Keep screenshots representative of a selected region.
        auto selectRegion=[this](float x,float y){
            const auto time=juce::Time::getCurrentTime();
            auto pt=juce::Point<float>{x,y};
            auto ev=juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),pt,
                juce::ModifierKeys::leftButtonModifier,1,0,0,0,0,&timeline_,&timeline_,time,pt,time,1,false);
            timeline_.mouseDown(ev);timeline_.mouseUp(ev);
        };
        selectRegion(315,120);
        if(!channel_.isVisible()||!timeline_.selectedRegion()||!snap("inspector.png"))return false;
        if(application_.project().tracks().size()==2) {
            const auto oldRange=application_.project().loopRange();
            startBar_.setText("5",false);endBar_.setText("7",false);
            if(!locatorsPending())return false;
            punch_.onClick();
            if(!resultLabel_.getText().contains("Locators not applied"))return false;
            loopEnabled_.setToggleState(true,juce::dontSendNotification);
            loopEnabled_.onClick();
            if(application_.loopEnabled()||application_.project().loopRange()!=oldRange)return false;
            startBar_.setText(displayedIn_,false);endBar_.setText(displayedOut_,false);
            std::cerr<<"PASS pending locators cannot arm punch or activate a stale cycle"<<std::endl;
            const auto& second=application_.project().tracks()[1];
            const auto clip=second.clips.front().id;
            dispatch(commands::MoveClip{clip,{48001}});
            selectRegion(407,217);
            const auto* region=timeline_.selectedRegion();
            if(!region||region->id!=clip||region->projectStart.value!=48001)return false;
            const auto revision=application_.timelineRevision();
            int checks{};
            for(auto* child:channel_.getChildren()) {
                auto* field=dynamic_cast<juce::TextEditor*>(child);
                if(field&&field->isVisible()&&field->onReturnKey) { field->onReturnKey();++checks; }
            }
            if(checks!=4||application_.timelineRevision()!=revision)return false;
            dispatch(commands::Undo{});
            if(application_.project().tracks()[1].clips.front().projectStart.value!=24000)return false;
            std::cerr<<"PASS inspector preserves frame 48001 and edit revision on Return in all four fields"<<std::endl;
            selectRegion(315,120);
        }
        laneButton_.setToggleState(true,juce::dontSendNotification);resized();
        if(!automation_.isVisible()||!snap("automation.png"))return false;
        laneButton_.setToggleState(false,juce::dontSendNotification);
        browseButton_.setToggleState(true,juce::dontSendNotification);
        resized();timeline_.fitSession();
        if(!browser_.isVisible()||!snap("browser.png"))return false;
        setSize(1110,630);timeline_.fitSession();
        if(!snap("compact.png"))return false;
        setSize(1300,740);wantsInspector_=true;
        browseButton_.setToggleState(false,juce::dontSendNotification);
        switchMode(1);
        if(!mixer_.isVisible()||!snap("mixer.png"))return false;
        switchMode(2);
        if(!loopbackRun_.isVisible()||!snap("diagnostics.png"))return false;
        switchMode(3);if(!snap("report.png"))return false;
        switchMode(0);
        AudioSettingsComponent audioSettings(dispatcher_,application_);
        ExportPanel exportView(application_);
        InsertPanel rack(dispatcher_,application_,id);
        if(!panel(audioSettings,780,300,"audio.png")||
           !panel(exportView,626,568,"export.png")||
           !panel(rack,750,572,"inserts.png")||
           !image(MidiEditorWindow::diagnosticView(dispatcher_,application_),"midi.png")||
           !image(ExternalPluginWindow::diagnosticView(),"external.png"))return false;
        if(application_.project().tracks().size()>1){
            InsertPanel other(dispatcher_,application_,application_.project().tracks()[1].id);
            if(!panel(other,750,572,"inserts-2.png"))return false;
        }
        return true;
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
                startBar_.setTextToShowWhenEmpty("Beat",studio::soft);
                endBar_.setTextToShowWhenEmpty("Beat",studio::soft);
            }
            displayedIn_=startBar_.getText();displayedOut_=endBar_.getText();
        }
        const bool changed=locatorsPending();
        for(auto* e:{&startBar_,&endBar_}){
            const auto c=changed?studio::gold:studio::foreground;
            if(e->findColour(juce::TextEditor::textColourId)!=c) {
                e->setColour(juce::TextEditor::textColourId,c);e->applyColourToAllText(c,true);
            }
        }
        if (appliedRange_.isNotEmpty()) text<<appliedRange_;
        juce::String bars{"-"};
        if(musicalPosition) {
            const auto& at=musicalPosition.value;
            bars=juce::String(at.bar.value+1)+"   "+juce::String(at.beat.value+1)+"   "+
                 juce::String((at.tick.value*960)/musical::ppq).paddedLeft('0',3);
        }
        playButton_.setToggleState(state.playback==transport::PlaybackState::playing,juce::dontSendNotification);
        pauseButton_.setToggleState(state.playback==transport::PlaybackState::paused,juce::dontSendNotification);
        // Display the initial tempo and meter outside the indexed map editor.
        if(!bpm_.hasKeyboardFocus(true)&&!tempoButton_.getToggleState()) {
            const auto event=application_.musicalTime().tempoAt(timeline::ProjectFramePosition{0});
            if(event) {
                auto value=juce::String(event.value.value,2);
                if(value!=bpm_.getText())bpm_.setText(value,false);
            }
        }
        if(musicalPosition && !signature_.hasKeyboardFocus(true)&&!tempoButton_.getToggleState()){
            const auto& map=application_.project().musicalTime().signatures.events;
            auto sig=map.front().signature;

            const auto label=juce::String(sig.numerator)+"/"+juce::String(sig.denominator);
            if(label!=signature_.getText())signature_.setText(label,false);
        }
        transportLabel_.setText(text,juce::dontSendNotification);
        for (auto* button : {&tempo100_, &tempoChange_, &signatureChange_})
            button->setEnabled(state.playback == transport::PlaybackState::stopped);
        const auto stopped = state.playback == transport::PlaybackState::stopped;
        const auto recordingPhase = application_.recordingPhase();
        const auto recordingCanStop = recordingPhase == audio::RecordingPhase::prepared ||
                                      recordingPhase == audio::RecordingPhase::capturing;
        const auto recordingBusy = recordingCanStop ||
                                   recordingPhase == audio::RecordingPhase::finalizing;
        counter_.update(bars,positionText(position),recordingBusy);
        recordButton_.setToggleState(recordingBusy,juce::dontSendNotification);
        back_.setEnabled(!recordingBusy);
        for(auto* c:std::initializer_list<juce::Component*>{&fileMenu_,&trackMenu_,&saveButton_,&audioSettingsButton_,&saveAsButton_,&loadProjectButton_})
            c->setEnabled(!recordingBusy);
        if(audioSettingsWindow_)audioSettingsWindow_->setEnabled(!recordingBusy);
        if(external_)external_->setEnabled(!recordingBusy);
        if(inserts_)inserts_->setEnabled(!recordingBusy);
        const auto selected = timeline_.selectedTrackId();
        const auto armed = application_.armedTrack();
        armButton_.setButtonText(armed && selected == armed ? "Disarm 1" : "Arm 1");
        const auto second = application_.secondArmedTrack();
        armSecond_.setButtonText(second && selected == second ? "Disarm 2" : "Arm 2");
        armSecond_.setEnabled(stopped && !recordingBusy && armed && selected && selected!=armed);
        if (second && armed) {
            const auto bytes=application_.activeMediaBytes();
            constexpr std::size_t budget=1024U*1024U*1024U;
            const auto rate=application_.deviceLatencyReadModel().sampleRateHz;
            text << "   |   Dual mono playback";
            if (rate>0) text << "   /   RAM limit ~" << juce::String(static_cast<double>(
                budget-std::min(bytes,budget))/8.0/rate,0) << " s";
            transportLabel_.setText(text,juce::dontSendNotification);
        }
        armButton_.setEnabled(stopped && !recordingBusy && selected.has_value());
        recordButton_.setButtonText(recordingCanStop ? "Stop Record" : "Record");
        recordButton_.setEnabled(recordingCanStop ||
                                 (!recordingBusy && stopped && armed.has_value()&&!captureRecovery_.busy()&&!projectActions_.busy()));
        recordButton_.setColour(juce::TextButton::buttonColourId,
                                recordingBusy ? juce::Colours::darkred
                                              : juce::Colour{0xff9d2028});
        if (recordingPhase != displayedRecordingPhase_) {
            displayedRecordingPhase_ = recordingPhase;
            if (recordingPhase == audio::RecordingPhase::failed) {
                const auto& error=application_.recordingError();
                showResult({commands::CommandStatus::rejected,error.empty() ?
                    std::string{"Recording failed. Check the Audio folder before retrying."}:std::string{error}});
            } else if (recordingPhase == audio::RecordingPhase::complete) {
                std::string text="Recording committed";
                if(!application_.recordingError().empty())text+="   /   "+std::string(application_.recordingError());
                showResult({commands::CommandStatus::accepted,std::move(text)});
            }
            // On capture, keep the engine's recovery warning or punch stop instruction
            // shown by dispatch(). Phase changes must not mask that information.
        }
        const bool editable = (stopped || application_.liveEditingSupported()) && !recordingBusy;
        duplicateTrack_.setEnabled(selected && editable);
        punch_.setEnabled(!captureRecovery_.busy()&&!projectActions_.busy()&&stopped && !recordingBusy && armed && !application_.loopEnabled());
        pluginButton_.setEnabled(editable);
        midiButton_.setEnabled(editable);
        exportButton_.setEnabled(stopped && !recordingBusy);
        create_.setEnabled(stopped && !recordingBusy);
        recover_.setEnabled(stopped && !recordingBusy);
        addAux_.setEnabled(editable);
        addMonoTrack_.setEnabled(editable);
        addStereoTrack_.setEnabled(editable);
        deleteTrack_.setEnabled(editable);
        importButton_.setEnabled(editable);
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
        channel_.refresh();refreshLane();
        if(inspector_.isVisible())inspector_.refresh(application_,timeline_.selectedTrackId());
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
        statusLabel_.setTooltip(text);
        if(state.status==audio::AudioDeviceStatus::error)
            showResult({commands::CommandStatus::rejected,text.toStdString()});
    }

    void setMeterState(const mixer::MeterSnapshot& meters) {
        mixer_.update(meters);
        levels_.update({inputPeakLeft_,inputPeakRight_},meters.master);
        inspector_.refresh(application_,timeline_.selectedTrackId());
        const auto& session=application_.session();
        const auto title=session.projectFilePath.empty() ? juce::String("Untitled") :
            juce::String(session.projectFilePath.stem().string());
        projectName_.setTooltip(session.projectFilePath.empty()?"New session":juce::String(session.projectFilePath.string()));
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

    void switchMode(int m) {
        workspace_=m;
        if(m==0)inspect_.setToggleState(wantsInspector_,juce::dontSendNotification);
        else inspect_.setToggleState(false,juce::dontSendNotification);
        arrangeButton_.setToggleState(m==0,juce::dontSendNotification);
        mixerButton_.setToggleState(m==1,juce::dontSendNotification);
        detailsButton_.setToggleState(m==2,juce::dontSendNotification);
        resized();
        if (isShowing()&&m==0) timeline_.grabKeyboardFocus();
    }
    bool locatorsPending() const {
        return displayedIn_!=startBar_.getText()||displayedOut_!=endBar_.getText();
    }
    bool checkLocators() {
        if(!locatorsPending() && locatorRevision_==application_.musicalRevision())return true;
        showResult({commands::CommandStatus::rejected,"Locators not applied. Press Return in IN or OUT first."});
        return false;
    }
    void refreshLane(){
        if(automation_.isVisible())automation_.refresh(timeline_.selectedTrackId());
    }
    void projectMenu(){
        juce::PopupMenu m;
        m.addSectionHeader("Session");
        m.addItem(1,"New project                  Cmd N",create_.isEnabled());
        m.addItem(2,"Open...                         Cmd O");
        m.addItem(3,"Save                              Cmd S");
        m.addItem(4,"Save as...          Shift Cmd S");
        m.addItem(5,"Save copy with audio...",create_.isEnabled());
        m.addItem(6,"Recover autosave...",recover_.isEnabled());
        m.addItem(11,"Recover interrupted take...",recover_.isEnabled());
        m.addItem(12,"Browse saved takes...",recover_.isEnabled());
        m.addSeparator();
        m.addItem(7,"Session report",true,workspace_==3);
        m.addItem(8,"Device diagnostics",true,workspace_==2);
        m.addItem(9,"Audio settings...");
        m.addItem(10,"Show project in Finder",!application_.session().projectFilePath.empty());
        m.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(fileMenu_),
         [self=juce::Component::SafePointer<AudioStatusComponent>{this}](int r){
            if(!self||!r||!self->sessionAvailable())return;
            switch(r){
                case 1:self->newProject();break;
                case 2:self->chooseProject(false);break;
                case 3:self->projectActions_.save();break;
                case 4:self->projectActions_.saveAs();break;
                case 5:self->projectActions_.savePortableCopy();break;
                case 6:self->recoverProject();break;
                case 11:case 12:{
                    if(!self->recover_.isEnabled())break;
                    const auto& p=self->application_.session().projectFilePath;
                    juce::File folder;
                    if(!p.empty())folder=juce::File{juce::String{(p.parent_path()/(p.stem().string()+" Audio")).string()}};
                    if(r==11)self->captureRecovery_.open(folder);
                    else self->captureRecovery_.browseTakes(folder);
                    break;
                }
                case 7:self->switchMode(self->workspace_==3?0:3);break;
                case 8:self->switchMode(self->workspace_==2?0:2);break;
                case 9:self->audioSettingsButton_.triggerClick();break;
                case 10:if(!self->application_.session().projectFilePath.empty())
                    juce::File{juce::String(self->application_.session().projectFilePath.string())}.revealToUser();
                    break;
            }
        });
    }
    void trackMenu(){
        juce::PopupMenu m;
        const auto id=timeline_.selectedTrackId();
        m.addItem(1,"Add mono track",addMonoTrack_.isEnabled());
        m.addItem(2,"Add stereo track",addStereoTrack_.isEnabled());
        m.addItem(3,"Add auxiliary bus",addMonoTrack_.isEnabled());
        m.addItem(4,"Import WAV on new track...",importButton_.isEnabled());
        m.addSeparator();
        m.addItem(5,"Duplicate track",duplicateTrack_.isEnabled());
        m.addItem(6,"Move track up",id.has_value()&&duplicateTrack_.isEnabled());
        m.addItem(7,"Move track down",id.has_value()&&duplicateTrack_.isEnabled());
        m.addItem(8,"Delete track",id.has_value()&&deleteTrack_.isEnabled());
        m.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(trackMenu_),
          [self=juce::Component::SafePointer<AudioStatusComponent>{this},id](int r){
            if(!self||!r||!self->sessionAvailable()||(r>=5&&id!=self->timeline_.selectedTrackId()))return;
            switch(r){
                case 1:self->addMonoTrack_.onClick();break;
                case 2:self->addStereoTrack_.onClick();break;
                case 3:self->addAux_.onClick();break;
                case 4:self->chooseWav(std::nullopt);break;
                case 5:self->duplicateTrack_.onClick();break;
                case 6:self->reorderSelectedTrack(false);break;
                case 7:self->reorderSelectedTrack(true);break;
                case 8:self->deleteTrack_.onClick();break;
            }
        });
    }
    bool isInterestedInFileDrag(const juce::StringArray& files) override {
        return files.size()==1&&files[0].endsWithIgnoreCase(".wav");
    }
    void filesDropped(const juce::StringArray& files,int,int) override {
        if(!isInterestedInFileDrag(files)||!sessionAvailable()||!importButton_.isEnabled())return;
        if(!juce::File::isAbsolutePath(files[0]))return;
        dispatch(commands::ImportAudioFile{std::filesystem::path(files[0].toStdString()),{0},true});
    }
    void paint(juce::Graphics& g) override {
        using namespace studio;
        g.fillAll(base);
        g.setColour(panel);g.fillRect(0,0,getWidth(),58);
        g.setColour(edge);g.drawHorizontalLine(57,0.f,float(getWidth()));
        g.drawHorizontalLine(96,0.f,float(getWidth()));
        g.drawHorizontalLine(getHeight()-31,0.f,float(getWidth()));
        g.setColour(teal);
        for (int i=0;i<5;i++){
            const int h=6+std::array<int,5>{7,17,26,12,3}[i];
            g.fillRoundedRectangle(float(14+4*i),float(29-h/2),2.6f,float(h),1.f);
        }
        caption(g,"S T U D I O",{40,32,89,16},10,soft);
        for(auto pair : {std::pair{&bpm_,"BPM"}, {&signature_,"METER"}, {&startBar_,"IN"}, {&endBar_,"OUT"}}) {
            auto r=pair.first->getBounds();
            caption(g,pair.second,{r.getX(),4,r.getWidth(),17},10.8f,soft,true,juce::Justification::centred);
        }
        if(tempoButton_.getToggleState()) caption(g,"Event at bar",{14,99,88,28},13);
        if(inputButton_.getToggleState()) caption(g,"Click level",{444,99,76,28},13);
    }
    bool keyPressed(const juce::KeyPress& k) override {
        auto* focus=juce::Component::getCurrentlyFocusedComponent();
        if(focus && (dynamic_cast<juce::TextEditor*>(focus)||focus->findParentComponentOfClass<juce::TextEditor>()))return false;
        if (stale_||projectActions_.busy()||captureRecovery_.busy()||fileChooser_)return false;
        if (k.getModifiers().isCommandDown()) {
            switch(k.getKeyCode()) {
                case 'S': if(k.getModifiers().isShiftDown())chooseProject(true);else dispatch(commands::SaveProject{});return true;
                case 'O': if(k.getModifiers().isShiftDown())recoverProject();else chooseProject(false);return true;
                case 'N': newProject();return true;
                case 'E': exportButton_.triggerClick();return true;
                case 'I': importButton_.triggerClick();return true;
                case 'Z': if(k.getModifiers().isShiftDown())dispatch(commands::Redo{});else dispatch(commands::Undo{});return true;
                case 'C':case 'V':case 'D':if(workspace_==0)return timeline_.keyPressed(k);break;
            }
            return false;
        }
        if(k.getModifiers().isAnyModifierKeyDown())return false;
        switch(k.getKeyCode()){
            case 'I':inspect_.triggerClick();return true;
            case 'B':browseButton_.triggerClick();return true;
            case 'A':laneButton_.triggerClick();return true;
            case 'X':mixerButton_.triggerClick();return true;
            case 'K':metronomeEnabled_.triggerClick();return true;
            case 'C':loopEnabled_.triggerClick();return true;
            case 'R':if(recordButton_.isEnabled())recordButton_.triggerClick();
                else showResult({commands::CommandStatus::rejected,"Arm an audio track and stop playback before recording."});return true;
            case 'F':if(workspace_==0){timeline_.fitSession();return true;}break;
            case 'S':if(workspace_==0)return timeline_.keyPressed(k);break;
        }
        if(k.getKeyCode()==juce::KeyPress::returnKey){back_.triggerClick();return true;}
        if(k.getKeyCode()==juce::KeyPress::spaceKey){
            if(application_.transport().playback==transport::PlaybackState::playing)dispatch(commands::Stop{});
            else dispatch(commands::Play{});
            return true;
        }
        return false;
    }
    void resized() override {
        using R=juce::Rectangle<int>;
        auto bounds=getLocalBounds();
        auto item=[](R& r,juce::Component& c,int w) {c.setBounds(r.removeFromLeft(w).reduced(2,2));};
        auto right=[](R& r,juce::Component& c,int w){c.setBounds(r.removeFromRight(w).reduced(2,2));};
        auto top=bounds.removeFromTop(58).reduced(10,9);
        brand_.setBounds(35,10,90,25);
        top.removeFromLeft(115);
        item(top,fileMenu_,50);item(top,saveButton_,32);item(top,undoButton_,32);item(top,redoButton_,32);
        right(top,exportButton_,76);right(top,audioSettingsButton_,66);
        const int tw=std::min(44,(top.getWidth()-397)/7);
        top.removeFromLeft(std::max(3,(top.getWidth()-7*tw-395)/2));
        for(auto* c:{&back_,&stopButton_,&playButton_,&pauseButton_,&recordButton_,&loopEnabled_,&metronomeEnabled_})item(top,*c,tw);
        top.removeFromLeft(7);
        counter_.setBounds(top.removeFromLeft(141));
        top.removeFromLeft(6);top.setY(20);top.setHeight(31);
        item(top,bpm_,73);item(top,signature_,57);item(top,startBar_,51);item(top,endBar_,51);
        auto tools=bounds.removeFromTop(39).reduced(10,3);
        item(tools,arrangeButton_,77);item(tools,mixerButton_,65);tools.removeFromLeft(10);
        item(tools,trackMenu_,62);
        if(workspace_==1)item(tools,addAux_,59);else item(tools,addMonoTrack_,64);
        item(tools,importButton_,60);item(tools,inputButton_,53);item(tools,tempoButton_,86);
        right(tools,browseButton_,71);right(tools,inspect_,79);right(tools,pluginButton_,88);
        right(tools,midiButton_,60);right(tools,laneButton_,100);
        projectName_.setBounds(tools.reduced(3,0));

        auto active=tempoButton_.getToggleState(), monitoring=inputButton_.getToggleState();
        for(auto* c:std::initializer_list<juce::Component*>{&bar_,&tempo100_,&tempoChange_,&signatureChange_,&applyLoop_})c->setVisible(active);
        for(auto* c:std::initializer_list<juce::Component*>{&armButton_,&armSecond_,&monitorButton_,&monitorGain_,&metronomeLevel_,&punch_})c->setVisible(monitoring);
        if(active||monitoring) {
            auto extra=bounds.removeFromTop(35).reduced(10,1);
            if(active) {
                extra.removeFromLeft(92);item(extra,bar_,65);item(extra,tempoChange_,129);item(extra,signatureChange_,126);
                item(extra,tempo100_,130);item(extra,applyLoop_,112);
            } else {
                item(extra,armButton_,78);item(extra,armSecond_,78);item(extra,monitorButton_,118);
                item(extra,monitorGain_,156);extra.removeFromLeft(78);item(extra,metronomeLevel_,182);item(extra,punch_,124);
            }
        }
        for(auto* c:std::initializer_list<juce::Component*>{&create_,&saveAsButton_,&loadProjectButton_,&recover_,&detailsButton_,
                &addMonoTrack_,&addStereoTrack_,&addAux_,&moveTrackUp_,&moveTrackDown_,&duplicateTrack_,&deleteTrack_,
                &startBarLabel_,&endBarLabel_})c->setVisible(false);
        addMonoTrack_.setVisible(workspace_!=1);
        addAux_.setVisible(workspace_==1);
        auto bottom=bounds.removeFromBottom(30).reduced(10,1);
        levels_.setBounds(bottom.removeFromRight(224));
        inputMeterLabel_.setBounds(bottom.removeFromRight(230));
        resultLabel_.setBounds(bottom);
        const bool diagnostic=workspace_==2,mixing=workspace_==1,report=workspace_==3;
        for(auto* c:std::initializer_list<juce::Component*>{&transportLabel_,&meterLabel_,&statusLabel_,
            &inputLatencyLabel_,&outputLatencyLabel_,&monitoringLatencyLabel_,&recordingPlacementLabel_,
            &loopbackInstructionLabel_,&loopbackResultLabel_,&loopbackDetailLabel_,&loopbackTrialsLabel_,
            &recordingOffset_,&loopbackInput_,&loopbackOutput_,&loopbackRun_,&loopbackCancel_})c->setVisible(diagnostic);
        inspector_.setVisible(report);mixer_.setVisible(mixing);
        timeline_.setVisible(workspace_==0);
        automation_.setVisible(workspace_==0&&laneButton_.getToggleState());
        if(getWidth()<1180 && browseButton_.getToggleState() && workspace_==0) {
            wantsInspector_=false;
            inspect_.setToggleState(false,juce::dontSendNotification);
        }
        channel_.setVisible(inspect_.getToggleState()&&workspace_==0);
        browser_.setVisible(browseButton_.getToggleState()&&workspace_<=1);
        if(browser_.isVisible())browser_.setBounds(bounds.removeFromRight(224));
        if(channel_.isVisible()){
            if(bounds.getWidth()<956&&browser_.isVisible())channel_.setVisible(false);
            else {channel_.setBounds(bounds.removeFromLeft(210));channel_.refresh();}
        }
        if(diagnostic) {
            bounds.reduce(12,6);
            statusLabel_.setBounds(bounds.removeFromTop(28));
            transportLabel_.setBounds(bounds.removeFromTop(26));
            meterLabel_.setBounds(bounds.removeFromTop(26));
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
        } else if(report) {
            inspector_.setBounds(bounds);
            inspector_.refresh(application_,timeline_.selectedTrackId());
        } else {
            if(automation_.isVisible()) {
                automation_.setBounds(bounds.removeFromBottom(juce::jlimit(172,240,bounds.getHeight()/3)));
                refreshLane();
            }
            timeline_.setBounds(bounds);
        }
        repaint();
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
        undoButton_.setTooltip(undo.empty() ? "Undo" :
                                  "Undo " + actionName(undo));
        redoButton_.setTooltip(redo.empty() ? "Redo" :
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
        juce::String text{"Input "};
        if (monitoring.lifecycleForcedOff) text="Monitoring forced off";
        else if (!monitoring.inputAvailable) text="No input  /  Audio settings";
        else text=(monitoring.enabled ? "Monitor ON   " : "Monitor off   ")+loopbackPeakText(std::max(inputPeakLeft_,inputPeakRight_));
        inputMeterLabel_.setTooltip(text);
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
        if (!sessionAvailable()) return;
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
                    safe->dispatch(commands::ImportAudioFile{nativePath, {0},true});
                }
            }
            juce::MessageManager::callAsync([safe] {
                if (safe) safe->fileChooser_.reset();
            });
        });
    }

    void chooseProject(bool save) {
        if(!sessionAvailable())return;
        if (save) projectActions_.saveAs();
        else projectActions_.open();
    }

    void showResult(const commands::CommandResult& result) {
        resultLabel_.setColour(juce::Label::textColourId,result.status==commands::CommandStatus::accepted ?
            juce::Colour{0xff89d7ca}:juce::Colour{0xffffa69f});
        const auto prefix = result.status == commands::CommandStatus::accepted
                                ? juce::String{}
                                : juce::String{"Error: "};
        const auto message = result.message.empty()
            ? persistence::codeName(result.persistence.code)
            : result.message.c_str();
        resultLabel_.setText(prefix + juce::String(message), juce::dontSendNotification);
        resultLabel_.setTooltip(prefix + juce::String(message));
    }

    void openExternal(processors::InsertTarget target, const processors::ProcessorState* restore = nullptr) {
        if (!sessionAvailable() || !console::chainFor(application_,target)) return;
        if (!external_) {
            external_=std::make_unique<ExternalPluginWindow>(dispatcher_,application_);
            external_->onImported=[this] { timeline_.refreshModel(false); updateHistoryControls(); };
        }
        const auto label=std::visit([&](auto id)->juce::String{
            using T=decltype(id);
            if constexpr (std::is_same_v<T,tracks::TrackId>)
                return juce::String(application_.project().findTrack(id)->name);
            else if constexpr (std::is_same_v<T,routing::BusId>)
                return juce::String(application_.project().routing().findBus(id)->name);
            else return "Master";
        },target);
        external_->setName("External FX   /   " + label);
        external_->onInsert=[this,target](processors::ProcessorState state) {
            if (stale_ || !mayOpenDialogs()) return false;
            const auto* chain=console::chainFor(application_,target);
            if (!chain || (state.id.isValid() && !console::insertIndex(*chain,state.id))) return false;
            const auto result=dispatcher_.dispatch(commands::PutExternalEffect{target,std::move(state)});
            showResult(result);
            timeline_.refreshModel(false);
            updateHistoryControls();
            channel_.refresh();
            return result.status==commands::CommandStatus::accepted;
        };
        if (restore && !external_->restoreInsert(*restore))
            showResult({commands::CommandStatus::rejected,"Wait for the scan before reconnecting this insert"});
        external_->setVisible(true);
        external_->toFront(true);
    }
    void dispatch(const commands::Command& command) {
        if (stale_) return;
        if (std::holds_alternative<commands::SaveProject>(command)) {
            if(sessionAvailable())projectActions_.save();
            return;
        }
        if (std::holds_alternative<commands::Record>(command)) {
            const auto phase=application_.recordingPhase();
            const auto stopping=phase==audio::RecordingPhase::capturing||phase==audio::RecordingPhase::prepared;
            if(!stopping) {
                if(!sessionAvailable())return;
                if(application_.session().projectFilePath.empty()) {
                    showResult({commands::CommandStatus::rejected,"Save the project first, then press Record again."});
                    projectActions_.saveAs();return;
                }
            }
        }
        const auto transportBefore = application_.transport();
        const auto result = dispatcher_.dispatch(command);
        if (std::holds_alternative<commands::Stop>(command))
            timeline_.stopCommandCompleted(transportBefore, result);
        timeline_.refreshModel(false);
        if(result.status==commands::CommandStatus::accepted) {
            if(const auto* add=std::get_if<commands::AddAudioTrack>(&command))
                timeline_.selectAddedTrack(add->duplicateSource);
            if(const auto* wav=std::get_if<commands::ImportAudioFile>(&command);wav&&wav->newTrack)
                timeline_.selectAddedTrack({});
        }
        updateHistoryControls();
        showResult(result);
        channel_.refresh();
    }

    commands::ICommandDispatcher& dispatcher_;
    application::DawApplication& application_;
    bool wantsInspector_{true};
    int workspace_{};
    StudioStyle style_;
    SessionInspector inspector_;
    juce::TextButton inspect_{"Inspector"}, pluginButton_{"External FX"};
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
    juce::TextButton importButton_{"Import"};
    juce::TextButton addMonoTrack_{"+ Mono"};
    juce::TextButton addStereoTrack_{"+ Stereo"};
    juce::TextButton deleteTrack_{"Delete Track"};
    juce::TextButton moveTrackUp_{"Up"};
    juce::TextButton moveTrackDown_{"Down"};
    studio::Icon playButton_{studio::Icon::play,"Play   Space"}, pauseButton_{studio::Icon::pause,"Pause"}, stopButton_{studio::Icon::stop,"Stop   Space"};
    studio::Icon back_{studio::Icon::home,"Return to start   Enter"},recordButton_{studio::Icon::record,"Record   R"};
    studio::Counter counter_;studio::Levels levels_;
    juce::TextButton fileMenu_{"File"},trackMenu_{"Track"},tempoButton_{"Tempo map"},inputButton_{"Input"},browseButton_{"Effects"},laneButton_{"Automation"},arrangeButton_{"Arrange"};
    ChannelInspector channel_{application_,timeline_};
    SuiteBrowser browser_;
    AutomationLane automation_{dispatcher_,application_};
    juce::TooltipWindow tips_{this,620};
    juce::TextButton duplicateTrack_{"Copy track"},punch_{"Punch range"};
    juce::TextButton armSecond_{"Arm 2"};
    juce::TextButton armButton_{"Arm Track"};
    studio::Icon undoButton_{studio::Icon::undo,"Undo"}, redoButton_{studio::Icon::redo,"Redo"};
    studio::Icon saveButton_{studio::Icon::save,"Save   Cmd S"}; juce::TextButton saveAsButton_{"Save As..."};
    juce::TextButton loadProjectButton_{"Open"};
    juce::TextButton tempo100_{"Set start BPM"};
    juce::TextButton tempoChange_{"BPM at bar"};
    juce::TextButton signatureChange_{"Meter at bar"};
    juce::TextEditor startBar_, endBar_;
    juce::Label startBarLabel_, endBarLabel_;
    juce::TextButton applyLoop_{"Set loop"};
    studio::Icon loopEnabled_{studio::Icon::cycle,"Cycle   C"};
    studio::Icon metronomeEnabled_{studio::Icon::click,"Metronome   K"};
    juce::Slider metronomeLevel_{juce::Slider::LinearHorizontal,
                                 juce::Slider::TextBoxRight};
    juce::ToggleButton monitorButton_{"Monitor OFF"};
    juce::Slider monitorGain_{juce::Slider::LinearHorizontal,
                              juce::Slider::TextBoxRight};
    juce::Slider recordingOffset_{juce::Slider::LinearHorizontal,
                                  juce::Slider::TextBoxRight};
    juce::TextButton audioSettingsButton_{"Audio"};
    std::unique_ptr<AudioSettingsWindow> audioSettingsWindow_;
    juce::ComboBox loopbackInput_, loopbackOutput_;
    juce::TextButton loopbackRun_{"Run Test"}, loopbackCancel_{"Cancel"};
    std::vector<std::string> displayedInputChannels_, displayedOutputChannels_;
    float inputPeakLeft_{};
    float inputPeakRight_{};
    audio::RecordingPhase displayedRecordingPhase_{audio::RecordingPhase::idle};
    std::unique_ptr<juce::FileChooser> fileChooser_;
    std::uint64_t locatorRevision_{UINT64_MAX};
    juce::String appliedRange_,displayedIn_,displayedOut_;
    bool stale_{};
    RecordingRecoveryDialog captureRecovery_;
    ProjectActions projectActions_{dispatcher_, application_,
        [this](const auto& result) { showResult(result); },
        [this] {
            stale_=true;
            setEnabled(false);
            mixer_.resetForProject();
            if (inserts_) inserts_->setVisible(false);
            if (audioSettingsWindow_) audioSettingsWindow_->setVisible(false);
            if (external_) external_->setVisible(false);
            if (documentLoaded) documentLoaded();
        }};
};

bool checkStudioDemo(commands::ICommandDispatcher& dispatcher,
                     application::DawApplication& app, const juce::File& directory) {
    AudioStatusComponent panel{dispatcher,app};
    return makeStudioDemo(app,dispatcher,directory) && panel.viewWorkspace(directory);
}

bool checkDesktopViews(commands::ICommandDispatcher& dispatcher,
                       application::DawApplication& app, const juce::File& directory) {
    AudioStatusComponent panel{dispatcher,app};
    return panel.checkViews(directory);
}

MainWindow::MainWindow(const audio::AudioDeviceState& initialAudioState,
                       commands::ICommandDispatcher& commandDispatcher,
                       application::DawApplication& application)
    : DocumentWindow("VitaDAW Studio", juce::Colour{0xff17191d},
                     DocumentWindow::allButtons),
      dispatcher_(commandDispatcher), application_(application),
      audioState_(initialAudioState) {
    setUsingNativeTitleBar(true);
    content_ = new AudioStatusComponent(dispatcher_, application_);
    content_->documentLoaded = [this] { rebuildPending_ = true; };
    content_->setAudioDeviceState(initialAudioState);
    setContentOwned(content_, true);
    setResizeLimits(1110,630,8192,8192);
    if (const auto* d=juce::Desktop::getInstance().getDisplays().getPrimaryDisplay())
        centreWithSize(juce::jlimit(1110,1580,int(d->userBounds.getWidth())-42),
                       juce::jlimit(630,950,int(d->userBounds.getHeight())-60));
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
