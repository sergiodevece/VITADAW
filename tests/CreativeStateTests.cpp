#include "vitadaw/persistence/ProjectPersistence.h"
#include "vitadaw/processors/IAudioProcessor.h"
#include "vitadaw/application/ProjectSession.h"
#include <iostream>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace vitadaw;
void insist(bool result,const char* why) {
    if(!result){std::cerr<<"FAIL "<<why<<'\n';std::exit(1);}
}
struct CaptureProbe final : processors::ExternalEffectPermit, processors::ExternalEffectEdits {
    mutable unsigned captures{}, creates{};
    bool refuse{};
    std::unique_ptr<processors::IAudioProcessor> create(
        const processors::ProcessorState&) const override {
        ++creates;
        return {};
    }
    bool capture(processors::ProcessorState& copy) const override {
        ++captures;
        if (refuse) return false;
        copy.parameters.front().value = 0.125F;
        copy.serializedState.push_back(0x5a);
        return true;
    }
};

void externalSnapshot(const std::filesystem::path& path) {
    project::ProjectState model{timeline::SampleRate{48000}};
    const auto bus = model.addBus("Return");
    auto permit = std::make_shared<CaptureProbe>();
    processors::ProcessorState state;
    state.type.identifier = processors::externalEffectType;
    state.externalPermit = permit;
    const std::vector<std::uint8_t> opaque(4352, 0xab);
    state.serializedState = processors::packExternalEffect("AudioUnit", "QA", "au-qa", opaque);
    for (unsigned id = 1; id <= 32; ++id) state.parameters.push_back({{id}, 0.75F});
    const auto busId = model.appendProcessor(bus, state);
    const auto masterId = model.appendProcessor(processors::MasterTarget{}, state);
    insist(busId.isValid() && masterId.isValid(), "external processors on bus and master");
    const auto saved = persistence::serializeProject(model, path);
    insist(saved.result.success() && permit->captures == 2 && permit->creates == 0,
           "capture each approved effect once without instantiating");
    insist(saved.bytes.find("\"schemaVersion\": 5") != std::string::npos &&
           saved.bytes.find("externalPermit") == std::string::npos,
           "external effects alone require v5, without permissions");
    application::ProjectSession session{timeline::SampleRate{48000}};
    session.project = model;
    session.savedStateToken = session.history.currentStateToken();
    insist(!session.dirty(), "initial external state clean");
    permit->noteEdit();
    const auto revision = permit->revision();
    insist(session.dirty(), "editor change must prompt before quit");
    auto portable = model.documentData();
    insist(persistence::capturePortableState(portable) &&
           !portable.masterInserts.processors.at(0).externalPermit &&
           !portable.routing.buses.at(0).inserts.processors.at(0).externalPermit &&
           portable.masterInserts.processors.at(0).parameters.front().value == .125F &&
           session.dirty(), "portable snapshot captured before background I/O");
    permit->noteEdit();
    permit->acknowledge(revision);
    insist(session.dirty(), "change after snapshot cannot be acknowledged by earlier save");
    permit->acknowledge(permit->revision());
    insist(!session.dirty(), "current state acknowledged");
    insist(permit->captures == 4 && permit->creates == 0,
           "two captures for save and two more for portable snapshot");
    const auto decoded = persistence::deserializeProject(saved.bytes);
    insist(decoded.project != nullptr, "decode multi-chunk external state");
    for (auto id : {busId, masterId}) {
        const auto* original = model.findProcessor(id);
        const auto* copy = decoded.project->findProcessor(id);
        insist(original && original->externalPermit == permit &&
               original->serializedState == state.serializedState &&
               original->parameters == state.parameters, "save leaves live effect intact");
        insist(copy && !copy->externalPermit && copy->parameters.size() == 32 &&
               copy->parameters.front().value == 0.125F &&
               copy->serializedState.size() == state.serializedState.size() + 1 &&
               copy->serializedState.back() == 0x5a, "reopen captured state, never its permit");
    }
    insist(persistence::serializeProject(*decoded.project, path).bytes == saved.bytes &&
           permit->captures == 4 && permit->creates == 0, "missing effects remain opaque");
    const auto source = model.addAudioTrack("External", media::AudioChannelLayout::stereo);
    insist(model.appendProcessor(source,state).isValid(), "approved effect on source");
    const auto duplicate = model.duplicateAudioTrack(source);
    insist(duplicate.isValid(), "duplicate approved effect");
    const auto& clone = model.findTrack(duplicate)->inserts.processors.at(0);
    insist(!clone.externalPermit && clone.parameters[0].value == .125F &&
           clone.serializedState.back() == 0x5a && clone.id != model.findTrack(source)->inserts.processors[0].id,
           "duplicate captures edited state without copying permission");
    permit->refuse = true;
    const auto tracks = model.tracks().size();
    insist(!model.duplicateAudioTrack(source).isValid() && model.tracks().size() == tracks,
           "failed native snapshot cannot duplicate a stale track");
    const auto failed = persistence::serializeProject(model, path);
    insist(!failed.result.success() && failed.bytes.empty(), "capture failure aborts save");
}

int main() {
    project::ProjectState project{timeline::SampleRate{48000}};
    const auto id=project.addAudioTrack("Session",media::AudioChannelLayout::stereo);
    const auto path=std::filesystem::current_path()/"CW-memory.vitadaw";
    const auto plain=persistence::serializeProject(project,path);
    insist(plain.bytes.find("\"schemaVersion\": 3") != std::string::npos, "ordinary track stays v3");
    auto legacy=persistence::deserializeProject(plain.bytes);
    insist(legacy.project && !legacy.project->findTrack(id)->mix.polarityInverted,"old polarity neutral");
    auto mix=project.findTrack(id)->mix;
    mix.polarityInverted=true;
    insist(project.setTrackMix(id,mix),"invert");
    insist(persistence::serializeProject(project,path).bytes.find("\"schemaVersion\": 5") != std::string::npos,
           "polarity alone requires v5");
    midi::Region m;
    m.notes.push_back({100,1800,69,101,1});
    m.controls.push_back({0,64,127,1});
    m.grid=960;m.strength=32;m.transpose=-3;m.liveGrant=73;
    insist(project.setMidiRegion(id,m),"MIDI");
    processors::ProcessorState ext;
    ext.type.identifier=processors::externalEffectType;
    const std::vector<std::uint8_t> blob{1,2,3,7,0,254};
    ext.serializedState=processors::packExternalEffect("VST3","QA Effect","VST3-qa@1",blob);
    ext.parameters={{{1},.75f}};
    ext.bypassed=true;
    const auto added=project.appendProcessor(id,ext);
    insist(added.isValid(),"append missing processor");
    auto saved=persistence::serializeProject(project,path);
    insist(saved.bytes.find("\"schemaVersion\": 5")!=std::string::npos,"creative schema");
    auto loaded=persistence::deserializeProject(saved.bytes);
    insist(loaded.project!=nullptr,"decode");
    const auto* t=loaded.project->findTrack(id);
    m.liveGrant=0;
    insist(t&&t->mix.polarityInverted&&t->midiRegion==m,"recover MIDI edits without authorization");
    const auto* restored=loaded.project->findProcessor(added);
    ext.id=added;
    insist(restored&&*restored==ext&&!restored->externalPermit,"preserve absent, never authorize in JSON");
    insist(persistence::serializeProject(*loaded.project,path).bytes==saved.bytes,"lossless re-save");
    insist(loaded.project->duration().value>0,"instrument duration");
    m.sound = midi::Sound::heritage;
    m.state.assign(4097, 0xfa);
    m.liveGrant = 99;
    insist(legacy.project->setMidiRegion(id,m), "MIDI instrument state");
    const auto midiOnly = persistence::serializeProject(*legacy.project, path);
    insist(midiOnly.bytes.find("\"schemaVersion\": 5") != std::string::npos &&
           midiOnly.bytes.find("liveGrant") == std::string::npos, "MIDI alone requires v5");
    const auto reopened = persistence::deserializeProject(midiOnly.bytes);
    m.liveGrant = 0;
    insist(reopened.project && reopened.project->findTrack(id)->midiRegion == m,
           "reopen multi-chunk instrument state without permission");
    externalSnapshot(path);
    std::cout<<"PASS v3 defaults and v5 polarity, editable MIDI, absent VST3, state, no serialized grants\n";
}
