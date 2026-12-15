#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include "vitadaw/processors/GainProcessor.h"

#if defined(VITADAW_AUDIO_PRO_UI_SMOKE)
#include "vitadaw/platform/juce/InsertWindow.h"
#include "vitadaw/platform/juce/MixerPanel.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <string_view>

namespace {

using namespace vitadaw;

void check(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

class FakeControl final : public audio::IAudioEngineControl {
public:
    class PreparedPlan final : public audio::PreparedProcessingPlanChange {
    public:
        explicit PreparedPlan(audio::ProcessingPlanSpecification value)
            : specification(std::move(value)) {}
        audio::ProcessingPlanSpecification specification;
    };

    audio::AudioFilePreparationResult prepareWav(
        const std::filesystem::path&) override {
        return {nullptr, "not used"};
    }
    audio::StructuralPlanPreparationResult prepareProcessingPlan(
        const audio::ProcessingPlanSpecification& specification) override {
        ++prepareCalls;
        if (failNextPrepare) {
            failNextPrepare = false;
            return {nullptr, "Injected processor preparation failure"};
        }
        const auto validation = audio::prepareProcessingPlan(specification, {});
        if (!validation.success()) {
            return {nullptr, validation.errorMessage};
        }
        return {std::make_unique<PreparedPlan>(specification), {}};
    }
    bool commitPreparedProcessingPlan(
        audio::PreparedProcessingPlanChangePtr prepared,
        audio::AudioFileCommitAction modelCommit) noexcept override {
        auto* candidate = dynamic_cast<PreparedPlan*>(prepared.get());
        if (candidate == nullptr || !modelCommit.isValid() || failNextCommit) {
            failNextCommit = false;
            return false;
        }
        ++commitCalls;
        live = std::move(candidate->specification);
        snapshot.playing = false;
        snapshot.position = {};
        modelCommit.execute();
        return true;
    }
    bool tryUpdateTrackMix(tracks::TrackId,
                           mixer::PreparedTrackMixState,
                           audio::PreparedAudibilityState) noexcept override {
        return false;
    }
    bool tryUpdateBusMix(routing::BusId, mixer::PreparedBusMixState,
                         audio::PreparedAudibilityState) noexcept override {
        return false;
    }
    bool tryUpdateSendMix(routing::SendId,
                          mixer::PreparedSendMixState) noexcept override {
        return false;
    }
    bool tryUpdateMasterMix(
        mixer::PreparedMasterMixState) noexcept override {
        return false;
    }
    bool tryUpdateProcessorBypass(
        processors::ProcessorInstanceId processor,
        bool bypassed) noexcept override {
        ++bypassCalls;
        if (!acceptLightweight) {
            return false;
        }
        auto* state = find(processor);
        if (state == nullptr) {
            return false;
        }
        state->bypassed = bypassed;
        return true;
    }
    bool tryUpdateProcessorParameter(
        processors::ProcessorInstanceId processor,
        processors::ParameterId parameter,
        float desiredValue,
        float preparedValue) noexcept override {
        ++parameterCalls;
        lastPreparedParameterValue = preparedValue;
        if (!acceptLightweight) {
            return false;
        }
        auto* state = find(processor);
        if (state == nullptr) {
            return false;
        }
        const auto found = std::find_if(
            state->parameters.begin(), state->parameters.end(),
            [parameter](const auto& candidate) {
                return candidate.id == parameter;
            });
        if (found == state->parameters.end()) {
            return false;
        }
        found->value = desiredValue;
        return true;
    }
    audio::AudioControlRequestResult tryRequestPlay() noexcept override {
        const auto sequence = nextSequence++;
        snapshot.playing = true;
        snapshot.playback = transport::PlaybackState::playing;
        snapshot.lastProcessedCommandSequence = sequence;
        return {true, sequence, audio::AudioControlRejection::none,
                snapshot.playback, snapshot.position, true};
    }
    audio::AudioControlRequestResult tryRequestStop() noexcept override {
        const auto sequence = nextSequence++;
        snapshot.playing = false;
        snapshot.playback = transport::PlaybackState::stopped;
        snapshot.position = {};
        snapshot.lastProcessedCommandSequence = sequence;
        return {true, sequence, audio::AudioControlRejection::none,
                snapshot.playback, snapshot.position, true};
    }
    audio::RealtimeTransportSnapshot transportSnapshot() const noexcept override {
        return snapshot;
    }
    mixer::MeterSnapshot meterSnapshot() const noexcept override { return {}; }

    processors::ProcessorState* find(
        processors::ProcessorInstanceId id) noexcept {
        const auto findIn = [id](processors::InsertChain& chain)
            -> processors::ProcessorState* {
            const auto found = std::find_if(
                chain.processors.begin(), chain.processors.end(),
                [id](const auto& candidate) { return candidate.id == id; });
            return found == chain.processors.end() ? nullptr : &*found;
        };
        for (auto& track : live.tracks) {
            if (auto* found = findIn(track.inserts)) {
                return found;
            }
        }
        for (auto& bus : live.buses) {
            if (auto* found = findIn(bus.inserts)) {
                return found;
            }
        }
        return findIn(live.masterInserts);
    }

    audio::ProcessingPlanSpecification live;
    audio::RealtimeTransportSnapshot snapshot;
    audio::AudioCommandSequence nextSequence{1};
    bool failNextPrepare{};
    bool failNextCommit{};
    bool acceptLightweight{true};
    int prepareCalls{};
    int commitCalls{};
    int parameterCalls{};
    int bypassCalls{};
    float lastPreparedParameterValue{};
};

bool accepted(const commands::CommandResult& result) {
    return result.status == commands::CommandStatus::accepted;
}

#if defined(VITADAW_AUDIO_PRO_UI_SMOKE)
#include "StudioChannelUISmoke.h"

void consoleSmoke() {
    juce::ScopedJuceInitialiser_GUI gui;
    FakeControl engine;
    application::DawApplication app{engine, timeline::SampleRate{48000.0}};
    commands::CommandDispatcher dispatcher{app};
    using namespace platform::juce_adapter;
    MixerPanel desk{app};
    desk.setVisible(true);
    int dispatched=0;
    desk.issue=[&](const commands::Command& c) {
        ++dispatched;
        (void)dispatcher.dispatch(c);
    };
    for(int i=0;i<10;++i)
        check(accepted(dispatcher.dispatch(commands::AddAudioTrack{"Channel"+std::to_string(i)})),
              "create tracks for scrolling console");
    const auto id=app.project().tracks().front().id;
    const auto last=app.project().tracks().back().id;
    desk.selectedTrack=[last]{return last;};
    mixer::MeterSnapshot m;
    m.master={0.3f,1.10f};
    m.tracks[0]={id,{.2f,.15f}};
    m.trackCount=1;
    desk.setBounds(0,0,875,401);
    desk.update(m);
    // Inspect the actual JUCE controls including off-screen strips.
    const auto scan=[&](auto&& self,juce::Component& parent,auto& visit)->void{
        for(auto* c:parent.getChildren()) {
            visit(c);
            self(self,*c,visit);
        }
    };
    int meters=0;
    bool scrolled=false;
    juce::Slider* fader{};
    juce::TextButton* clear{};
    console::PeakMeter* master{};
    auto collect=[&](juce::Component* c) {
        if(auto* v=dynamic_cast<juce::Viewport*>(c)) scrolled|=v->getViewPositionX()>0;
        if(auto* meter=dynamic_cast<console::PeakMeter*>(c)) {
            ++meters;
            if(meter->overloaded()) master=meter;
            check(meter->getHeight()>95,"meter never collapses");
        }
        if(auto* s=dynamic_cast<juce::Slider*>(c); s && s->getTitle()=="Channel gain" && !fader) fader=s;
        if(auto* b=dynamic_cast<juce::TextButton*>(c); b && b->getButtonText()=="Reset all peaks") clear=b;
    };
    scan(scan,desk,collect);
    check(meters==11 && scrolled && master && fader && clear,"visible strips, selected track and master");
    desk.update({});
    check(master->overloaded() && master->maximum()==1.10f,"peak holds after silence");
    clear->onClick();
    check(!master->overloaded() && master->maximum()==0.f,"clear peak hold");
    check(fader->getDoubleClickReturnValue()==0 && fader->getMinimum()==-100 && fader->getMaximum()==12,
          "calibrated unity reset and fader bounds");
    const auto original=fader->getValue();
    fader->setValue(-12.0,juce::sendNotificationSync);
    check(dispatched==1 && fader->getValue()==original,"rejected mixer queue edit rolled back");
    for(auto bounds : {juce::Rectangle<int>{0,0,875,401},juce::Rectangle<int>{0,0,1360,568}}) {
        desk.setBounds(bounds);
        check(desk.createComponentSnapshot(bounds).isValid(),"console snapshot");
    }
    desk.resetForProject();
    desk.update({});
    std::cout << "Studio console controls passed\n";
}
void insertPanelSmoke() {
    juce::ScopedJuceInitialiser_GUI gui;
    FakeControl engine;
    application::DawApplication app{engine, timeline::SampleRate{48000.0}};
    commands::CommandDispatcher dispatcher{app};
    platform::juce_adapter::InsertPanel rack{dispatcher, app, processors::MasterTarget{}};
    const auto button = [&](const juce::String& name) -> juce::Button* {
        for (auto* child : rack.getChildren()) {
            auto* b = dynamic_cast<juce::Button*>(child);
            if (b && b->getButtonText() == name && b->isVisible()) return b;
        }
        std::cerr << "Missing button " << name << '\n';
        std::exit(EXIT_FAILURE);
    };
    const auto edit = [&](const juce::String& name, double value) {
        for (auto* child : rack.getChildren()) {
            auto* slider = dynamic_cast<juce::Slider*>(child);
            if (slider && slider->getName() == name && slider->isVisible()) {
                slider->setValue(value, juce::sendNotificationSync);
                return;
            }
        }
        std::cerr << "Missing slider " << name << '\n';
        std::exit(EXIT_FAILURE);
    };
    button("+ G80")->onClick();
    edit("Bass", 6.5);
    button("On")->onClick();
    check(app.project().findProcessor({1})->bypassed,"slot bypass");
    button("Off")->onClick();
    check(!app.project().findProcessor({1})->bypassed,"slot re-enable");
    button("+ LAB-T")->onClick();
    edit("Attack", 60.0);
    edit("Drive", 5.5);
    const auto& p = app.project();
    check(p.masterInserts().processors.size() == 2, "two inserts");
    check(p.findProcessor({1})->parameters[1].value == 6.5f, "G80 Bass changed");
    check(p.findProcessor({2})->parameters[0].value == 60.f &&
          p.findProcessor({2})->parameters[5].value == 5.5f, "LAB-T changed");
    engine.acceptLightweight = false;
    edit("Drive", 13.0);
    check(p.findProcessor({2})->parameters[5].value == 5.5f, "queue rejection rolls back UI edit");
    engine.acceptLightweight = true;
    button("Bypass")->setToggleState(true, juce::dontSendNotification);
    button("Bypass")->onClick();
    check(p.findProcessor({2})->bypassed, "bypass");
    button("Up")->onClick();
    check(p.masterInserts().processors[0].id.value == 2, "moved");
    check(rack.createComponentSnapshot(rack.getLocalBounds()).isValid(), "render rack");
    button("Remove")->onClick();
    check(p.findProcessor({2}), "confirm pending");
    button("Confirm")->onClick();
    check(!p.findProcessor({2}), "removed");
    button("+ Gain")->onClick();
    edit("Gain", -3.0);
    check(p.findProcessor({3})->parameters[0].value == -3.f, "Gain");
    button("1   G80")->onClick();
    edit("Bass", 4.0);
    check(p.findProcessor({1})->parameters[1].value == 4.f, "selected chain slot");
    check(accepted(dispatcher.dispatch(commands::AddAudioTrack{"Undo guard"})) && app.canUndo(),
          "seed undo history while the rack is open");
    edit("Bass", 5.0);
    check(app.canUndo() && p.findProcessor({1})->parameters[1].value == 4.f, "protect Undo");
    button("Allow next insert edit to clear Undo and Redo")->onClick();
    edit("Bass", 5.0);
    check(!app.canUndo() && p.findProcessor({1})->parameters[1].value == 5.f, "explicit barrier");
    std::cout << "Insert panel controls passed\n";
}
#endif

} // namespace

int main() {
#if defined(VITADAW_AUDIO_PRO_UI_SMOKE)
    consoleSmoke();
    insertPanelSmoke();
    studioChannelSmoke();
#endif
    FakeControl engine;
    application::DawApplication application{
        engine, timeline::SampleRate{48000.0}};
    commands::CommandDispatcher dispatcher{application};

    check(accepted(dispatcher.dispatch(commands::AddAudioTrack{"Track"})) &&
              accepted(dispatcher.dispatch(commands::AddBus{"Bus"})),
          "processor targets require committed track and bus nodes");
    const auto track = application.project().tracks().front().id;
    const auto bus = application.project().routing().buses().front().id;

    check(accepted(dispatcher.dispatch(commands::AddProcessor{
              track, {processors::internalGainProcessorType}})) &&
              accepted(dispatcher.dispatch(commands::AddProcessor{
                  bus, {processors::internalGainProcessorType}})) &&
              accepted(dispatcher.dispatch(commands::AddProcessor{
                  processors::MasterTarget{},
                  {processors::internalGainProcessorType}})),
          "AddProcessor must target track, bus and master through commands");
    const auto& project = application.project();
    check(project.tracks()[0].inserts.processors[0].id ==
                  processors::ProcessorInstanceId{1} &&
              project.routing().buses()[0].inserts.processors[0].id ==
                  processors::ProcessorInstanceId{2} &&
              project.masterInserts().processors[0].id ==
                  processors::ProcessorInstanceId{3},
          "ProcessorInstanceId must be strong, global and monotonic");

    check(accepted(dispatcher.dispatch(commands::AddProcessor{
              track, {processors::internalGainProcessorType}})) &&
              accepted(dispatcher.dispatch(commands::MoveProcessor{{4}, 0})) &&
              application.project().tracks()[0].inserts.processors[0].id ==
                  processors::ProcessorInstanceId{4},
          "MoveProcessor must reorder only the owning insert chain");

    check(accepted(dispatcher.dispatch(commands::SetProcessorParameter{
              {4}, processors::gainParameterId, -6.0F})) &&
              application.project().findProcessor({4})
                      ->parameters.front().value == -6.0F &&
              engine.find({4})->parameters.front().value == -6.0F &&
              std::abs(engine.lastPreparedParameterValue -
                       processors::GainProcessor::gainDbToLinear(-6.0F)) <
                  1.0e-6F,
          "accepted lightweight parameter updates must commit model and engine together");
    const auto previousValue = application.project()
                                   .findProcessor({4})
                                   ->parameters.front()
                                   .value;
    engine.acceptLightweight = false;
    check(!accepted(dispatcher.dispatch(commands::SetProcessorParameter{
              {4}, processors::gainParameterId, -12.0F})) &&
              application.project().findProcessor({4})
                      ->parameters.front().value == previousValue,
          "rejected parameter publication must preserve editable state");
    check(!accepted(dispatcher.dispatch(commands::SetProcessorBypass{{4}, true})) &&
              !application.project().findProcessor({4})->bypassed,
          "rejected bypass publication must preserve editable state");
    engine.acceptLightweight = true;
    check(accepted(dispatcher.dispatch(commands::SetProcessorBypass{{4}, true})) &&
              application.project().findProcessor({4})->bypassed &&
              engine.find({4})->bypassed,
          "accepted bypass must update by stable ProcessorInstanceId");
    check(!accepted(dispatcher.dispatch(commands::SetProcessorParameter{
              {4}, processors::gainParameterId,
              std::numeric_limits<float>::quiet_NaN()})),
          "invalid GainProcessor values must fail before queue publication");

    const auto processorCountBeforeFailure =
        application.project().tracks()[0].inserts.processors.size();
    engine.failNextPrepare = true;
    check(!accepted(dispatcher.dispatch(commands::AddProcessor{
              track, {processors::internalGainProcessorType}})) &&
              application.project().tracks()[0].inserts.processors.size() ==
                  processorCountBeforeFailure,
          "processor prepare failure must preserve the prior project and engine plan");
    engine.failNextCommit = true;
    check(!accepted(dispatcher.dispatch(commands::RemoveProcessor{{4}})) &&
              application.project().findProcessor({4}) != nullptr &&
              engine.find({4}) != nullptr,
          "processor commit failure must preserve both editable and live states");

    check(accepted(dispatcher.dispatch(commands::RemoveProcessor{{2}})) &&
              application.project().findProcessor({2}) == nullptr &&
              accepted(dispatcher.dispatch(commands::AddProcessor{
                  bus, {processors::internalGainProcessorType}})) &&
              application.project().routing().buses()[0]
                      .inserts.processors[0].id ==
                  processors::ProcessorInstanceId{5},
          "removed processor identities must never be reused");

    const auto preparesBeforePlay = engine.prepareCalls;
    check(accepted(dispatcher.dispatch(commands::Play{})) &&
              !accepted(dispatcher.dispatch(commands::AddProcessor{
                  track, {processors::internalGainProcessorType}})) &&
              !accepted(dispatcher.dispatch(commands::RemoveProcessor{{1}})) &&
              !accepted(dispatcher.dispatch(commands::MoveProcessor{{1}, 1})) &&
              engine.prepareCalls == preparesBeforePlay,
          "structural insert commands must be rejected while transport plays");
    check(accepted(dispatcher.dispatch(commands::SetProcessorParameter{
              {1}, processors::gainParameterId, -3.0F})) &&
              accepted(dispatcher.dispatch(commands::SetProcessorBypass{{1},
                                                                         true})),
          "parameter and bypass commands must remain available during Play");
    check(accepted(dispatcher.dispatch(commands::Stop{})) &&
              accepted(dispatcher.dispatch(commands::RemoveProcessor{{1}})),
          "stopped transport must permit transactional structural removal");

    check(!accepted(dispatcher.dispatch(commands::AddProcessor{
              tracks::TrackId{999},
              {processors::internalGainProcessorType}})) &&
              !accepted(dispatcher.dispatch(commands::SetProcessorBypass{
                  {999}, true})),
          "unknown targets and processor identities must be rejected coherently");

    check(accepted(dispatcher.dispatch(commands::AddProcessor{track, {"vitalab.g80.v1"}})) &&
          accepted(dispatcher.dispatch(commands::AddProcessor{bus, {"vitalab.lab-t.v1"}})),
          "Audio Pro processors prepare through the same command path");
    const auto g80 = application.project().findTrack(track)->inserts.processors.back().id;
    const auto labT = application.project().findBus(bus)->inserts.processors.back().id;
    const int count = engine.parameterCalls;
    check(!accepted(dispatcher.dispatch(commands::SetProcessorParameter{g80, {2}, 12.5F})) &&
          !accepted(dispatcher.dispatch(commands::SetProcessorParameter{labT, {10}, 0.3F})) &&
          !accepted(dispatcher.dispatch(commands::SetProcessorParameter{labT, {11}, 0.0F})) &&
          engine.parameterCalls == count, "invalid suite edits cannot reach the engine");
    check(accepted(dispatcher.dispatch(commands::Play{})) &&
          accepted(dispatcher.dispatch(commands::SetProcessorParameter{g80, {1}, -6.0F})) &&
          engine.lastPreparedParameterValue == -6.0F &&
          accepted(dispatcher.dispatch(commands::SetProcessorParameter{labT, {6}, 22.0F})) &&
          engine.find(labT)->parameters[5].value == 22.0F &&
          accepted(dispatcher.dispatch(commands::SetProcessorBypass{labT, true})) &&
          engine.find(labT)->bypassed, "live gain in dB, drive and bypass");

    application.enableStudioMixHistory();
    check(accepted(dispatcher.dispatch(commands::Stop{})), "stop before Studio history tests");
    application.beginMixGesture();
    check(accepted(dispatcher.dispatch(commands::SetProcessorParameter{g80,{1},-4})) &&
          accepted(dispatcher.dispatch(commands::SetProcessorParameter{g80,{1},-2})),
          "Studio continuous processor parameter gesture");
    application.endMixGesture();
    check(application.history().size()==1 &&
          accepted(dispatcher.dispatch(commands::SetProcessorBypass{labT,false})) &&
          accepted(dispatcher.dispatch(commands::Undo{})) && engine.find(labT)->bypassed &&
          accepted(dispatcher.dispatch(commands::Undo{})) && engine.find(g80)->parameters[0].value==-6,
          "Studio processor edit and bypass undo restore live processor state");
    engine.acceptLightweight=false;
    const auto cursor=application.history().cursor();
    check(!accepted(dispatcher.dispatch(commands::SetProcessorParameter{g80,{1},2})) &&
          !accepted(dispatcher.dispatch(commands::SetProcessorBypass{labT,false})) &&
          application.history().cursor()==cursor && application.canRedo() &&
          application.project().findProcessor(g80)->parameters[0].value==-6,
          "Studio failed processor publication leaves history and model unchanged");
    engine.acceptLightweight=true;
    check(accepted(dispatcher.dispatch(commands::Redo{})) && accepted(dispatcher.dispatch(commands::Redo{})) &&
          !engine.find(labT)->bypassed && engine.find(g80)->parameters[0].value==-2,
          "Studio processor history remains redoable");

    const auto seed = application.history().currentStateToken();
    check(accepted(dispatcher.dispatch(commands::AddProcessor{track,{"vitalab.lab-t.v1"}})),
          "Studio add processor");
    const auto added = application.project().findTrack(track)->inserts.processors.back().id;
    check(accepted(dispatcher.dispatch(commands::MoveProcessor{added,0})) &&
          accepted(dispatcher.dispatch(commands::RemoveProcessor{g80})) &&
          !engine.find(g80) && accepted(dispatcher.dispatch(commands::Undo{})) &&
          engine.find(g80) && engine.find(g80)->parameters[0].value==-2 &&
          application.project().findTrack(track)->inserts.processors.front().id==added &&
          accepted(dispatcher.dispatch(commands::Undo{})) &&
          application.project().findTrack(track)->inserts.processors.back().id==added &&
          accepted(dispatcher.dispatch(commands::Undo{})) && !engine.find(added) &&
          application.history().currentStateToken()==seed,
          "Studio undo insert removal, reordering and addition preserves parameter history");
    check(accepted(dispatcher.dispatch(commands::Redo{})) && engine.find(added) &&
          accepted(dispatcher.dispatch(commands::Redo{})) &&
          accepted(dispatcher.dispatch(commands::Redo{})) && !engine.find(g80),
          "Studio redo restores insert order and identities on actual plan");
    check(accepted(dispatcher.dispatch(commands::RemoveProcessor{labT})) &&
          accepted(dispatcher.dispatch(commands::Undo{})) && engine.find(labT) &&
          accepted(dispatcher.dispatch(commands::RemoveProcessor{{3}})) &&
          accepted(dispatcher.dispatch(commands::Undo{})) && engine.find({3}),
          "Studio undo bus and master insert removal");
    std::cout << "PASS Studio insert history: track, bus, master, parameter state, reorder and redo\n";
    std::cout << "Processor command tests passed\n";
    return EXIT_SUCCESS;
}
