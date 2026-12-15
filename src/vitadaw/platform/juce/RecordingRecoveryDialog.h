#pragma once

#include "vitadaw/platform/files/CaptureRecovery.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <chrono>
#include <future>
#include <memory>

namespace vitadaw::platform::juce_adapter {

// Independent of the project and audio engine. The file worker owns only the
// selected folder or a value copy of the metadata. No callback captures the DAW.
class RecordingRecoveryDialog final : private juce::Timer {
    using Weak = juce::WeakReference<RecordingRecoveryDialog>;
    using Result = files::capture_recovery::Result;
    using Part = files::capture_recovery::Part;
public:
    ~RecordingRecoveryDialog() override {
        stopTimer();
        masterReference.clear();
        // An in-flight job holds no UI reference. Its future joins at teardown.
    }

    [[nodiscard]] bool busy() const noexcept {
        return chooser_ != nullptr || job_.valid() || menuOpen_;
    }
    void open(juce::File initial = {}) { pick(initial, false); }
    void browseTakes(juce::File initial = {}) { pick(initial, true); }

private:
    void pick(const juce::File& initial, bool originals) {
        if (busy()) return;
        originals_ = originals;
        chooser_ = std::make_unique<juce::FileChooser>(
            originals ? "Choose an Audio folder to browse recorded originals" :
                        "Choose the Audio folder containing unfinished takes", initial);
        chooser_->launchAsync(juce::FileBrowserComponent::openMode |
                              juce::FileBrowserComponent::canSelectDirectories,
            [weak = Weak{this}](const juce::FileChooser& picker) {
                if (!weak) return;
                const auto folder = picker.getResult();
                weak->chooser_.reset();
                if (folder == juce::File{}) return;
                weak->run([path = folder.getFullPathName().toStdString(), originals = weak->originals_] {
                    return files::capture_recovery::scan(path, originals);
                });
            });
    }
    template<typename F>
    void run(F work) {
        try {
            job_ = std::async(std::launch::async, std::move(work));
            startTimer(100);
        } catch (...) {
            report("Cannot start recovery", "The original recording remains untouched.");
        }
    }

    void timerCallback() override {
        if (!job_.valid() || job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        stopTimer();
        try {
            auto result = job_.get();
            if (!result.error.empty()) {
                report(originals_ ? "Recorded originals" : "Recording recovery", result.error);
            } else if (!result.output.empty() && originals_) {
                juce::File{juce::String{result.output.string()}}.revealToUser();
            } else if (!result.output.empty()) {
                report("Unverified take copied",
                       "Import this WAV into a test track and check for gaps or missing audio. "
                       "The original was preserved.\n\n" + juce::String{result.output.string()});
            } else {
                choose(std::move(result.candidates));
            }
        } catch (...) {
            report("Recovery could not finish", "Check the selected Audio folder. No original was deleted.");
        }
    }

    void choose(std::vector<Part> parts) {
        juce::PopupMenu menu;
        menu.addSectionHeader(originals_ ? "Verify and reveal the original WAV in Finder" :
                                           "Copy one unfinished take as a new WAV");
        int id = 0;
        for (const auto& part : parts) {
            const auto label = juce::String{part.source};
            menu.addItem(++id, (originals_ ? label : label.substring(1).dropLastCharacters(9))
                              + (part.channels == 2 ? "   Stereo   " : "   Mono   ")
                              + juce::String(double(part.frames) / part.rate, 2) + " s"
                              + "    " + juce::Time{part.modified * 1000}.formatted("%d %b %H:%M"));
        }
        menuOpen_ = true;
        menu.showMenuAsync(juce::PopupMenu::Options{},
            [weak = Weak{this}, candidates = std::move(parts)](int choice) {
                if (!weak) return;
                weak->menuOpen_ = false;
                if (choice <= 0 || static_cast<std::size_t>(choice) > candidates.size()) return;
                weak->run([part = candidates[static_cast<std::size_t>(choice - 1)], originals = weak->originals_] {
                    return originals ? files::capture_recovery::locateOriginal(part)
                                     : files::capture_recovery::recover(part);
                });
            });
    }

    static void report(const juce::String& title, const juce::String& message) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::InfoIcon, title, message);
    }
    std::future<Result> job_;
    std::unique_ptr<juce::FileChooser> chooser_;
    bool menuOpen_{}, originals_{};
    JUCE_DECLARE_WEAK_REFERENCEABLE(RecordingRecoveryDialog)
};

} // namespace vitadaw::platform::juce_adapter
