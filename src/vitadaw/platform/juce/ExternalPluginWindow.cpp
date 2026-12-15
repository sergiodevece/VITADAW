#include "vitadaw/platform/juce/ExternalPluginWindow.h"
#include <filesystem>
#include <map>

namespace vitadaw::platform::juce_adapter {
namespace {
namespace fs = std::filesystem;
using namespace juce;
constexpr auto maxBytes = 24 * 1024 * 1024;

fs::path native(const File& file) {
#if JUCE_WINDOWS
    return fs::path{file.getFullPathName().toWideCharPointer()};
#else
    return fs::path{file.getFullPathName().toStdString()};
#endif
}

// No unbounded recursion in the main process on a malformed preset or worker reply.
var readDocument(const File& path) {
    FileInputStream stream(path);
    MemoryBlock content;
    if (!stream.openedOk() || stream.readIntoMemoryBlock(content, maxBytes + 1) > maxBytes) return {};
    bool quoted = false, escaped = false;
    int depth = 0;
    const auto* bytes = static_cast<const char*>(content.getData());
    for (size_t i = 0; i < content.getSize(); ++i) {
        const auto c = bytes[i];
        if (escaped) escaped = false;
        else if (quoted && c == '\\') escaped = true;
        else if (c == '"') quoted = !quoted;
        else if (!quoted && (c == '{' || c == '[') && ++depth > 8) return {};
        else if (!quoted && (c == '}' || c == ']') && --depth < 0) return {};
    }
    if (quoted || depth != 0 || !content.getSize()) return {};
    return JSON::parse(String::fromUTF8(bytes, static_cast<int>(content.getSize())));
}

// Only the selected bundle is ever loaded. Directory enumeration uses names,
// never a plug-in API. Files selected in a project cannot start this host.
class HostPanel final : public Component, private Timer {
public:
    HostPanel(ExternalPluginWindow& owner, commands::ICommandDispatcher& dispatcher,
              application::DawApplication& app)
        : window(owner), commands(dispatcher), application(app) {
        for (auto* c : std::initializer_list<Component*>{&caption, &plugins, &browse, &scan, &info,
                &params, &value, &bypass, &save, &restore, &source, &inputName, &render,
                &add, &status, &cancel}) addAndMakeVisible(c);
        caption.setText("Offline effects   /   Load only trusted plug-ins. AU uses the registered version.",
                        dontSendNotification);
        plugins.setTextWhenNothingSelected("Choose a VST3 or AU effect");
        params.setTextWhenNothingSelected("Normalized parameters");
        value.setSliderStyle(Slider::LinearHorizontal);
        value.setTextBoxStyle(Slider::TextBoxRight, false, 72, 23);
        value.setRange(0, 1, 0.00001);
        plugins.onChange = [this] { clearEffect(); };
        browse.onClick = [this] { choose(Selection::plugin); };
        scan.onClick = [this] {
            auto path = plugin().getFullPathName();
            if (excluded.contains(path)) {
                excluded.removeString(path);
                show("Exclusion cleared. Scan again only if you trust this plug-in.");
                update();
            } else {
                clearEffect();
                launch(false);
            }
        };
        params.onChange = [this] { showValue(); };
        value.onValueChange = [this] {
            if (const auto i = params.getSelectedItemIndex(); i >= 0)
                changes[i] = value.getValue();
            invalidateRender();
        };
        bypass.onClick = [this] { invalidateRender(); };
        source.onClick = [this] { choose(Selection::source); };
        render.onClick = [this] { choose(Selection::output); };
        restore.onClick = [this] { choose(Selection::restore); };
        save.onClick = [this] { choose(Selection::save); };
        add.onClick = [this] { importRender(); };
        cancel.onClick = [this] { cancelProcess(false); };
#if JUCE_MAC
        for (const auto& directory : {File::getSpecialLocation(File::userApplicationDataDirectory),
                                      File::getSpecialLocation(File::commonApplicationDataDirectory)}) {
            for (const auto& sub : {"VST3", "Components"}) {
                const auto folder = directory.getChildFile("Audio/Plug-Ins").getChildFile(sub);
                auto found = folder.findChildFiles(File::findDirectories, false, "*.vst3;*.component");
                found.sort();
                for (const auto& path : found) registerPath(path);
            }
        }
#endif
        inputName.setText("Mono or stereo WAV. The source stays untouched.", dontSendNotification);
        clearEffect();
        setSize(735, 335);
    }

    ~HostPanel() override {
        stopTimer();
        if (worker && worker->isRunning()) {
            worker->kill();
            worker->waitForProcessToFinish(500);
        }
        cleanup();
    }

    [[nodiscard]] bool isBusy() const { return worker || chooser; }

    void cancelApproval() { approvedRevision.reset(); approvedFile=File{}; }
    void explainBusy() {
        show(worker ? "Wait for the host to finish or click Cancel before closing."
                    : "Finish or cancel the file dialog before closing.");
    }

    void resized() override {
        auto body = getLocalBounds().reduced(16);
        caption.setBounds(body.removeFromTop(25));
        auto row = body.removeFromTop(36).reduced(0, 3);
        scan.setBounds(row.removeFromRight(122));
        browse.setBounds(row.removeFromRight(104).reduced(5, 0));
        plugins.setBounds(row);
        info.setBounds(body.removeFromTop(31));
        row = body.removeFromTop(34).reduced(0, 2);
        params.setBounds(row.removeFromLeft(270));
        value.setBounds(row);
        row = body.removeFromTop(34).reduced(0, 3);
        bypass.setBounds(row.removeFromLeft(152));
        restore.setBounds(row.removeFromLeft(136).reduced(3, 0));
        save.setBounds(row.removeFromLeft(136).reduced(3, 0));
        body.removeFromTop(9);
        row = body.removeFromTop(34).reduced(0, 3);
        source.setBounds(row.removeFromLeft(148));
        inputName.setBounds(row.reduced(5, 0));
        row = body.removeFromTop(42).reduced(0, 5);
        render.setBounds(row.removeFromLeft(174));
        add.setBounds(row.removeFromLeft(230).reduced(6, 0));
        cancel.setBounds(row.removeFromRight(105));
        status.setBounds(body);
    }

private:
    enum class Selection { plugin, source, output, restore, save };

    int registerPath(const File& path) {
        if (!paths.contains(path)) {
            paths.add(path);
            plugins.addItem(path.getFileName() + "   /   " + path.getParentDirectory().getFullPathName(), paths.size());
        }
        return paths.indexOf(path) + 1;
    }

    File plugin() const { return paths[plugins.getSelectedId() - 1]; }
    void show(const String& text) { status.setText(text, dontSendNotification); }

    void invalidateRender() {
        if (finished != File{}) {
            finished = File{};
            show("Settings changed. Render again or manually import the previous copy.");
            update();
        }
    }

    bool stopped() const {
        const auto phase = application.recordingPhase();
        return application.transport().playback == transport::PlaybackState::stopped &&
            phase != audio::RecordingPhase::prepared && phase != audio::RecordingPhase::capturing &&
            phase != audio::RecordingPhase::finalizing;
    }

    void clearEffect() {
        bypass.setToggleState(false, dontSendNotification);
        finished = File{};
        effect = var();
        changes.clear();
        params.clear(dontSendNotification);
        info.setText("Scan the selected effect to read its settings.", dontSendNotification);
        show("Render makes a new 32-bit float WAV. Latency is trimmed, tails stop at the source end.");
        update();
    }

    void update() {
        if (finished==File{}) { approvedRevision.reset(); approvedFile=File{}; }
        const auto idle = !isBusy();
        const auto ready = idle && effect.isObject();
        const auto selected = plugins.getSelectedId() > 0;
        plugins.setEnabled(idle);
        browse.setEnabled(idle);
        scan.setEnabled(idle && selected);
        scan.setButtonText(selected && excluded.contains(plugin().getFullPathName()) ? "Unblock" : "Scan");
        params.setEnabled(ready && params.getNumItems() > 0);
        value.setEnabled(params.isEnabled());
        bypass.setEnabled(ready);
        save.setEnabled(ready);
        restore.setEnabled(ready);
        source.setEnabled(idle);
        render.setEnabled(ready && input.existsAsFile());
        add.setEnabled(idle && finished.existsAsFile());
        cancel.setEnabled(worker != nullptr);
    }

    void showValue() {
        const auto index = params.getSelectedItemIndex();
        const auto options = effect["parameters"];
        if (index >= 0 && index < options.size()) {
            const auto v = changes.contains(index) ? changes.at(index) : static_cast<double>(options[index]["value"]);
            value.setValue(v, dontSendNotification);
        }
    }

    void choose(Selection action) {
#if defined(VITADAW_FX_SMOKE)
        // The smoke target supplies what the native file dialog would return.
        selected(action, File{window.getProperties()["fixturePath"].toString()});
        update();
        return;
#endif
        const bool saving = action == Selection::save || action == Selection::output;
        const bool preset = action == Selection::save || action == Selection::restore;
        const auto start = action == Selection::output
            ? input.getSiblingFile(input.getFileNameWithoutExtension() + " FX.wav").getNonexistentSibling()
            : File{};
        chooser = std::make_unique<FileChooser>(
            saving ? "Choose an unused filename" : "Select a trusted local file", start,
            action == Selection::plugin ? "*.vst3;*.component" : preset ? "*.vdfx" : "*.wav");
        update();
        const int flags = (saving ? FileBrowserComponent::saveMode : FileBrowserComponent::openMode)
            | FileBrowserComponent::canSelectFiles
            | (action == Selection::plugin ? FileBrowserComponent::canSelectDirectories : 0);
        Component::SafePointer<HostPanel> safe(this);
        chooser->launchAsync(flags, [safe, action](const FileChooser& box) {
            MessageManager::callAsync([safe, action, result = box.getResult()] {
                if (!safe) return;
                safe->chooser.reset();
                if (result != File{}) safe->selected(action, result);
                if (safe) safe->update();
            });
        });
    }

    void selected(Selection action, const File& path) {
        switch (action) {
        case Selection::plugin:
            if (!path.hasFileExtension("vst3;component")) return show("Choose a .vst3 or .component bundle.");
            plugins.setSelectedId(registerPath(path), dontSendNotification);
            clearEffect();
            break;
        case Selection::source:
            input = path;
            inputName.setText(path.getFullPathName(), dontSendNotification);
            finished = File{};
            break;
        case Selection::output:
            destination = path.withFileExtension("wav");
            if (destination.exists()) return show("Destination already exists. Choose a new name.");
            launch(true);
            break;
        case Selection::restore: {
            if (!path.existsAsFile() || path.getSize() > maxBytes) return show("Preset unreadable or too large.");
            const auto preset = readDocument(path);
            if (!preset.isObject() || preset["identity"] != effect["identity"]
                || !preset["changes"].isArray()) return show("Wrong plug-in or preset version.");
            invalidateRender();
            launch(false, preset);
            break;
        }
        case Selection::save: {
            const auto target = path.withFileExtension("vdfx");
            if (target.exists()) return show("Select a new preset filename.");
            const auto data = settings();
            TemporaryFile temp(target);
            if (!temp.getFile().replaceWithText(JSON::toString(data, true)))
                return show("Unable to stage preset.");
            std::error_code ec;
            fs::create_hard_link(native(temp.getFile()), native(target), ec);
            show(ec ? "Cannot publish preset. Existing files are protected." : "Preset saved.");
            break;
        }
        }
    }

    var settings() const {
        var request(new DynamicObject());
        request.getDynamicObject()->setProperty("identity", effect["identity"]);
        if (effect["state"].isString()) request.getDynamicObject()->setProperty("state", effect["state"]);
        Array<var> values;
        for (const auto& [index, v] : changes) {
            var change(new DynamicObject());
            change.getDynamicObject()->setProperty("index", index);
            change.getDynamicObject()->setProperty("value", v);
            values.add(change);
        }
        request.getDynamicObject()->setProperty("changes", values);
        return request;
    }

    void launch(bool processing, const var& preset = {}) {
        if (!stopped())
            return show("Stop playback and recording before processing.");
        auto tool = File::getSpecialLocation(File::currentExecutableFile).getSiblingFile("vitadaw_plugin_host");
#if JUCE_WINDOWS
        tool = tool.withFileExtension("exe");
#endif
        if (!tool.existsAsFile()) return show("The offline effect helper is missing.");
        var request = effect.isObject() ? settings() : var(new DynamicObject());
        auto* options = request.getDynamicObject();
        if (preset.isObject()) {
            options->setProperty("changes", preset["changes"]);
            options->removeProperty("state");
            if (preset["state"].isString()) options->setProperty("state", preset["state"]);
        }
        options->setProperty("plugin", plugin().getFullPathName());
        if (processing) {
            options->setProperty("input", input.getFullPathName());
            options->setProperty("output", destination.getFullPathName());
            options->setProperty("bypass", bypass.getToggleState());
            finished = File{};
        }
        std::error_code ec;
        const auto folder = File::getSpecialLocation(File::tempDirectory).getChildFile("VitaDAW-" + Uuid{}.toString());
        if (!fs::create_directory(native(folder), ec)) return show("Cannot create a temporary job.");
        job = folder;
        const auto config = job.getChildFile("request.json");
        const auto report = job.getChildFile("result.json");
        worker = std::make_unique<ChildProcess>();
        if (!config.replaceWithText(JSON::toString(request, true)) ||
            !worker->start(StringArray{tool.getFullPathName(), config.getFullPathName(), report.getFullPathName()}, 0)) {
            cleanup();
            show("Could not start the offline plug-in host.");
            update();
            return;
        }
        rendering = processing;
        deadline = Time::getMillisecondCounterHiRes() + (processing ? 600000 : 30000);
        show(processing ? "Rendering a new WAV..." : "Checking the selected effect...");
        update();
        startTimer(100);
    }

    void cleanup() {
        worker.reset();
        if (job != File{}) {
            job.getChildFile("request.json").deleteFile();
            job.getChildFile("result.json").deleteFile();
            job.deleteFile();
            job = File{};
        }
    }

    void quarantine(const String& reason) {
        excluded.addIfNotAlreadyThere(plugin().getFullPathName());
        clearEffect();
        show(reason + " Effect excluded for this window. " +
            (rendering && destination.exists() ? "Check the output file before reusing it." : ""));
    }

    void cancelProcess(bool timedOut) {
        if (!worker || !worker->isRunning()) return;
        if (!worker->kill()) return show("The worker could not be stopped.");
        worker->waitForProcessToFinish(500);
        stopTimer();
        cleanup();
        if (timedOut) quarantine("Worker timed out.");
        else show("Cancelled. Check the destination if rendering had already completed.");
        update();
    }

    void timerCallback() override {
        if (worker->isRunning()) {
            if (Time::getMillisecondCounterHiRes() > deadline) cancelProcess(true);
            return;
        }
        stopTimer();
        const auto report = job.getChildFile("result.json");
        const auto reply = readDocument(report);
        const bool succeeded = worker->getExitCode() == 0;
        cleanup();
        if (!reply.isObject()) {
            quarantine("No valid response from the host.");
        } else if (!succeeded || !static_cast<bool>(reply["ok"])) {
            if (!effect.isObject()) quarantine(reply["error"].toString());
            else show(reply["error"].toString());
        } else {
            effect = reply;
            const int active = params.getSelectedId();
            params.clear(dontSendNotification);
            const auto entries = effect["parameters"];
            for (int i = 0; i < entries.size(); ++i)
                params.addItem(String(i + 1) + "   " + entries[i]["name"].toString(), i + 1);
            changes.clear();
            if (!reply["state"].isString()) {
                // Some effects do not serialize opaque state. Preserve the normalized controls instead.
                for (int i = 0; i < entries.size(); ++i)
                    changes[i] = static_cast<double>(entries[i]["value"]);
            }
            if (entries.size()) params.setSelectedId(jlimit(1, entries.size(), active), dontSendNotification);
            showValue();
            info.setText(effect["format"].toString() + "    " + effect["name"].toString()
                + "    /    Latency " + effect["latency"].toString() + " samples", dontSendNotification);
            if (rendering && destination.existsAsFile()) {
                finished = destination;
                show("Rendered " + effect["frames"].toString() + " frames. " + finished.getFullPathName());
            } else if (rendering) show("Output file missing.");
            else if (!reply["state"].isString()) show("Effect state unavailable. Presets retain only normalized controls.");
            else show("Settings ready. Parameter values are normalized from 0 to 1.");
        }
        update();
    }

    void importRender() {
        if (!stopped())
            return show("Stop playback and recording before importing.");
        if ((application.canUndo() || application.canRedo()) &&
            (approvedRevision!=application.timelineRevision() || approvedFile!=finished)) {
            approvedRevision=application.timelineRevision();
            approvedFile=finished;
            return show("Import clears Undo and Redo. Click Import again to confirm or close to cancel.");
        }
        approvedRevision.reset();
        approvedFile=File{};
        auto result = commands.dispatch(commands::ImportAudioFile{native(finished), {0}, true});
        if (result.status != commands::CommandStatus::accepted) return show(String(result.message));
        finished = File{};
        update();
        show("Imported to a new track in the current project.");
        if (window.onImported) window.onImported();
    }

    ExternalPluginWindow& window;
    commands::ICommandDispatcher& commands;
    application::DawApplication& application;
    Label caption, info, inputName, status;
    ComboBox plugins, params;
    Slider value;
    ToggleButton bypass{"Dry bypass"};
    TextButton browse{"Browse..."}, scan{"Scan"}, source{"Choose WAV..."}, render{"Render copy..."},
        save{"Save preset..."}, restore{"Load preset..."}, add{"Import copy to new track"}, cancel{"Cancel"};
    Array<File> paths;
    StringArray excluded;
    var effect;
    std::map<int, double> changes;
    std::optional<std::uint64_t> approvedRevision;
    File approvedFile;
    File job, input, destination, finished;
    std::unique_ptr<FileChooser> chooser;
    std::unique_ptr<ChildProcess> worker;
    bool rendering{};
    double deadline{};
};
} // namespace

ExternalPluginWindow::ExternalPluginWindow(commands::ICommandDispatcher& dispatcher, application::DawApplication& app)
    : DialogWindow("VitaDAW  /  External effects", juce::Colour{0xff1d242c}, true) {
    setUsingNativeTitleBar(true);
    setContentOwned(new HostPanel(*this, dispatcher, app), true);
    if (juce::Desktop::getInstance().getDisplays().getPrimaryDisplay())
        centreWithSize(735, 335);
    else
        setBounds(0, 0, 735, 335);
    setVisible(true);
}

bool ExternalPluginWindow::isBusy() const {
    if (const auto* panel = dynamic_cast<const HostPanel*>(getContentComponent())) return panel->isBusy();
    return false;
}

void ExternalPluginWindow::closeButtonPressed() {
    if (auto* panel = dynamic_cast<HostPanel*>(getContentComponent()); panel && panel->isBusy())
        return panel->explainBusy();
    if (auto* panel=dynamic_cast<HostPanel*>(getContentComponent())) panel->cancelApproval();
    setVisible(false);
}
} // namespace vitadaw::platform::juce_adapter
