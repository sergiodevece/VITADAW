#pragma once

#include "vitadaw/application/DawApplication.h"
#include "vitadaw/application/ProjectSafety.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include "vitadaw/platform/files/RecoveryStorage.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>
#include <memory>

namespace vitadaw::platform::juce_adapter {

// All entry points and callbacks are confined to the JUCE message thread.
// A replaced component invalidates its outstanding dialogs. A change to the
// session while a dialog is open invalidates an earlier discard decision.
class ProjectActions final {
    using Load = commands::LoadProject;
    using SaveAs = commands::SaveProjectAs;
    using Code = persistence::PersistenceCode;
    using State = commands::CommandStatus;
    using Weak = juce::WeakReference<ProjectActions>;
public:
    ProjectActions(commands::ICommandDispatcher& dispatcher,
                   application::DawApplication& app,
                   std::function<void(const commands::CommandResult&)> report,
                   std::function<void()> loaded)
        : dispatcher_(dispatcher), app_(app), report_(std::move(report)), loaded_(std::move(loaded)) {}

    [[nodiscard]] bool busy() const noexcept { return dialog_ || chooser_ != nullptr; }

    void newProject() {
        if (!busy()) load({{}, false, Load::Source::emptySession});
    }

    void open(bool recover = false) {
        if (busy()) return;
        const auto initial = recover ? recoveryDirectory() : juce::File{};
        if (recover && !initial.isDirectory()) {
            warn("No recovery copies", "No automatic checkpoints have been created yet.");
            return;
        }
        pick(recover ? "Recover a copy, then Save As" : "Open VitaDAW project",
             initial, recover ? "*.autosave" : "*.vitadaw",
             juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
             [this, recover](const juce::File& file) {
                 load({path(file), false, recover ? Load::Source::recoveryCopy : Load::Source::document});
             });
    }

    void save(bool quitAfter = false) {
        if (busy()) return;
        const auto result = dispatcher_.dispatch(commands::SaveProject{});
        if (result.persistence.code == Code::savePathRequired) saveAs(quitAfter);
        else afterSave(result, quitAfter);
    }

    void saveAs(bool quitAfter = false) {
        pick("Save VitaDAW project", {}, "*.vitadaw",
             juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles,
             [this, quitAfter](const juce::File& selection) {
                 const auto file = selection.withFileExtension(".vitadaw");
                 // The final extension may differ from the chooser's selection.
                 // Publish exclusively even if the native panel already warned.
                 const auto result = dispatcher_.dispatch(SaveAs{path(file), SaveAs::Mode::createNew});
                 if (result.persistence.code != Code::destinationExists) {
                     afterSave(result, quitAfter);
                     return;
                 }
                 if (!file.existsAsFile() || file.isSymbolicLink()) {
                     warn("Cannot replace this path", "Choose another name for the project.");
                     return;
                 }
                 ask("Project already exists", "Replace this file?\n" + file.getFullPathName(),
                     "Save elsewhere", "Replace",
                     [this, file, quitAfter](int choice) {
                         if (choice == 1) saveAs(quitAfter);
                         if (choice == 2)
                             afterSave(dispatcher_.dispatch(SaveAs{path(file), SaveAs::Mode::replace}), quitAfter);
                     });
             });
    }

    void requestQuit() {
        if (busy()) return;
        switch (application::closeAction(app_.recordingPhase(), app_.session().dirty())) {
        case application::CloseAction::waitForRecording:
            warn("Recording in progress", "Stop recording and wait for the take to finish before quitting.");
            break;
        case application::CloseAction::quit:
            juce::JUCEApplicationBase::quit();
            break;
        case application::CloseAction::confirmDiscard:
            ask("Unsaved project", "Save changes before quitting?", "Save and quit", "Discard and quit",
                [this](int choice) {
                    if (choice == 1) save(true);
                    if (choice == 2 && application::closeAction(app_.recordingPhase(), app_.session().dirty())
                                           != application::CloseAction::waitForRecording)
                        juce::JUCEApplicationBase::quit();
                });
            break;
        }
    }

    void serviceAutosave(application::AutosaveSchedule& schedule) {
        const auto revision = app_.timelineRevision();
        if (busy() ||
            !schedule.due(application::AutosaveSchedule::Clock::now(), app_.session().dirty(), revision,
                          app_.recordingPhase(), app_.transport().playback))
            return;
        try {
            const auto directory = recoveryDirectory();
            const auto storage = files::prepareRecoveryDirectory(path(directory));
            if (storage != Code::success) {
                report_({State::rejected, storage == Code::capacityExceeded
                    ? "Autosave paused. Move older copies out of Recovery and save manually."
                    : "Recovery folder unavailable. Save manually."});
                return;
            }
            const auto& original = app_.session().projectFilePath;
            const auto label = original.empty() ? juce::String{"Untitled"}
                : juce::String{original.stem().string()}.substring(0, 40);
            const auto name = juce::Time::getCurrentTime().formatted("%Y-%m-%d_%H-%M-%S")
                + " " + label + " " + juce::Uuid{}.toString().substring(0, 8) + ".autosave";
            const auto result = dispatcher_.dispatch(
                SaveAs{path(directory.getChildFile(name)), SaveAs::Mode::recoveryCopy});
            if (result.status == State::accepted) {
                schedule.saved(revision);
                report_({State::accepted, "Recovery copy created. Save for a permanent project."});
            } else {
                report_({State::rejected, "Autosave failed. Save manually."});
            }
        } catch (...) {
            report_({State::rejected, "Autosave unavailable. Save manually."});
        }
    }

private:
    static juce::File recoveryDirectory() {
        auto parent = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory);
       #if JUCE_MAC
        parent = parent.getChildFile("Application Support");
       #endif
        return parent.getChildFile("VitaDAW").getChildFile("Recovery");
    }

    static std::filesystem::path path(const juce::File& file) {
       #if JUCE_WINDOWS
        return std::filesystem::path{file.getFullPathName().toWideCharPointer()};
       #else
        return std::filesystem::path{file.getFullPathName().toStdString()};
       #endif
    }

    void afterSave(const commands::CommandResult& result, bool quitAfter) {
        report_(result);
        if (result.status != State::accepted) {
            warn("Project not confirmed saved", result.persistence.code == Code::durabilityUncertain
                ? "The new file may be visible on disk. Save another copy before quitting."
                : "Stop transport, check the destination and try Save As. The project remains open.");
        } else if (quitAfter && application::closeAction(app_.recordingPhase(), app_.session().dirty())
                                   == application::CloseAction::quit) {
            juce::JUCEApplicationBase::quit();
        }
    }

    void load(Load request) {
        const auto result = dispatcher_.dispatch(request);
        if (result.status == State::accepted) {
            loaded_();
            if (app_.session().dirty())
                warn("Project restored", "Save the restored project to keep these changes.");
            return;
        }
        if (result.persistence.code == Code::unsavedChanges) {
            ask("Unsaved project", "Discard changes and replace the current session?",
                "Save and stay", "Discard and continue",
                [this, request](int choice) mutable {
                    if (choice == 1) save();
                    if (choice == 2) {
                        request.discardUnsaved = true;
                        load(request);
                    }
                });
            return;
        }
        if (result.persistence.code == Code::missingMedia || result.persistence.code == Code::mediaChanged) {
            const auto name = juce::String{result.persistence.path.filename().string()};
            ask("WAV missing or changed", "Select a folder containing the original WAV files. "
                "Names and SHA-256 fingerprints must match.\n" + name, "Locate folder", {},
                [this, request](int choice) {
                    if (choice != 1) return;
                    pick("Select original WAV folder", {}, {},
                         juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                         [this, request](const juce::File& folder) mutable {
                             request.relinkDirectory = path(folder);
                             load(request);
                         });
                });
            return;
        }
        report_(result);
    }

    void warn(const juce::String& title, const juce::String& message) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, title, message);
    }

    void ask(const juce::String& title, const juce::String& message, const juce::String& first,
             const juce::String& second, std::function<void(int)> callback) {
        if (busy()) return;
        dialog_ = true;
        // JUCE 9.0.2 showAsync can return a plain zero-based button index
        // with native alerts. These explicit helpers consistently map Cancel
        // to 0, the safe first action to 1, and the second action to 2.
        auto* completion = juce::ModalCallbackFunction::create(
            [weak = Weak{this}, revision = app_.timelineRevision(), callback = std::move(callback)](int choice) {
                if (!weak) return;
                weak->dialog_ = false;
                if (choice != 0 && weak->app_.timelineRevision() == revision) callback(choice);
            });
        constexpr auto icon = juce::MessageBoxIconType::WarningIcon;
        if (second.isEmpty())
            juce::AlertWindow::showOkCancelBox(icon, title, message, first, "Cancel", nullptr, completion);
        else
            juce::AlertWindow::showYesNoCancelBox(icon, title, message, first, second, "Cancel", nullptr, completion);
    }

    void pick(const juce::String& title, const juce::File& initial, const juce::String& pattern,
              int flags, std::function<void(const juce::File&)> callback) {
        if (busy()) return;
        chooser_ = std::make_unique<juce::FileChooser>(title, initial, pattern);
        chooser_->launchAsync(flags, [weak = Weak{this}, revision = app_.timelineRevision(),
                                     callback = std::move(callback)](const juce::FileChooser& picker) {
            // Release the old chooser only after its own callback returns.
            juce::MessageManager::callAsync([weak, revision, callback, file = picker.getResult()] {
                if (!weak) return;
                weak->chooser_.reset();
                if (file != juce::File{} && weak->app_.timelineRevision() == revision) callback(file);
            });
        });
    }

    commands::ICommandDispatcher& dispatcher_;
    application::DawApplication& app_;
    std::function<void(const commands::CommandResult&)> report_;
    std::function<void()> loaded_;
    std::unique_ptr<juce::FileChooser> chooser_;
    bool dialog_{};
    JUCE_DECLARE_WEAK_REFERENCEABLE(ProjectActions)
};
} // namespace vitadaw::platform::juce_adapter
