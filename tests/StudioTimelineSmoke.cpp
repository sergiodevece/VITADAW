#include <juce_audio_formats/juce_audio_formats.h>
#include "vitadaw/platform/juce/TimelineComponent.h"
#include "vitadaw/platform/juce/JuceAudioDeviceAdapter.h"
#include <iostream>
#include <stdexcept>

namespace vitadaw::platform::juce_adapter {
// Same hardware-free boot sequence as TemporalJuceIntegrationTests.
class PersistenceIntegrationAccess {
public:
    static bool start(JuceAudioDeviceAdapter& adapter) {
        adapter.beginDeviceReinitialisation();
        adapter.deviceSampleRate_ = timeline::SampleRate{48000};
        std::string error;
        if (!adapter.reprepareForCurrentDevice(error)) return false;
        adapter.realtimeEngine_.deviceInitialisingPreservingTransport();
        return true;
    }
    static bool block(JuceAudioDeviceAdapter& adapter) {
        std::array<float, 64> left{}, right{};
        std::array<float*, 2> output{left.data(), right.data()};
        adapter.realtimeEngine_.processBlock({output.data(),2,left.size()},timeline::SampleRate{48000});
        return std::any_of(left.begin(),left.end(),[](float sample) {
            return std::isfinite(sample) && std::abs(sample) > 1.e-6f;
        });
    }
};
}
namespace {
using namespace vitadaw;
using namespace platform::juce_adapter;

void expect(bool pass, const char* name) {
    if (!pass) throw std::runtime_error(name);
    std::cout << "PASS " << name << std::endl;
}

void run(const std::filesystem::path& dir, bool capture) {
    JuceAudioDeviceAdapter adapter;
    expect(PersistenceIntegrationAccess::start(adapter), "prepare virtual device");
    application::DawApplication app{adapter, timeline::SampleRate{48000}};
    // Use the same mix-history contract as Studio's AudioStatusComponent.
    app.enableStudioMixHistory();
    commands::CommandDispatcher dispatcher{app};
    auto issue = [&](const commands::Command& c) {
        const auto result = dispatcher.dispatch(c);
        if (result.status != commands::CommandStatus::accepted)
            throw std::runtime_error(result.message);
    };
    issue(commands::AddAudioTrack{"Line"});
    issue(commands::AddAudioTrack{"Aux mic"});
    issue(commands::AddAudioTrack{"Room", media::AudioChannelLayout::stereo});
    const auto source = dir / "Probe.wav";
    juce::WavAudioFormat format;
    std::unique_ptr<juce::OutputStream> stream = juce::File{source.string()}.createOutputStream();
    auto writer = format.createWriterFor(stream, juce::AudioFormatWriterOptions{}
        .withNumChannels(1).withSampleRate(48000).withBitsPerSample(24));
    juce::AudioBuffer<float> data(1, 96000);
    juce::Random rng{549};
    for (int i = 0; i < data.getNumSamples(); ++i)
        data.setSample(0, i, 0.3f * (rng.nextFloat() - 0.5f) * std::exp(-i / 26000.f));
    expect(writer && writer->writeFromAudioSampleBuffer(data, 0, data.getNumSamples()) &&
           writer->flush(), "synthetic input");
    writer.reset();
    juce::MemoryBlock original;
    expect(juce::File{source.string()}.loadFileAsData(original), "read original fixture");
    issue(commands::ImportAudioToTrack{source, {1}, {0}});
    issue(commands::SetTrackIdentity{{2}, "Aux mic", 3});
    TimelineComponent panel{dispatcher, app};
    panel.commandCompleted=[](const auto& result) {
        if (result.status != commands::CommandStatus::accepted)
            std::cerr << "Command rejection: " << result.message << std::endl;
    };
    panel.setSize(745, 460);
    panel.setVisible(true); // getComponentAt requires visibility, no desktop peer needed.
    panel.setTransportState(app.transport());
    using Point = juce::Point<float>;
    auto event = [&](Point p, Point down, int mods, int clicks) {
        auto time = juce::Time::getCurrentTime();
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
            p, juce::ModifierKeys::leftButtonModifier | mods, 1, 0, 0, 0, 0,
            &panel, &panel, time, down, time, clicks, p != down);
    };
    auto click = [&](Point pt, int clicks = 1) {
        panel.mouseDown(event(pt,pt,0,clicks));
        panel.mouseUp(event(pt,pt,0,clicks));
    };
    auto drag = [&](Point start, Point end, int mods = 0) {
        panel.mouseDown(event(start,start,mods,1));
        panel.mouseDrag(event(end,start,mods,1));
        panel.mouseUp(event(end,start,mods,1));
    };
    auto cmd = [&](int key) {
        return panel.keyPressed(juce::KeyPress{key,juce::ModifierKeys::commandModifier,0});
    };
    click({95,113});
    click({124,211});
    expect(app.armedTrack() == tracks::TrackId{1} &&
           app.secondArmedTrack() == tracks::TrackId{2}, "two header input arms");
    click({95,113});
    expect(!app.armedTrack() && !app.secondArmedTrack(), "disarm clears pair");
    click({108,309});
    expect(app.armedTrack() == tracks::TrackId{3} && !app.secondArmedTrack(),
           "centre of the wide stereo REC button arms both inputs");
    click({108,309});
    expect(!app.armedTrack(), "centre of stereo REC button disarms the track");
    click({20,113});
    expect(app.project().tracks()[0].mix.muted, "header mute");
    click({20,113});
    click({57,113});
    expect(app.project().tracks()[0].mix.solo, "header solo");
    click({57,113});
    click({73,85},2);
    juce::TextEditor* rename = nullptr;
    for (auto* child : panel.getChildren()) {
        auto* e = dynamic_cast<juce::TextEditor*>(child);
        if (e && e->isVisible() && e->getTitle() == "Track name") rename = e;
    }
    expect(rename && !panel.keyPressed(juce::KeyPress{juce::KeyPress::deleteKey}),
           "inline rename blocks destructive accelerator");
    rename->setText("Input A", false);
    rename->onReturnKey();
    expect(app.project().tracks()[0].name == "Input A", "rename commit");
    expect(cmd('Z') && app.project().tracks()[0].name == "Line", "rename undo");
    drag({73,85},{73,183});
    expect(app.project().tracks()[0].id == tracks::TrackId{2}, "header reorder");
    expect(cmd('Z') && app.project().tracks()[0].id == tracks::TrackId{1}, "reorder undo");
    click({315,127});
    expect(panel.selectedRegion() != nullptr, "region selected");
    drag({218,84},{264,84});
    expect(app.project().tracks().front().clips.front().envelope.fadeIn == 24000,
           "graphic fade at 500 ms");
    drag({290,130}, {500,130}, juce::ModifierKeys::altModifier);
    expect(app.project().tracks().front().clips.size() == 2 &&
           app.project().tracks().front().clips.back().projectStart.value == 100800,
           "option drag clones region");
    expect(cmd('Z') && app.project().tracks()[0].clips.size() == 1, "clone undo");
    click({304,127});
    expect(cmd('C'), "copy before moving to another track");
    drag({304,127}, {304,225});
    expect(panel.selectedTrackId()==tracks::TrackId{2} && panel.selectedRegion() &&
           app.project().tracks()[1].clips.size()==1, "selection follows cross-track drag");
    expect(cmd('V') && app.project().tracks()[1].clips.size()==1,
           "stale paste never duplicates changed source");
    expect(cmd('Z') && panel.selectedTrackId()==tracks::TrackId{1} && panel.selectedRegion() &&
           app.project().tracks()[0].clips.size()==1, "selection follows undo of cross-track drag");
    click({304,127});
    expect(cmd('C') && !cmd('S'), "copy and forward Cmd+S to parent");
    expect(PersistenceIntegrationAccess::start(adapter), "restart after structural edits");
    PersistenceIntegrationAccess::block(adapter);
    issue(commands::SeekToProjectFrame{{144000}});
    PersistenceIntegrationAccess::block(adapter);
    panel.setTransportState(app.transport());
    expect(cmd('V') && app.project().tracks()[0].clips.size() == 2 &&
           app.project().tracks()[0].clips[1].projectStart.value == 144000,
           "paste at playhead");
    drag({728,166},{257,86});
    expect(cmd('D') && app.project().tracks()[0].clips.size() == 4,
           "marquee duplicate pair");
    expect(cmd('Z') && app.project().tracks()[0].clips.size() == 2,
           "marquee duplicate undo");
    // A real virtual callback between each UI edit. One Play, no restarts.
    expect(PersistenceIntegrationAccess::start(adapter), "prepare live edit fixture");
    PersistenceIntegrationAccess::block(adapter);
    app.synchroniseTransport();
    issue(commands::SeekToProjectFrame{{48000}});
    PersistenceIntegrationAccess::block(adapter);
    app.synchroniseTransport();
    issue(commands::Play{});
    std::int64_t expectedFrame = 48000;
    auto tick = [&] {
        const auto signal = PersistenceIntegrationAccess::block(adapter);
        app.synchroniseTransport();
        panel.setTransportState(app.transport());
        expectedFrame += 64;
        if (app.transport().playback != transport::PlaybackState::playing ||
            app.transport().position.value != expectedFrame)
            throw std::runtime_error("Live gesture interrupted the transport");
        return signal;
    };
    expect(tick(), "live gesture fixture has PCM");
    click({281,127});
    const auto splitFrame = expectedFrame;
    expect(panel.selectedRegion() &&
           panel.keyPressed(juce::KeyPress{'S',0,'s'}) &&
           app.project().tracks()[0].clips.size() == 3 &&
           app.project().tracks()[0].clips[1].sourceOffset.value == splitFrame,
           "live S splits at the current playhead and preserves the source offset");
    expect(tick(), "split retains PCM");
    drag({350,127},{365,127});
    expect(app.project().tracks()[0].clips[1].projectStart.value == splitFrame + 7200,
           "live horizontal move");
    expect(!tick(), "intentional gap after live move");
    expect(cmd('Z') && tick(), "live Undo restores PCM");
    expect(panel.keyPressed(juce::KeyPress{'Z',juce::ModifierKeys::commandModifier |
             juce::ModifierKeys::shiftModifier,0}) && !tick(), "live Redo restores the gap");
    expect(cmd('Z') && tick(), "live Undo restores second half");
    drag({350,127},{350,225});
    expect(app.project().tracks()[1].clips.size() == 1 &&
           panel.selectedTrackId() == tracks::TrackId{2} && tick(),
           "live drag between mono tracks keeps PCM");
    expect(cmd('Z') && tick(), "undo live cross-track drag");
    expect(panel.keyPressed(juce::KeyPress{juce::KeyPress::rightKey}) &&
           app.project().tracks()[0].clips[1].projectStart.value == splitFrame + 1 && tick(),
           "arrow nudges the selected region by one project frame");
    expect(cmd('Z') && tick(), "undo frame nudge");
    expect(panel.keyPressed(juce::KeyPress{juce::KeyPress::downKey,juce::ModifierKeys::altModifier,0}) &&
           panel.selectedTrackId() == tracks::TrackId{2} &&
           app.project().tracks()[1].clips.size() == 1 && tick(),
           "Option-down moves one region to the next compatible track");
    expect(cmd('Z') && tick(), "undo keyboard track move");
    drag({728,166},{225,86});
    drag({269,127},{274,127});
    expect(app.project().tracks()[0].clips[0].projectStart.value == 2400 &&
           app.project().tracks()[0].clips[1].projectStart.value == splitFrame + 2400 &&
           app.project().tracks()[0].clips[2].projectStart.value == 146400,
           "live marquee and move all regions by one delta");
    tick();
    expect(panel.keyPressed(juce::KeyPress{juce::KeyPress::leftKey,juce::ModifierKeys::shiftModifier,0}) &&
           app.project().tracks()[0].clips[0].projectStart.value == 1920 &&
           app.project().tracks()[0].clips[1].projectStart.value == splitFrame + 1920 &&
           app.project().tracks()[0].clips[2].projectStart.value == 145920 && tick(),
           "Shift-arrow nudges the group by 10 ms");
    expect(cmd('Z') && tick(), "one undo restores the entire nudge");
    expect(cmd('C') && cmd('V') && app.project().tracks()[0].clips.size() == 6,
           "live group copy and paste");
    tick();
    expect(panel.keyPressed(juce::KeyPress{juce::KeyPress::deleteKey}) &&
           app.project().tracks()[0].clips.size() == 3, "delete only the live pasted group");
    tick();
    auto* marker = [&]() -> juce::TextEditor* {
        for (auto* child : panel.getChildren())
            if (auto* field = dynamic_cast<juce::TextEditor*>(child);
                field && field->getTitle() == "Marker name") return field;
        return nullptr;
    }();
    expect(marker && marker->isEnabled(), "marker entry active during playback");
    marker->setText("Cue",false);
    marker->onReturnKey();
    expect(app.project().markers().size() == 1 &&
           app.project().markers().front().frame.value == expectedFrame &&
           cmd('Z') && app.project().markers().empty(), "live marker and undo");
    tick();
    // The full-length copy starts at x=519. Trim and fade it without
    // touching either half of the split or writing to the source file.
    drag({521,125},{531,125});
    expect(app.project().tracks()[0].clips[2].projectStart.value == 151200 &&
           app.project().tracks()[0].clips[2].sourceOffset.value == 4800, "live trim left");
    tick();
    expect(cmd('Z') && tick(), "undo live trim left");
    drag({717,125},{707,125});
    expect(app.project().tracks()[0].clips[2].duration.value == 91200, "live trim right");
    tick();
    expect(cmd('Z') && tick(), "undo live trim right");
    drag({522,84},{544,84});
    expect(app.project().tracks()[0].clips[2].envelope.fadeIn == 12000, "live fade handle");
    tick();
    expect(cmd('Z') && tick(), "undo live fade");
    drag({73,85},{73,183});
    expect(app.project().tracks()[0].id == tracks::TrackId{2} && tick(), "live header reorder");
    expect(cmd('Z') && app.project().tracks()[0].id == tracks::TrackId{1} && tick(),
           "undo live header reorder");
    click({187,113});
    expect(app.project().tracks()[0].mix.polarityInverted &&
           !app.project().tracks()[1].mix.polarityInverted && tick(),
           "live polarity button targets just its track");
    expect(cmd('Z') && !app.project().tracks()[0].mix.polarityInverted && tick(),
           "live polarity undo");
    click({187,309});
    expect(app.project().tracks()[2].mix.polarityInverted,
           "stereo polarity button changes the linked pair");
    tick();
    expect(panel.keyPressed(juce::KeyPress{'O'}) &&
           !app.project().tracks()[2].mix.polarityInverted && tick(),
           "keyboard restores the selected stereo track polarity");
    // Use the real overlay bounds and convert the timeline pointer into
    // the same local coordinates JUCE delivers to the focused child.
    click({143,85});
    auto* overlay = dynamic_cast<AutomationLane*>(panel.getComponentAt(314,120));
    expect(overlay != nullptr, "volume lane displayed on the selected track");
    auto gesture = [&](Point start, Point end, int mods = 0) {
        auto relative = [&](Point p) { return event(p,start,mods,1).getEventRelativeTo(overlay); };
        const auto revision = app.timelineRevision();
        overlay->mouseDown(relative(start));
        if (start != end) {
            overlay->mouseDrag(relative(end));
            tick();
        }
        if (app.timelineRevision() != revision) throw std::runtime_error("Automation committed before release");
        overlay->mouseUp(relative(end));
        tick();
    };
    gesture({314,120},{314,120});
    gesture({414,130},{414,130});
    auto curve = [&]() -> const auto& { return app.project().tracks()[0].automation; };
    expect(curve() && curve()->gainPoints.size() == 2 &&
           curve()->gainPoints[0].frame.value == 48000 && curve()->gainPoints[1].frame.value == 96000,
           "inline automation follows the timeline transform in Play");
    gesture({314,120},{324,120},juce::ModifierKeys::shiftModifier);
    expect(curve() && curve()->gainPoints.size() == 2 &&
           curve()->gainPoints[0].frame.value == 52800 &&
           curve()->gainPoints[1].frame.value == 100800, "drag two automation points in Play");
    expect(overlay->keyPressed(juce::KeyPress{juce::KeyPress::deleteKey}) && !curve(),
           "Delete affects the selected points only");
    tick();
    expect(cmd('Z') && curve() && curve()->gainPoints.size() == 2, "undo point deletion in Play");
    tick();
    click({167,85});
    gesture({364,110},{364,110});
    expect(curve() && curve()->gainPoints.size() == 2 && curve()->panPoints.size() == 1 &&
           curve()->panPoints[0].frame.value == 72000, "pan curve retains volume nodes");
    const auto unchanged = curve();
    overlay->mouseDown(event({364,110},{364,110},0,1).getEventRelativeTo(overlay));
    overlay->mouseDrag(event({384,127},{364,110},0,1).getEventRelativeTo(overlay));
    issue(commands::EditMarker{{app.transport().position,"New revision"}});
    const auto markerRevision = app.timelineRevision();
    overlay->mouseUp(event({384,127},{364,110},0,1).getEventRelativeTo(overlay));
    expect(curve() == unchanged && app.timelineRevision() == markerRevision,
           "intervening document revision cancels a stale automation preview");
    tick();
    expect(cmd('Z') && app.project().markers().empty(), "only the marker entered history");
    tick();
    click({167,85});
    expect(panel.getComponentAt(364,110) == &panel, "closing the curve restores region editing");
    const auto beforeZoom = app.timelineRevision();
    expect(panel.keyPressed(juce::KeyPress{'+'}) && panel.keyPressed(juce::KeyPress{'-'}) &&
           app.timelineRevision() == beforeZoom, "live zoom has no document side effects");
    tick();
    issue(commands::Stop{});
    PersistenceIntegrationAccess::block(adapter);
    app.synchroniseTransport();
    panel.setTransportState(app.transport());
    juce::MemoryBlock edited;
    expect(juce::File{source.string()}.loadFileAsData(edited) && original == edited,
           "all Arrange gestures left the original WAV byte-identical");
    panel.selectTrack({2});
    expect(panel.selectedTrackId() == tracks::TrackId{2}, "external selection");
    for (int width : {745, 1180}) {
        panel.setSize(width,460);
        panel.fitSession();
        std::vector<juce::Rectangle<int>> boxes;
        for (auto* child : panel.getChildren()) {
            if (!child->isVisible() || child->getY() > 30) continue;
            const auto box = child->getBounds();
            if (box.getWidth() < 24 || !panel.getLocalBounds().contains(box))
                throw std::runtime_error("toolbar clipped");
            for (auto prev : boxes) if (prev.intersects(box))
                throw std::runtime_error("toolbar overlap");
            boxes.push_back(box);
        }
        auto img=panel.createComponentSnapshot(panel.getLocalBounds());
        expect(img.isValid() && img.getWidth()==width && !boxes.empty(),
               "toolbar and render at test width");
        if (capture) {
            auto out=juce::File{(dir/("timeline-"+std::to_string(width)+".png")).string()}.createOutputStream();
            juce::PNGImageFormat png;
            expect(out && png.writeImageToStream(img,*out),"PNG");
        }
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        juce::ScopedJuceInitialiser_GUI gui;
        const auto dir = std::filesystem::temp_directory_path() /
            ("studio-arrange-" + juce::Uuid{}.toString().toStdString());
        const bool capture = argc==2 && std::string(argv[1])=="--retain-views";
        expect(std::filesystem::create_directory(dir), "private fixture directory");
        run(dir,capture);
        if (capture) std::cout << "VIEWS " << dir.string() << '\n';
        else std::filesystem::remove_all(dir);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Timeline smoke failed: " << e.what() << '\n';
        return 1;
    }
}
