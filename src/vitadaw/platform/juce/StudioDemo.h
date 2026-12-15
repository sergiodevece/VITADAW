#pragma once
#include "vitadaw/platform/files/PortableCopy.h"
#include "vitadaw/platform/juce/MidiMedia.h"
#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include "vitadaw/processors/AudioPro.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <array>
#include <cmath>
#include <iostream>

namespace vitadaw::platform::juce_adapter {
// Explicit diagnostic only. Public-domain score: J. S. Bach, Well-Tempered
// Clavier I, BWV 846, Prelude mm. 1–4, Franz Kroll, BGA 14 (1866).
// Repeat those bars, separate the registers, double at the octave and render
// synthetic timbres locally. No samples, recording devices or external plugins.
inline bool makeStudioDemo(application::DawApplication& app,
    commands::ICommandDispatcher& dispatcher, const juce::File& dir) {
    auto issue=[&](const commands::Command& c){
        const auto result=dispatcher.dispatch(c);
        if(result.status==commands::CommandStatus::accepted)return true;
        std::cerr<<"Demo rejected command "<<c.index()<<" "<<result.message<<" "
                 <<persistence::codeName(result.persistence.code)<<std::endl;return false;
    };
    constexpr int hz=48000,step=8000,bar=step*16,frames=8*bar+hz*2;
    constexpr int keys[4][5]={{60,64,67,72,76},{60,62,69,74,77},
                              {59,62,67,74,77},{60,64,67,72,76}};
    constexpr int voice[8]={0,1,2,3,4,2,3,4};
    const auto& p=app.project();
    if(!p.tracks().empty()||p.sampleRate().hertz()!=hz)return false;
    if(!issue(commands::SetTempo{p.musicalTime().tempo.events.front().id,{90.0}}))return false;
    std::array<juce::AudioBuffer<float>,5> stems;
    for(int k=0;k<5;++k){stems[k].setSize(k==4?2:1,frames);stems[k].clear();}
    auto tone=[&](int layer,int onset,int note,double gain,double attack,double decay,double length){
        const auto omega=juce::MathConstants<double>::twoPi*440.*std::exp2((note-69.)/12.)/hz;
        const int end=std::min(frames-onset,int(length*hz));
        auto* out=stems[layer].getWritePointer(0)+onset;
        for(int i=0;i<end;++i){
            const auto time=double(i)/hz;
            const auto x=omega*i;
            const auto amp=gain*(1.-std::exp(-time/attack))*std::exp(-time/decay)*
                      std::min(1.,(end-i)/(hz*.068));
            const auto harmonics=layer==0 ? .19*std::sin(2*x)+.07*std::sin(3*x) :
                layer==1 ? .20*std::sin(2.001*x)+.06*std::sin(3*x) :
                layer==2 ? std::exp(-time/.12)*(.30*std::sin(2.0005*x)+.17*std::sin(3.003*x)+.07*std::sin(4.007*x)):
                .36*std::sin(x*1.0018);
            out[i]+=float(amp*(std::sin(x)+harmonics));
        }
    };
    midi::Notes score;
    for(int m=0;m<8;++m)for(int n=0;n<16;++n) {
        const auto i=voice[n%8],key=keys[m%4][i],at=m*bar+n*step;
        const auto start=(m*16+n)*(midi::quarter/4);
        const auto dur=(i<2?(8-i):1)*(midi::quarter/4);
        score.push_back({start,start+dur,key,i<2?78:70,1});
        if(i==0)tone(0,at,key-24,.32,.012,.82,1.33);
        if(i==1)tone(1,at,key-12,.26,.008,.71,1.16);
        if(i>=2) {
            tone(2,at,key,n%8==2?.29:.235,.002,.205,1.26);
            if(m>=4)tone(3,at,key+12,.137,.018,.265,1.42);
        }
    }
    for(int c=0;c<2;++c) {
        auto* target=stems[4].getWritePointer(c);
        for(int i=0;i<frames;++i) {
            float sum{};
            for(int j=0;j<12;++j) {
                const auto k=i-(1319+j*1477+c*(230+37*j));
                if(k>=0)sum+=(j%2?-.25f:.31f)*(1.f-j*.075f)*
                    (stems[2].getSample(0,k)+.5f*stems[1].getSample(0,k)+.52f*stems[3].getSample(0,k));
            }
            target[i]=sum;
        }
    }
    constexpr const char* names[]={"Bass  /  Reed","Tenor  /  Felt","Upper  /  Keys","Octave  /  Air","Room  /  Stereo"};
    constexpr const char* files[]={"Reed.wav","Felt.wav","Keys.wav","Air.wav","Room.wav"};
    constexpr float gain[]={-2,-5,-4,-9,-8},pan[]={0,-.25f,.2f,-.35f,0};
    std::array<tracks::TrackId,5> ids{};
    for(int i=0;i<5;++i){
        auto file=dir.getChildFile(files[i]);
        if(file.exists())return false;
        const int skip=i==3?bar*4:0;
        std::unique_ptr<juce::OutputStream> os=file.createOutputStream();
        if(!os)return false;
        juce::WavAudioFormat format;
        auto writer=format.createWriterFor(os,juce::AudioFormatWriterOptions{}
            .withNumChannels(stems[i].getNumChannels()).withSampleRate(hz).withBitsPerSample(24));
        if(!writer||!writer->writeFromAudioSampleBuffer(stems[i],skip,frames-skip)||!writer->flush())return false;
        writer.reset();
        if(!issue(commands::ImportAudioFile{file.getFullPathName().toStdString(),{skip},true}))return false;
        const auto id=ids[i]=p.tracks().back().id;
        if(!issue(commands::SetTrackIdentity{id,names[i],static_cast<std::uint8_t>(i+1)})||
            !issue(commands::SetTrackGain{id,{gain[i]}})||!issue(commands::SetTrackPan{id,{pan[i]}}))return false;
    }
    if(!issue(commands::AddBus{"Parallel"})||
       !issue(commands::AddTrackSend{ids[2],p.routing().buses().front().id,routing::SendTapPoint::postFaderPostPan,{-17}})||
       !issue(commands::AddProcessor{ids[0],{processors::gainer80Type}})||
       !issue(commands::AddProcessor{ids[1],{processors::labTType}})||
       !issue(commands::AddProcessor{p.routing().buses().front().id,{processors::labTType}})||
       !issue(commands::SetProcessorParameter{p.tracks()[0].inserts.processors.front().id,{1},-1.5f})||
       !issue(commands::SetProcessorParameter{p.tracks()[1].inserts.processors.front().id,{1},23})||
       !issue(commands::SetProcessorParameter{p.routing().buses().front().inserts.processors.front().id,{1},34})||
       !issue(commands::SetMasterGain{{-3}}))return false;
    for(int i:{0,1,2}){
        if(!issue(commands::SplitClip{p.tracks()[i].clips.front().id,{4*bar}}))return false;
    }
    using Gain=commands::EditRegionGain;
    if(!issue(Gain{{p.tracks()[3].clips.front().id},Gain::Mode::fadeIn,double(bar)})||
       !issue(Gain{{p.tracks()[4].clips.front().id},Gain::Mode::fadeOut,double(bar)})||
       !issue(commands::SetLoopRangeMusical{{0},{32*musical::ppq}})||
       !issue(commands::EditMarker{{{0},"Prelude"}})||
       !issue(commands::EditMarker{{{bar*4},"Reprise"}})||
       !issue(commands::EditMarker{{{bar*8},"Decay"}}))return false;
    using Curve=mixer::TrackAutomation;
    if(!issue(commands::SetTrackAutomation{ids.front(),{},{},false,Curve::curves(
          {{{0},-4},{{bar},-2},{{bar*2},-5},{{3*bar},-1},{{4*bar},-4},{{5*bar},-2},{{7*bar},-3},{{bar*8},-6}}, {})})||
       !issue(commands::SetTrackAutomation{ids[2],{},{},false,Curve::curves({},
           {{{0},.2f},{{bar*2},-.18f},{{bar*4},.3f},{{bar*6},-.25f},{{bar*8},.08f}})}))return false;
    // Same 128 public-domain score events, editable in ticks. Keep the
    // instrument internal and quiet so the portable test has no plug-in dependency.
    ::vitadaw::midi::Region region;
    region.notes=score;
    if(!issue(commands::SetMidiRegion{{},region}))return false;
    const auto instrument=p.tracks().back().id;
    if(!issue(commands::SetTrackIdentity{instrument,"BWV 846  /  MIDI",6})||
       !issue(commands::SetTrackGain{instrument,{-22}})||
       !issue(commands::AddProcessor{processors::MasterTarget{},{processors::internalGainProcessorType}})||
       !issue(commands::SetProcessorParameter{p.masterInserts().processors.front().id,{1},-1.f}))return false;
    const auto folder=std::filesystem::path{dir.getFullPathName().toStdString()}/"Bach 846";
    const auto saved=platform::files::savePortableCopy(p.documentData(),folder);
    if(!saved.success()){std::cerr<<"Portable demo: "<<persistence::codeName(saved.code)<<std::endl;return false;}
    if(auto error=midi::exportSmf(folder/"BWV846.mid",score,p.musicalTime());!error.empty()){
        std::cerr<<error<<std::endl;return false;
    }
    const audio::OfflineRenderRequest range{{0},{frames},timeline::SampleRate{hz},2,257};
    const auto before=app.renderOffline(range);
    if(!before.success()||!issue(commands::LoadProject{{},true,commands::LoadProject::Source::emptySession})||
       !issue(commands::LoadProject{folder/"Bach 846.vitadaw",false})||
       p.tracks().size()!=6||p.tracks().back().midiRegion!=region||p.markers().size()!=3||!p.tracks()[0].automation||
       !p.tracks()[0].automation->hasPoints()||app.session().dirty())return false;
    const auto after=app.renderOffline(range);
    if(!after.success()||before.channels!=after.channels||after.channels.size()!=2||
       after.channels.front().size()!=frames)return false;
    float peak=0;double sum=0;
    for(auto& channel:after.channels)for(float x:channel){
        if(!std::isfinite(x))return false;
        peak=std::max(peak,std::abs(x));sum+=x*x;
    }
    if(peak<=0||peak>=1||!app.exportWav({folder/"Reference.wav",range}).success())return false;
    std::cerr<<"PASS Bach BWV 846, Kroll BGA 14 (1866), bars 1-4 twice. "
             <<p.tracks().size()<<" tracks, 8 audio regions, editable MIDI, portable WAVs, curves, 128 score notes, "
             <<frames<<" frames, stereo, peak "<<peak<<", RMS "<<std::sqrt(sum/(frames*2))
             <<", identical PCM after reload.\n";
    return true;
}
}
