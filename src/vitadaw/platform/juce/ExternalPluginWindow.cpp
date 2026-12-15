#include "vitadaw/platform/juce/ExternalPluginWindow.h"
#include "vitadaw/platform/juce/MonitorPlugin.h"
#include "vitadaw/platform/juce/HostedEffect.h"
#include "vitadaw/platform/host/BundleVerification.h"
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
    HostPanel(ExternalPluginWindow* owner, commands::ICommandDispatcher* dispatcher,
              application::DawApplication* app)
        : window(owner), commands(dispatcher), application(app) {
        for (auto* c : std::initializer_list<Component*>{&caption, &plugins, &browse, &scan, &info, &tail,
                &params, &value, &bypass, &save, &restore, &source, &inputName, &render,
                &add, &status, &cancel, &live, &listenInfo, &editor, &dry, &listenTitle, &offlineTitle, &meter, &loadList, &saveList,
                &insert, &insertInfo, &cancelRestore}) addAndMakeVisible(c);
        caption.setText("External effects    /    Trusted VST3 or registered AU", dontSendNotification);
        insert.onClick = [this] { insertEffect(); };
        insert.setColour(TextButton::buttonColourId, Colour{0xff195e59});
        insertInfo.setColour(Label::textColourId, Colour{0xffbfd6dc});
        cancelRestore.onClick = [this] {
            restoring.reset();
            insertApproved = false;
            show("Restore cancelled. The saved insert is unchanged.");
            update();
        };
        loadList.setTooltip("Open a private list of local paths. Every plug-in still needs an explicit scan.");
        saveList.setTooltip("Save the paths and versions of scanned effects to a new private list.");
        loadList.onClick=[this] { choose(Selection::loadList); };
        saveList.onClick=[this] { choose(Selection::saveList); };
        caption.setFont(FontOptions{16.f,Font::bold});
        for (auto* l:{&listenTitle,&offlineTitle}) {
            l->setFont(FontOptions{13.5f,Font::bold});
            l->setColour(Label::textColourId, Colour{0xff52daca});
        }
        listenTitle.setText("MONITOR FX     /     Post-master listening only. Never printed or saved in projects.",dontSendNotification);
        listenInfo.setText("VST3 only. Loads in this app. Disable input monitoring and stop transport first.",dontSendNotification);
        offlineTitle.setText("OFFLINE     /     Separate render to a new WAV",dontSendNotification);
        tail.setTitle("Tail length");
        tail.setTooltip("Feed silence after the source for reverb and delay. Dry bypass appends silence.");
        for (const int seconds : {0,1,2,5,10})
            tail.addItem(seconds ? "Tail   +"+String(seconds)+" s" : "No tail",seconds+1);
        tail.setSelectedId(1,dontSendNotification);
        tail.onChange=[this] { invalidateRender(); };
        live.setColour(TextButton::buttonColourId, Colour{0xff195e59});
        status.setColour(Label::textColourId, Colour{0xffbfd6dc});
        live.onClick=[this] { toggleLive(); };
        meter.setTooltip("Post-FX sample peak hold. Click to reset.");
        meter.onClick=[this] { if (monitor) monitor->resetPeak(); };
        editor.onClick=[this] {
            try {
                if (monitor && !monitor->showEditor()) show("No native editor available on this display.");
            } catch (...) {
                show("Could not open this plug-in editor. Use the parameter controls instead.");
            }
        };
        dry.onClick=[this] { if (monitor) monitor->bypass(dry.getToggleState()); };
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
            if (const auto i = params.getSelectedItemIndex(); i >= 0) {
                changes[i] = value.getValue();
                if (monitor) monitor->setParameter(i,static_cast<float>(value.getValue()));
            }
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
        if (window) for (const auto& directory : {File::getSpecialLocation(File::userApplicationDataDirectory),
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
        setSize(750, 496);
    }

    ~HostPanel() override {
        stopTimer();
        monitor.reset();
        if (worker && worker->isRunning()) {
            worker->kill();
            worker->waitForProcessToFinish(500);
        }
        cleanup();
    }

    [[nodiscard]] bool isBusy() const { return worker || chooser; }

    bool selectBundle(const File& file) {
        if (isBusy() || monitor || !file.isDirectory() || !file.hasFileExtension("vst3;component")) {
            show("Remove the monitor effect or finish the pending operation first.");
            return false;
        }
        plugins.setSelectedId(registerPath(file),dontSendNotification);
        clearEffect();
        return true;
    }

    bool restoreInsert(const processors::ProcessorState& state) {
        if (isBusy() || monitor || !state.id.isValid() ||
            !processors::validExternalEffectState(state)) return false;
        restoring = state;
        restoring->externalPermit.reset();
        clearEffect();
        show("Select the matching effect, scan it and confirm only if you trust the saved state.");
        return true;
    }

    void cancelApproval() {
        restoring.reset();
        insertApproved = false;
        approvedRevision.reset();
        approvedFile=File{};
        approved=false;
        if (monitor) endLive("Monitor FX removed. Settings retained in this window only.");
        update();
    }
    void explainBusy() {
        show(worker ? "Wait for the host to finish or click Cancel before closing."
                    : "Finish or cancel the file dialog before closing.");
    }

    void paint(Graphics& g) override {
        g.fillAll(Colour{0xff1d242c});
        g.setColour(Colour{0xff14191f});
        g.fillRoundedRectangle(10,220,static_cast<float>(getWidth()-20),87,6);
        g.fillRoundedRectangle(10,312,static_cast<float>(getWidth()-20),102,6);
    }

    void resized() override {
        auto body = getLocalBounds().reduced(16);
        auto heading=body.removeFromTop(25);
        saveList.setBounds(heading.removeFromRight(110));
        loadList.setBounds(heading.removeFromRight(115).reduced(5,0));
        caption.setBounds(heading);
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
        row = body.removeFromTop(40).reduced(0,4);
        insert.setBounds(row.removeFromLeft(197));
        cancelRestore.setBounds(row.removeFromRight(100).reduced(4,0));
        insertInfo.setBounds(row);
        body.removeFromTop(5);
        listenTitle.setBounds(body.removeFromTop(23));
        row=body.removeFromTop(35).reduced(0,2);
        live.setBounds(row.removeFromLeft(197));
        dry.setBounds(row.removeFromLeft(145).reduced(6,0));
        editor.setBounds(row.removeFromLeft(168));
        row.removeFromLeft(12);
        meter.setBounds(row);
        listenInfo.setBounds(body.removeFromTop(25));
        body.removeFromTop(6);
        offlineTitle.setBounds(body.removeFromTop(24));
        row = body.removeFromTop(34).reduced(0, 3);
        source.setBounds(row.removeFromLeft(148));
        inputName.setBounds(row.reduced(5, 0));
        row = body.removeFromTop(42).reduced(0, 5);
        render.setBounds(row.removeFromLeft(174));
        add.setBounds(row.removeFromLeft(230).reduced(6, 0));
        cancel.setBounds(row.removeFromRight(105));
        tail.setBounds(row.reduced(7,1));
        status.setBounds(body);
    }

private:
    enum class Selection { plugin, source, output, restore, save, loadList, saveList };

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

    void insertEffect() {
        if (!window || !window->onInsert || !application || !effect.isObject() ||
            monitor || isBusy() || recording() || application->loopbackLatencyReadModel().busy()) {
            insertApproved = false;
            update();
            return show("Finish recording or calibration and select an insert target first.");
        }
        approved = false;
        if (!insertApproved) {
            insertApproved = true;
            update();
            return show("Trusted code and state only. The plug-in runs inside VitaDAW and may crash it. Save first.");
        }
        insertApproved = false;
        update();
        try {
            auto state = hosted::authorize(plugin(), effect, settings(), restoring ? &*restoring : nullptr);
            const auto restore = restoring.has_value();
            Component::SafePointer<HostPanel> safe(this);
            auto callback = window->onInsert;
            const bool accepted = callback(std::move(state));
            if (!safe) return;
            if (!accepted) return show("Insert refused. Check the target channel, available slots and audio format.");
            restoring.reset();
            update();
            show(restore ? "Effect restored. Open its editor from the channel." :
                           "Effect added. Open its editor from the channel.");
        } catch (const std::exception& e) {
            show(String("Cannot insert. ") + e.what());
        } catch (...) {
            show("Cannot open this insert. The existing chain is unchanged.");
        }
    }

    bool recording() const {
        const auto phase = application->recordingPhase();
        return phase == audio::RecordingPhase::prepared || phase == audio::RecordingPhase::capturing ||
               phase == audio::RecordingPhase::finalizing;
    }

    bool stopped() const {
        return application->transport().playback == transport::PlaybackState::stopped && !recording();
    }

    void clearEffect() {
        insertApproved = false;
        approved=false;
        bypass.setToggleState(false, dontSendNotification);
        finished = File{};
        effect = var();
        changes.clear();
        params.clear(dontSendNotification);
        info.setText("Scan the selected effect to read its settings.", dontSendNotification);
        show("Render makes a new 32-bit float WAV. Latency is trimmed, select a tail for reverbs.");
        update();
    }

    void update() {
        if (finished==File{}) { approvedRevision.reset(); approvedFile=File{}; }
        const auto idle = !isBusy() && !monitor;
        const auto ready = idle && effect.isObject();
        insert.setEnabled(ready && window && static_cast<bool>(window->onInsert) &&
                          effect["binaryHash"].toString().length() == 64);
        insert.setButtonText(insertApproved ? "Confirm trusted insert" :
                             restoring ? "Restore saved insert" : "Add to insert chain");
        cancelRestore.setVisible(restoring.has_value());
        cancelRestore.setEnabled(idle);
        insertInfo.setText(restoring ? "Restore #" + String(juce::uint64(restoring->id.value)) + "   " +
            String::fromUTF8(processors::externalEffectName(*restoring).c_str()) :
            "Real-time effect   /   Stored in your project", dontSendNotification);
        live.setEnabled(monitor || (ready && effect["format"].toString()=="VST3"));
        live.setButtonText(monitor ? "Remove monitor FX" : approved ? "Confirm trusted VST3" : "Load monitor FX");
        dry.setEnabled(monitor!=nullptr);
        editor.setEnabled(monitor && monitor->hasEditor());
        meter.setEnabled(monitor!=nullptr);
        if (!monitor) {
            meter.setButtonText("FX peak hold");
            meter.removeColour(TextButton::buttonColourId);
        }
        const auto selected = plugins.getSelectedId() > 0;
        plugins.setEnabled(idle);
        loadList.setEnabled(idle);
        saveList.setEnabled(idle && !registry.empty());
        browse.setEnabled(idle);
        scan.setEnabled(idle && selected);
        scan.setButtonText(selected && excluded.contains(plugin().getFullPathName()) ? "Unblock" : "Scan");
        params.setEnabled((ready || monitor) && params.getNumItems() > 0);
        value.setEnabled(params.isEnabled());
        bypass.setEnabled(ready);
        save.setEnabled(ready);
        restore.setEnabled(ready);
        source.setEnabled(idle);
        tail.setEnabled(idle);
        render.setEnabled(ready && input.existsAsFile());
        add.setEnabled(idle && finished.existsAsFile());
        cancel.setEnabled(worker != nullptr);
    }

    void showValue() {
        const auto index = params.getSelectedItemIndex();
        const auto options = effect["parameters"];
        if (index >= 0 && index < options.size()) {
            const auto v = monitor ? static_cast<double>(monitor->parameter(index))
                : changes.contains(index) ? changes.at(index) : static_cast<double>(options[index]["value"]);
            value.setValue(v, dontSendNotification);
        }
    }

    void choose(Selection action) {
#if defined(VITADAW_FX_SMOKE)
        // The smoke target supplies what the native file dialog would return.
        selected(action, File{window->getProperties()["fixturePath"].toString()});
        update();
        return;
#endif
        const bool saving = action == Selection::save || action == Selection::output || action == Selection::saveList;
        const bool list = action == Selection::saveList || action == Selection::loadList;
        const bool preset = action == Selection::save || action == Selection::restore;
        const auto start = action == Selection::output
            ? input.getSiblingFile(input.getFileNameWithoutExtension() + " FX.wav").getNonexistentSibling()
            : File{};
        chooser = std::make_unique<FileChooser>(
            saving ? "Choose an unused filename" : "Select a trusted local file", start,
            action == Selection::plugin ? "*.vst3;*.component" : list ? "*.vdlist" : preset ? "*.vdfx" : "*.wav");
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

    static bool validEntry(const String& name, const String& id) {
        if (name.length() > 4096 || id.isEmpty() || id.length() > 1024 ||
            !File::isAbsolutePath(name) || name.startsWith("//") || name.contains("/../") ||
            name.containsChar('\r') || name.containsChar('\n') ||
            id.containsChar('\r') || id.containsChar('\n')) return false;
        const File f(name);
        return f.hasFileExtension("vst3;component") && f.getFullPathName()==name;
    }

    var listDocument() const {
        var doc(new DynamicObject());
        doc.getDynamicObject()->setProperty("format","VitaDAW-FX-1");
        Array<var> entries;
        for (const auto& [name,id] : registry) {
            var entry(new DynamicObject());
            entry.getDynamicObject()->setProperty("path",name);
            entry.getDynamicObject()->setProperty("identity",id);
            entries.add(entry);
        }
        doc.getDynamicObject()->setProperty("effects",entries);
        return doc;
    }

    // Reading metadata must never scan or activate native code, even when a
    // listed path is currently absent. Recheck identity in the isolated scan.
    void openList(const File& file) {
        if (!file.existsAsFile() || file.getSize()>1024*1024)
            return show("Unreadable list or larger than 1 MiB.");
        const auto doc=readDocument(file);
        const auto* entries=doc["effects"].getArray();
        if (doc["format"].toString()!="VitaDAW-FX-1" || !entries || entries->isEmpty() || entries->size()>128)
            return show("Invalid FX list. Existing entries retained.");
        auto candidate=registry;
        for (const auto& e:*entries) {
            const auto name=e["path"].toString(), id=e["identity"].toString();
            if (!e["path"].isString() || !e["identity"].isString() || !validEntry(name,id) ||
                (candidate.contains(name) && candidate.at(name)!=id))
                return show("Invalid or conflicting entry. Existing list retained.");
            candidate[name]=id;
        }
        if (candidate.size()>128) return show("Maximum 128 registered effects. Current list retained.");
        registry.swap(candidate);
        for (const auto& [name,id]:registry) registerPath(File(name));
        show("Loaded paths only. Choose a trusted effect and use Scan to verify its version.");
    }

    void selected(Selection action, const File& path) {
        switch (action) {
        case Selection::loadList: openList(path); break;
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
        case Selection::saveList:
        case Selection::save: {
            const auto list=action==Selection::saveList;
            const auto target = path.withFileExtension(list ? "vdlist" : "vdfx");
            if (target.exists()) return show("Select a new filename.");
            const auto data = JSON::toString(list ? listDocument() : settings(),true);
            if (list && data.getNumBytesAsUTF8()>1024*1024)
                return show("The list exceeds 1 MiB.");
            TemporaryFile temp(target);
            if (!temp.getFile().replaceWithText(data))
                return show("Unable to stage the file.");
            std::error_code ec;
            fs::create_hard_link(native(temp.getFile()), native(target), ec);
            show(ec ? "Cannot publish. Existing files are protected." : list ? "Local FX paths saved." : "Preset saved.");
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
        insertApproved = false;
        approved = false;
        if (recording() || (processing && !stopped()))
            return show("Finish recording before scanning. Stop playback before rendering.");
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
        const auto name=plugin().getFullPathName();
        options->setProperty("plugin", name);
        if (!effect.isObject() && registry.contains(name))
            options->setProperty("identity",registry.at(name));
        if (processing) {
            options->setProperty("input", input.getFullPathName());
            options->setProperty("output", destination.getFullPathName());
            options->setProperty("bypass", bypass.getToggleState());
            options->setProperty("tailSeconds", tail.getSelectedId()-1);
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
        registry.erase(plugin().getFullPathName());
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

    void toggleLive() {
        insertApproved = false;
        if (monitor) return endLive("Monitor FX removed. Save a preset to keep these settings.");
        if (!application || !stopped() || application->inputMonitoringEnabled() ||
            application->loopbackLatencyReadModel().busy())
            return show("Stop playback and recording and turn off input monitoring first.");
        auto* slot=application->listeningSlot();
        auto device=application->deviceLatencyReadModel();
        if (!slot || !device.configurationAvailable || !device.confirmedBufferSizeFrames)
            return show("Choose an active stereo output in Audio setup first.");
        if (!approved) {
            approved=true;
            update();
            return show("Trusted VST3 only. A crash can close VitaDAW. Save first. Click Confirm to load.");
        }
        approved=false;
        try {
#if JUCE_MAC
            const auto digest = host::verifiedBundleDigest(plugin());
            if (digest.isEmpty() || digest != effect["binaryHash"].toString())
                throw std::runtime_error("Bundle changed or signature invalid. Scan again.");
#endif
            auto next=std::make_unique<MonitorPlugin>(plugin(),effect,settings(),
                device.sampleRateHz,static_cast<int>(device.confirmedBufferSizeFrames),2);
            const auto now=application->deviceLatencyReadModel();
            if (!stopped() || application->inputMonitoringEnabled() || application->loopbackLatencyReadModel().busy() ||
                !now.configurationAvailable || now.confirmedBufferSizeFrames!=device.confirmedBufferSizeFrames ||
                now.sampleRateHz!=device.sampleRateHz)
                throw std::runtime_error("Transport or output changed while opening the effect");
            next->start(*slot);
            monitor=std::move(next);
            invalidateRender();
            listenInfo.setText("Listening   /   " + String(monitor->milliseconds(),1) +
                " ms FX delay   /   Remove FX before recording. Closing this window removes FX.",dontSendNotification);
            show("Play to audition. Remove FX before saving a preset or rendering offline.");
            startTimer(100);
        } catch (const std::exception& e) {
            show(String("Cannot load monitor effect. ") + e.what());
        } catch (...) {
            show("Cannot load monitor effect.");
        }
        update();
    }

    void endLive(String reason) {
        stopTimer();
        try {
            monitor->stop();
            effect=monitor->capture(effect);
            changes.clear();
            if (!effect["state"].isString()) {
                const auto entries=effect["parameters"];
                for (int i=0;i<entries.size();++i)
                    changes[i]=static_cast<double>(entries[i]["value"]);
            }
        } catch (...) {
            reason="FX removed. Could not retain all settings from the plug-in.";
        }
        monitor.reset();
        dry.setToggleState(false,dontSendNotification);
        listenInfo.setText("VST3 only. Loads in this app. Disable input monitoring and stop transport first.",dontSendNotification);
        showValue();
        update();
        show(reason);
    }

    void timerCallback() override {
        if (monitor) {
            using S=MonitorPlugin::Status;
            if (!monitor->attached())
                return endLive("Monitor FX removed after input, session or device change.");
            switch(monitor->status()) {
                case S::ready: break;
                case S::missedDeadline: return endLive("Monitor FX stopped. Processing missed a deadline. Dry output restored.");
                case S::invalidSignal: return endLive("Monitor FX stopped. Invalid samples rejected.");
                case S::formatChanged: return endLive("Monitor FX stopped. Format or latency changed. Check output settings.");
                case S::pluginFailed: return endLive("Monitor FX failed. Dry output restored.");
            }
            const auto peak=monitor->peakHold();
            meter.setColour(TextButton::buttonColourId, Colour{peak>=1.f ? 0xff9d372b : 0xff22484a});
            meter.setButtonText(String(peak>=1.f ? "CLIP   " : "Peak   ") +
                (peak>0.f ? String(20.f * std::log10(peak),1)+" dBFS" : "-inf dBFS"));
            if (!value.isMouseButtonDown() && !value.hasKeyboardFocus(true)) showValue();
            return;
        }
        if (!worker) return;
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
            const auto name=plugin().getFullPathName(), id=effect["identity"].toString();
            if (validEntry(name,id) && (registry.size()<128 || registry.contains(name))) registry[name]=id;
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
        if (!application->studioMixHistoryEnabled() && (application->canUndo() || application->canRedo()) &&
            (approvedRevision!=application->timelineRevision() || approvedFile!=finished)) {
            approvedRevision=application->timelineRevision();
            approvedFile=finished;
            return show("Import clears Undo and Redo. Click Import again to confirm or close to cancel.");
        }
        approvedRevision.reset();
        approvedFile=File{};
        auto result = commands->dispatch(commands::ImportAudioFile{native(finished), {0}, true});
        if (result.status != commands::CommandStatus::accepted) return show(String(result.message));
        finished = File{};
        update();
        show("Imported to a new track in the current project.");
        if (window->onImported) window->onImported();
    }

    ExternalPluginWindow* window{};
    commands::ICommandDispatcher* commands{};
    application::DawApplication* application{};
    std::unique_ptr<MonitorPlugin> monitor;
    bool approved{}, insertApproved{};
    std::optional<processors::ProcessorState> restoring;
    Label insertInfo;
    TextButton insert{"Add to insert chain"}, cancelRestore{"Cancel link"};
    Label listenTitle,listenInfo,offlineTitle;
    TextButton live{"Load monitor FX"},editor{"Original editor"},meter;
    ToggleButton dry{"A/B dry"};
    Label caption, info, inputName, status;
    ComboBox plugins, params, tail;
    Slider value;
    ToggleButton bypass{"Dry bypass"};
    TextButton browse{"Browse..."}, scan{"Scan"}, source{"Choose WAV..."}, render{"Render copy..."},
        save{"Save preset..."}, restore{"Load preset..."}, add{"Import copy to new track"}, cancel{"Cancel"};
    Array<File> paths;
    TextButton loadList{"Open list..."},saveList{"Save list..."};
    std::map<String,String> registry;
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
    setContentOwned(new HostPanel(this, &dispatcher, &app), true);
    if (juce::Desktop::getInstance().getDisplays().getPrimaryDisplay())
        centreWithSize(750, 496);
    else
        setBounds(0, 0, 750, 496);
    setVisible(true);
}

bool ExternalPluginWindow::selectBundle(const juce::File& bundle) {
    if (auto* p=dynamic_cast<HostPanel*>(getContentComponent())) return p->selectBundle(bundle);
    return false;
}

bool ExternalPluginWindow::restoreInsert(const processors::ProcessorState& state) {
    if (auto* p = dynamic_cast<HostPanel*>(getContentComponent())) return p->restoreInsert(state);
    return false;
}

bool ExternalPluginWindow::showInsertEditor(processors::ProcessorInstanceId id) {
    return hosted::showEditor(id);
}

bool ExternalPluginWindow::insertIsLive(processors::ProcessorInstanceId id) {
    return hosted::live(id);
}

juce::Image ExternalPluginWindow::diagnosticView() {
    HostPanel panel(nullptr,nullptr,nullptr);
    panel.setOpaque(false);
    juce::Image screenshot(juce::Image::RGB,panel.getWidth(),panel.getHeight(),true);
    juce::Graphics g(screenshot);
    g.fillAll(juce::Colour{0xff1d242c});
    panel.paintEntireComponent(g,true);
    return screenshot;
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
