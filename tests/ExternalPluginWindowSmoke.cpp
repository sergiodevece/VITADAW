// Explicit opt-in. This creates a brief native window and loads only the
// specified trusted LAB-T bundle in the sibling scanner and local monitor worker.
#include "vitadaw/platform/juce/ExternalPluginWindow.h"
#include "vitadaw/platform/juce/JuceAudioDeviceAdapter.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <iostream>

namespace vitadaw::platform::juce_adapter {
class MonitoringIntegrationAccess {
public:
    static void virtualStereoOutput(JuceAudioDeviceAdapter& adapter) {
        adapter.deviceLatencyReadModel_.configurationAvailable=true;
        adapter.deviceLatencyReadModel_.sampleRateHz=48000;
        adapter.deviceLatencyReadModel_.confirmedBufferSizeFrames=512;
    }
};
}


namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
    std::cout << "PASS " << message << std::endl;
}
void click(juce::Component& panel, const juce::String& name) {
    for (auto* control : panel.getChildren()) {
        auto* button = dynamic_cast<juce::TextButton*>(control);
        if (button && button->getButtonText() == name && button->isEnabled()) {
            button->onClick();
            return;
        }
    }
    throw std::runtime_error("Missing or unavailable button: " + name.toStdString());
}

void run(const juce::File& bundle, const juce::File& dir) {
    using namespace vitadaw;
    using namespace platform::juce_adapter;
    require(bundle.isDirectory() && bundle.getFileName() == "VitaPlug LAB-T.vst3", "trusted LAB-T fixture");
    JuceAudioDeviceAdapter adapter;
    application::DawApplication app{adapter, timeline::SampleRate{48000}};
    commands::CommandDispatcher dispatcher{app};
    ExternalPluginWindow dialog(dispatcher, app);
    auto* panel = dialog.getContentComponent();
    require(panel != nullptr, "native dialog");
    juce::ComboBox* plugins{};
    juce::ComboBox* params{};
    juce::ComboBox* tail{};
    juce::TextButton* scan{};
    juce::Slider* value{};
    for (auto* control : panel->getChildren()) {
        if (auto* box = dynamic_cast<juce::ComboBox*>(control)) {
            if (box->getTextWhenNothingSelected().contains("VST3")) plugins = box;
            else if (box->getTitle()=="Tail length") tail=box;
            else params = box;
        }
        if (auto* button = dynamic_cast<juce::TextButton*>(control); button && button->getButtonText() == "Scan")
            scan = button;
        if (auto* slider = dynamic_cast<juce::Slider*>(control)) value = slider;
    }
    require(plugins && params && scan && value && !scan->isEnabled(), "idle controls");
    const auto expected = bundle.getFileName() + "   /   " + bundle.getParentDirectory().getFullPathName();
    for (int i = 0; i < plugins->getNumItems(); ++i)
        if (plugins->getItemText(i) == expected)
            plugins->setSelectedItemIndex(i, juce::sendNotificationSync);
    require(scan->isEnabled() && !value->isEnabled(), "discovery only");
    scan->onClick();
    require(!scan->isEnabled() && dialog.isBusy(), "asynchronous scan");
    dialog.closeButtonPressed();
    require(dialog.isVisible(), "cannot close while scanning");
    for (int i = 0; i < 500 && !scan->isEnabled(); ++i) {
        juce::Thread::sleep(20);
        juce::Timer::callPendingTimersSynchronously();
    }
    for (auto* control : panel->getChildren())
        if (auto* label = dynamic_cast<juce::Label*>(control))
            std::cout << label->getText() << std::endl;
    require(!dialog.isBusy() && scan->isEnabled() && params->isEnabled() && params->getNumItems() > 0, "effect parameters returned");
    const auto initial = value->getValue();
    value->setValue(0.35, juce::sendNotificationSync);
    params->setSelectedItemIndex(1, juce::sendNotificationSync);
    params->setSelectedItemIndex(0, juce::sendNotificationSync);
    require(initial != value->getValue() && std::abs(value->getValue() - 0.35) < 1e-5,
            "changed value retained across selection");
    const auto select = [&](const char* action, const char* file) {
        dialog.getProperties().set("fixturePath", dir.getChildFile(file).getFullPathName());
        click(*panel, action);
        for (int i = 0; i < 500 && dialog.isBusy(); ++i) {
            juce::Thread::sleep(20);
            juce::Timer::callPendingTimersSynchronously();
        }
        require(!dialog.isBusy(), action);
    };
    select("Save list...","known.vdlist");
    const auto known=dir.getChildFile("known.vdlist");
    const auto record=juce::JSON::parse(known);
    require(record["effects"].size()==1 && record["effects"][0]["path"].toString()==bundle.getFullPathName() &&
            !record["effects"][0].hasProperty("state"),"registry stores metadata only");
    const auto originalList=known.loadFileAsString();
    select("Save list...","known.vdlist");
    require(known.loadFileAsString()==originalList,"list collision leaves original intact");
    auto missing=record.clone();
    const auto absent=dir.getChildFile("Absent.vst3");
    missing["effects"][0].getDynamicObject()->setProperty("path",absent.getFullPathName());
    const auto count=plugins->getNumItems();
    require(dir.getChildFile("moved.vdlist").replaceWithText(juce::JSON::toString(missing,true)),
            "make metadata-only fixture");
    select("Open list...","moved.vdlist");
    require(plugins->getNumItems()==count+1 && !dialog.isBusy() && scan->isEnabled() &&
            plugins->getText()==expected,"restored names do not scan or replace the selection");
    missing["effects"][0].getDynamicObject()->setProperty("path","relative/No.vst3");
    require(dir.getChildFile("invalid.vdlist").replaceWithText(juce::JSON::toString(missing,true)),
            "make invalid list fixture");
    select("Open list...","invalid.vdlist");
    require(plugins->getNumItems()==count+1 && plugins->getText()==expected,"malformed list rejected atomically");
    select("Save preset...", "settings.vdfx");
    const auto stored = dir.getChildFile("settings.vdfx").loadFileAsString();
    require(stored.isNotEmpty(), "preset persisted");
    value->setValue(0.7, juce::sendNotificationSync);
    select("Save preset...", "settings.vdfx");
    require(dir.getChildFile("settings.vdfx").loadFileAsString() == stored, "preset overwrite refused");
    select("Load preset...", "settings.vdfx");
    require(std::abs(value->getValue() - 0.35) < 1e-5, "preset restored");
    require(ExternalPluginWindow::diagnosticView().isValid(),"offscreen panel");
    click(*panel,"Load monitor FX");
    require(plugins->isEnabled(), "monitor refuses an unavailable device");
    MonitoringIntegrationAccess::virtualStereoOutput(adapter);
    click(*panel,"Load monitor FX");
    require(plugins->isEnabled(), "approval required before native loading");
    click(*panel,"Confirm trusted VST3");
    require(!plugins->isEnabled() && !scan->isEnabled() && value->isEnabled(),
            "worker activated and selection locked");
    require(!dialog.selectBundle(bundle), "cannot replace an attached effect");
    auto* slot=app.listeningSlot();
    require(slot!=nullptr,"real adapter monitor slot");
    require(slot->reserved() && adapter.prepareRecording({}).errorMessage=="Remove monitor FX before recording",
            "recording rejected before starting a take with monitor FX");
    juce::AudioBuffer<float> listen(2,512);
    float heard{};
    for(int i=0;i<8;++i) {
        listen.clear();
        if(i==0) listen.setSample(0,0,0.2f);
        slot->listen(listen.getArrayOfWritePointers(),2,512,48000);
        if (i==4) heard=listen.getSample(0,0);
        juce::Thread::sleep(12);
    }
    require(std::isfinite(heard) && std::abs(heard)>0.001f && std::abs(heard-0.2f)>0.00001f,
            "monitor changes signal at the expected frame");
    value->setValue(0.65, juce::sendNotificationSync);
    for (int i=0;i<3;++i) {
        listen.clear();
        slot->listen(listen.getArrayOfWritePointers(),2,512,48000);
        juce::Thread::sleep(10);
    }
    click(*panel,"Remove monitor FX");
    require(plugins->isEnabled() && std::abs(value->getValue()-0.65)<1.e-5,
            "removed monitor retains edited parameter");
    listen.setSample(0,0,0.33f);
    slot->listen(listen.getArrayOfWritePointers(),2,512,48000);
    require(!slot->reserved() && listen.getSample(0,0)==0.33f,"monitor removed restores immediate dry route");
    select("Save preset...","monitored.vdfx");
    select("Load preset...","settings.vdfx");
    require(std::abs(value->getValue()-0.35)<1.e-5,"prior preset restored");
    select("Load preset...","monitored.vdfx");
    require(std::abs(value->getValue()-0.65)<1.e-5,"monitor preset recalled");
    const auto fixture = dir.getChildFile("source.wav");
    std::unique_ptr<juce::OutputStream> stream = fixture.createOutputStream();
    juce::WavAudioFormat wav;
    auto writer = wav.createWriterFor(stream, juce::AudioFormatWriterOptions{}.withNumChannels(2)
        .withBitsPerSample(16).withSampleRate(48000));
    juce::AudioBuffer<float> impulses(2, 4101);
    impulses.clear();
    impulses.setSample(0, 2047, 0.25f);
    impulses.setSample(1, 2048, -0.5f);
    require(writer && writer->writeFromAudioSampleBuffer(impulses, 0, impulses.getNumSamples()), "synthetic input");
    writer.reset();
    select("Choose WAV...", "source.wav");
    require(tail && tail->getSelectedId()==1, "tail defaults to source duration");
    tail->setSelectedId(2,juce::sendNotificationSync);
    select("Render copy...", "extended.wav");
    std::unique_ptr<juce::AudioFormatReader> extended(wav.createReaderFor(
        dir.getChildFile("extended.wav").createInputStream().release(),true));
    require(extended && extended->lengthInSamples==52101, "selected one second tail reaches worker");
    tail->setSelectedId(1,juce::sendNotificationSync);
    select("Render copy...", "output.wav");
    require(dir.getChildFile("output.wav").getSize() > 0 && app.project().tracks().empty(),
            "worker created file without changing project");
    const auto accepted = [&](commands::Command c) {
        auto result = dispatcher.dispatch(c);
        if (result.status != commands::CommandStatus::accepted) throw std::runtime_error(result.message);
    };
    accepted(commands::AddAudioTrack{"Keep"});
    bool imported = false;
    dialog.onImported = [&] { imported = true; };
    click(*panel, "Import copy to new track");
    require(!imported && app.canUndo() && app.project().tracks().size()==1,
            "first import protects existing undo history");
    click(*panel, "Import copy to new track");
    require(imported && app.project().tracks().size() == 2 && app.project().duration().value == 4101,
            "insert alongside existing track");
    const auto session = std::filesystem::path{dir.getFullPathName().toStdString()} / "probe.vitadaw";
    accepted(commands::SaveProjectAs{session});
    accepted(commands::LoadProject{session, false});
    const auto audio = app.renderOffline({{0}, {4101}, timeline::SampleRate{48000}, 2, 256});
    require(audio.success() && audio.renderedFrames.value == 4101 &&
            std::abs(audio.channels.at(0).at(2047)) > 0.001f, "offline signal after project reopen");
    dialog.closeButtonPressed();
    require(!dialog.isVisible(), "dialog closed");
}
}
int main(int argc, char** argv) {
    try {
        juce::ScopedJuceInitialiser_GUI gui;
        if (argc != 2) throw std::runtime_error("pass the trusted LAB-T VST3 absolute path");
        const auto dir = std::filesystem::temp_directory_path() / ("VitaDAW-FX-" + juce::Uuid{}.toString().toStdString());
        require(std::filesystem::create_directory(dir), "unique fixture directory");
        run(juce::File{juce::String::fromUTF8(argv[1])}, juce::File{dir.string()});
        std::filesystem::remove_all(dir);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "External FX smoke failed: " << e.what() << '\n';
        return 1;
    }
}
