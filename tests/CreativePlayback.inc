#include <juce_audio_formats/juce_audio_formats.h>
// CW-01. Real dispatcher and JUCE device adapter. The test owns a single
// software render thread. No sound card, microphone or user files.
void creativePlayback(Adapter& adapter, application::DawApplication& app) {
    using namespace commands;
    check(Access::open(adapter,48000),"synthetic consumer bootstrap");
    auto& engine=Access::engine(adapter);
    engine.deviceConsumerStarted();
    app.enableStudioMixHistory();
    CommandDispatcher dispatch{app};
    auto issue=[&](Command command) {
        const auto result=dispatch.dispatch(command);
        if (result.status!=CommandStatus::accepted) {
            std::cerr<<"unexpected rejection "<<result.message<<std::endl;
            std::exit(1);
        }
    };
    const auto dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
        .getChildFile("CW-live-"+juce::Uuid{}.toString());
    check(dir.createDirectory().wasOk(),"fixture directory");
    const auto file=dir.getChildFile("asymmetric.wav");
    const auto sample=[](int n) {
        return float(4096+((n*137+n/17)%2048))/32768.f;
    };
    {
        juce::AudioBuffer<float> data(2,24000);
        for(int i=0;i<data.getNumSamples();++i) {
            data.setSample(0,i,sample(i));
            data.setSample(1,i,-.5f*sample(i));
        }
        juce::WavAudioFormat format;
        std::unique_ptr<juce::OutputStream> stream=file.createOutputStream();
        auto writer=format.createWriterFor(stream,juce::AudioFormatWriterOptions{}.withSampleRate(48000).withNumChannels(2).withBitsPerSample(24));
        check(writer && writer->writeFromAudioSampleBuffer(data,0,data.getNumSamples()),"write WAV");
    }
    juce::MemoryBlock before;
    check(file.loadFileAsData(before),"read fixture");
    issue(ImportAudioFile{file.getFullPathName().toStdString(),{0},true});
    engine.deviceInitialisingPreservingTransport();
    engine.deviceConsumerStarted();
    process(adapter,0);
    app.synchroniseTransport();
    issue(Play{});
    const auto origin=engine.transportSnapshot();
    int cursor=0;
    bool moved=false;
    auto render=[&](int size,float gain=1.f,int settling=0) {
        std::array<float,1024> l{},r{};
        std::array<float*,2> channels{l.data(),r.data()};
        engine.processBlock({channels.data(),2,static_cast<std::size_t>(size)},timeline::SampleRate{48000});
        app.synchroniseTransport();
        const auto observed=engine.transportSnapshot();
        check(observed.playing && observed.position.value==cursor+size &&
              observed.commandGeneration==origin.commandGeneration &&
              observed.temporalRevision==origin.temporalRevision,"clock or lifecycle jumped");
        for (int i=0;i<size;++i) {
            const int pos=cursor+i;
            const auto v=moved&&pos>=257 ? (pos<330 ? 0.f:sample(pos-73)):sample(pos);
            const auto expected=v*gain;
            const bool valid=std::isfinite(l[i])&&std::isfinite(r[i])&&
                (i<settling ? (l[i]>.01f && r[i]<-.005f) :
                 (std::abs(l[i]-expected)<4e-5f && std::abs(r[i]+.5f*expected)<4e-5f));
            if(!valid) {
                std::cerr<<"frame="<<pos<<" got "<<l[i]<<","<<r[i]<<" expected L="<<expected<<std::endl;
                std::exit(1);
            }
        }
        cursor+=size;
    };
    render(128);
    issue(SplitClip{{1},{257}});
    render(127);
    issue(MoveClip{{2},timeline::ProjectFramePosition{330}});
    moved=true;
    render(129);
    render(0);
    render(513);
    const auto token=app.history().currentStateToken();
    check(dispatch.dispatch(MoveClip{{777},timeline::ProjectFramePosition{12}}).status==CommandStatus::rejected &&
          app.history().currentStateToken()==token,"rejected edit must not consume history");
    render(128);
    issue(AddProcessor{tracks::TrackId{1},{processors::internalGainProcessorType}});
    render(128);
    const auto id=app.project().findTrack({1})->inserts.processors.at(0).id;
    issue(SetProcessorParameter{id,processors::gainParameterId,-6.f});
    render(513,.50118723f,240);
    issue(SetProcessorBypass{id,true});
    render(513,1.f,240);
    issue(SetProcessorBypass{id,false});
    render(513,.50118723f,240);
    issue(RemoveProcessor{id});
    render(513,1.f,240);
    issue(Undo{});
    render(513,.50118723f,240);
    issue(Redo{});
    render(513,1.f,240);
    auto checkPolarity = [&](bool invert) {
        issue(SetTrackPolarity{{1},invert});
        std::array<float,241> left{},right{};
        std::array<float*,2> channels{left.data(),right.data()};
        engine.processBlock({channels.data(),2,left.size()},timeline::SampleRate{48000});
        app.synchroniseTransport();
        for (int i=0;i<241;++i) {
            const float coefficient=(invert ? 1.f : -1.f)*(1.f-std::min(240,i+1)/120.f);
            const auto v=sample(cursor+i-73)*coefficient;
            check(std::abs(left[i]-v)<4e-5f && std::abs(right[i]+.5f*v)<4e-5f,
                  "polarity 5 ms ramp or linked channels");
        }
        cursor+=241;
    };
    checkPolarity(true);
    render(113,-1.f);
    checkPolarity(false);
    render(31);
    // Eight ordinary slots per new Studio chain. Each accepted operation
    // must keep the original wave and clock. A ninth does not mutate them.
    const auto track=tracks::TrackId{1};
    issue(AddProcessor{track,{processors::internalGainProcessorType}});
    const auto first=app.project().findTrack(track)->inserts.processors.front().id;
    render(128);
    for(int i=1;i<8;++i) {
        issue(CopyProcessor{first,track});
        render(127);
    }
    const auto head=app.history().currentStateToken();
    check(dispatch.dispatch(CopyProcessor{first,track}).status==CommandStatus::rejected &&
          app.project().findTrack(track)->inserts.processors.size()==8 &&
          app.history().currentStateToken()==head,"ninth insert rejected atomically");
    render(128);
    issue(Undo{});render(33);
    issue(Redo{});render(33);
    midi::Region midiProbe;
    midiProbe.notes.push_back({musical::ppq*2,musical::ppq*3,69,100,1});
    issue(SetMidiRegion{{},midiProbe});
    const auto instrument=app.project().tracks().back().id;
    render(65);
    midiProbe.transpose=2;
    issue(SetMidiRegion{instrument,midiProbe});
    render(127);
    issue(Undo{});
    check(app.project().findTrack(instrument)->midiRegion->transpose==0,"MIDI undo");
    render(129);
    issue(Redo{});
    check(app.project().findTrack(instrument)->midiRegion->transpose==2,"MIDI redo");
    render(64);
    juce::MemoryBlock after;
    check(file.loadFileAsData(after)&&before==after,"WAV changed");
    issue(Stop{});process(adapter,128);
    app.synchroniseTransport();
    issue(SetTempo{{1},{60.}});
    check(app.project().duration().value>=144000,"MIDI reschedule after tempo change");
    std::cout<<"PASS polarity ramp, eight insert copies and cap, MIDI track, history and tempo"<<std::endl;
    std::cout<<"PASS CW-01 stereo signal, clock, split, move, invalid edit, Gain, bypass, remove, Undo/Redo, frames="<<cursor<<std::endl;
}
