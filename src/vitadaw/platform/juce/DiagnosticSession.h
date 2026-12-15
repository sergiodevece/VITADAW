#pragma once
#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include "vitadaw/processors/AudioPro.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <iostream>

namespace vitadaw::platform::juce_adapter {
// Explicit --check-ui diagnostic only. The caller owns a new UUID directory.
// Low-level broadband test noise and isolated impulses. Never sent to a device.
inline bool checkDiagnosticSession(application::DawApplication& app,
    commands::ICommandDispatcher& dispatcher, const juce::File& dir) {
    auto issue=[&](const commands::Command& c) {
        const auto result=dispatcher.dispatch(c);
        if (result.status!=commands::CommandStatus::accepted) {
            std::cerr<<"Rejected diagnostic command "<<c.index()<<" "<<result.message
                     <<" "<<persistence::codeName(result.persistence.code)<<std::endl;
            return false;
        }
        return true;
    };
    constexpr int frames=192000;
    const auto rate=timeline::SampleRate{48000};
    for (int channels=1; channels<=2; ++channels) {
        const auto file=dir.getChildFile(channels==1?"Probe.wav":"Stereo.wav");
        if (file.exists()) return false;
        std::unique_ptr<juce::OutputStream> stream=file.createOutputStream();
        if (!stream) return false;
        juce::WavAudioFormat format;
        auto writer=format.createWriterFor(stream,juce::AudioFormatWriterOptions{}
            .withNumChannels(channels).withSampleRate(48000).withBitsPerSample(24));
        if (!writer) return false;
        juce::AudioBuffer<float> data(channels,frames);
        juce::Random rng{77441};
        for (int c=0;c<channels;++c) for (int i=0;i<frames;++i) {
            const float scale=channels==1 ? std::exp(-i/60000.f) : (0.25f+0.75f*i/frames);
            data.setSample(c,i,(i==24000+c*463 || i==109247 ? 0.16f :
                (rng.nextFloat()-0.5f)*0.18f*scale));
        }
        if (!writer->writeFromAudioSampleBuffer(data,0,frames) || !writer->flush()) return false;
        writer.reset();
        if (!issue(commands::ImportAudioToTrack{file.getFullPathName().toStdString(),
            {static_cast<std::uint64_t>(channels)},{(channels-1)*24000}})) return false;
    }
    const auto& p=app.project();
    const auto t=p.tracks().at(0).id;
    const auto second=p.tracks().at(1).id;
    const auto id=p.tracks().at(0).clips.at(0).id;
    const auto bus=p.routing().buses().at(0).id;
    using Edit=commands::EditRegionGain;
    if (!issue(commands::DuplicateClip{id,{160000}})) return false;
    const auto copy=p.tracks().front().clips.back().id;
    if (!issue(Edit{{id,copy},Edit::Mode::crossfade}) ||
        !issue(Edit{{id},Edit::Mode::fadeIn,19000}) ||
        !issue(Edit{{copy},Edit::Mode::fadeOut,32000}) ||
        !issue(commands::SetTrackPan{t,{-0.30f}}) ||
        !issue(commands::SetTrackGain{second,{-6}}) ||
        !issue(commands::AddTrackSend{t,bus,routing::SendTapPoint::postFaderPostPan,{-18}}) ||
        !issue(commands::AddProcessor{t,{processors::gainer80Type}}) ||
        !issue(commands::AddProcessor{second,{processors::labTType}}) ||
        !issue(commands::SetProcessorParameter{p.tracks().front().inserts.processors.front().id,{1},-4}) ||
        !issue(commands::SetProcessorParameter{p.tracks().back().inserts.processors.front().id,{1},30})) return false;
    const std::filesystem::path project=dir.getChildFile("MONOLITH.vitadaw").getFullPathName().toStdString();
    if (!issue(commands::SetLoopRangeMusical{{0},{musical::ppq*8}}) ||
        !issue(commands::SetTrackAutomation{t,{-9.0F},{0.40F},false}) ||
        !issue(commands::EditMarker{{{160000},"Overlap"}}) ||
        !issue(commands::SaveProjectAs{project,commands::SaveProjectAs::Mode::createNew})) return false;
    const audio::OfflineRenderRequest range{{0},{p.duration().value},rate,2,257};
    const auto a=app.renderOffline(range);
    if (!a.success() || !issue(commands::LoadProject{{},false,commands::LoadProject::Source::emptySession}) ||
        !app.project().tracks().empty() || !issue(commands::LoadProject{project,false})) return false;
    const auto b=app.renderOffline(range);
    if (!b.success() || a.channels!=b.channels || b.channels.size()!=2 ||
        !p.tracks().at(0).automation || p.markers().size()!=1 || b.channels[0].size()!=352000 || app.session().dirty()) return false;
    float peak=0;
    for(const auto& ch:b.channels) for (float x:ch) {
        if (!std::isfinite(x)) return false;
        peak=std::max(peak,std::abs(x));
    }
    if (peak<=0 || peak>=1) return false;
    const auto render=app.exportWav({project.parent_path()/"Check.wav",range});
    if (!render.success()) return false;
    std::cerr<<"PASS save / new / reopen / render: 352000 frames, stereo, samples identical, peak "
             <<peak<<std::endl;
    return true;
}
} // namespace vitadaw::platform::juce_adapter
