#pragma once

#include "vitadaw/application/DawApplication.h"
#include "vitadaw/application/ExportBatch.h"
#include "vitadaw/platform/juce/OfflineFileAnalysis.h"
#include "vitadaw/platform/juce/SpectrumPanel.h"

#include <juce_gui_basics/juce_gui_basics.h>
#include <cmath>

namespace vitadaw::platform::juce_adapter {

class ExportPanel final : public juce::Component, private juce::Timer {
public:
    explicit ExportPanel(application::DawApplication& app) : app_(app) {
        for (auto* component : std::initializer_list<juce::Component*>{
                &mode_, &format_, &rate_, &name_, &start_, &end_, &dither_, &full_,
                &go_, &cancel_, &progress_, &info_, &result_, &inspect_, &spectrum_})
            addAndMakeVisible(component);

        mode_.addItem("Stereo mix", 1);
        mode_.addItem("Stems by track", 2);
        mode_.setSelectedId(1, juce::dontSendNotification);
        format_.addItemList({"WAV   /   32-bit float", "WAV   /   16-bit PCM", "WAV   /   24-bit PCM",
                             "AIFF   /   16-bit PCM", "AIFF   /   24-bit PCM"}, 1);
        format_.setSelectedId(1, juce::dontSendNotification);
        for (int rate : {44100, 48000, 88200, 96000, 176400, 192000})
            rate_.addItem(juce::String(rate) + " Hz", rate);
        const auto projectRate = app_.project().sampleRate().hertz();
        rate_.setSelectedId(48000, juce::dontSendNotification);
        for (int i = 0; i < rate_.getNumItems(); ++i)
            if (projectRate == rate_.getItemId(i))
                rate_.setSelectedItemIndex(i, juce::dontSendNotification);
        name_.setInputRestrictions(64);
        name_.setText("Mix");
        for (auto* field : {&start_, &end_})
            field->setInputRestrictions(16, "0123456789");
        fullRange();
        full_.onClick = [this] { fullRange(); };
        dither_.setToggleState(true, juce::dontSendNotification);
        format_.onChange = [this] { refresh(); };
        mode_.onChange = [this] { refresh(); };
        inspect_.onClick = [this] { chooseAnalysis(); };
        go_.onClick = [this] { chooseDirectory(); };
        go_.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff116b63});
        cancel_.onClick = [this] { cancelExport(); };
        info_.setColour(juce::Label::textColourId, juce::Colour{0xffc7cfd5});
        result_.setJustificationType(juce::Justification::topLeft);
        result_.setMinimumHorizontalScale(0.9f);
        progress_.setColour(juce::ProgressBar::foregroundColourId, juce::Colour{0xff36bfa6});
        refresh();
        setSize(626, 568);
    }

    ~ExportPanel() override { stopTimer(); }

    // A close request during export initiates cancellation and leaves the
    // window visible so that published files and any errors can be reported.
    bool canClose() {
        if (batch_ || analysis_) cancelExport();
        return !batch_ && !analysis_ && !choosing_;
    }

    void resized() override {
        auto area = getLocalBounds().reduced(18, 12);
        spectrum_.setBounds(area.removeFromBottom(200).reduced(4, 0));
        auto row = area.removeFromTop(58);
        field(0, "Output", mode_, row.removeFromLeft(180));
        field(1, "Format", format_, row.removeFromLeft(238));
        field(2, "Sample rate", rate_, row);
        row = area.removeFromTop(58);
        field(3, "Start frame", start_, row.removeFromLeft(225));
        field(4, "End frame (exclusive)", end_, row.removeFromLeft(225));
        full_.setBounds(row.withTrimmedTop(21).reduced(4, 3));
        row = area.removeFromTop(58);
        field(5, "File name without extension", name_, row.removeFromLeft(355));
        dither_.setBounds(row.withTrimmedTop(21).reduced(4, 3));
        info_.setBounds(area.removeFromTop(44));
        row = area.removeFromTop(40);
        go_.setBounds(row.removeFromRight(190).reduced(4, 4));
        cancel_.setBounds(row.removeFromRight(95).reduced(4, 4));
        inspect_.setBounds(row.removeFromRight(130).reduced(4, 4));
        progress_.setBounds(row.reduced(4, 9));
        area.removeFromTop(8);
        result_.setBounds(area);
    }

private:
    void field(int index, const juce::String& text, juce::Component& editor, juce::Rectangle<int> r) {
        auto& label = labels_[index];
        addAndMakeVisible(label);
        label.setText(text, juce::dontSendNotification);
        label.setBounds(r.removeFromTop(21));
        editor.setTitle(text);
        editor.setBounds(r.reduced(4, 3));
    }

    void fullRange() {
        start_.setText("0");
        end_.setText(juce::String(static_cast<juce::int64>(app_.project().duration().value)));
    }

    void refresh() {
        const auto active = !batch_ && !analysis_ && !choosing_;
        for (auto* control : std::initializer_list<juce::Component*>{
                &mode_, &format_, &rate_, &name_, &go_, &full_, &start_, &end_, &inspect_})
            control->setEnabled(active);
        dither_.setEnabled(active && format_.getSelectedId() != 1);
        cancel_.setEnabled(batch_ || analysis_);
        info_.setText(mode_.getSelectedId() == 1
            ? "Range uses project frames. The mix includes active inserts, sends and master processing."
            : "One stereo file per track in session order. Mute, solo, sends and master processing apply. "
              "Nonlinear effects can change the sum.", juce::dontSendNotification);
    }

    void message(const juce::String& text, bool failure = false) {
        result_.setColour(juce::Label::textColourId,
                          juce::Colour{failure ? 0xffffb079U : 0xffc9e8e2U});
        result_.setText(text, juce::dontSendNotification);
    }

    void chooseAnalysis() {
        if (batch_ || choosing_ || analysis_) return;
        chooser_ = std::make_unique<juce::FileChooser>(
            "Analyze a local WAV or AIFF file", juce::File{}, "*.wav;*.aiff;*.aif");
        choosing_ = true;
        refresh();
        chooser_->launchAsync(juce::FileBrowserComponent::openMode |
                              juce::FileBrowserComponent::canSelectFiles,
            [safe = juce::Component::SafePointer<ExportPanel>{this}](const juce::FileChooser& f) {
                if (!safe) return;
                const auto file = f.getResult();
                safe->choosing_ = false;
                if (file != juce::File{}) {
                    try {
                        safe->analysisName_ = file.getFileName();
                        safe->analysis_ = std::make_unique<OfflineFileAnalysis>(file);
                        safe->spectrum_.display({}, {});
                        safe->progressValue_ = 0;
                        safe->message("Analyzing " + safe->analysisName_);
                        safe->startTimerHz(15);
                    } catch (...) {
                        safe->message("Unable to start analysis.", true);
                    }
                }
                safe->refresh();
            });
    }

    void chooseDirectory() {
        if (batch_ || choosing_ || analysis_) return;
        const auto phase = app_.recordingPhase();
        if (phase == audio::RecordingPhase::prepared || phase == audio::RecordingPhase::capturing ||
            phase == audio::RecordingPhase::finalizing)
            return message("Finish the recording first.", true);
        const auto name = name_.getText().trim();
        if (name.isEmpty() || name.startsWithChar('.') || juce::File::createLegalFileName(name) != name ||
            name.containsAnyOf("/\\:"))
            return message("Use a plain file name without folders or a leading dot.", true);
        const auto start = start_.getText().getLargeIntValue();
        const auto end = end_.getText().getLargeIntValue();
        if (start_.getText().isEmpty() || start < 0 || end <= start ||
            end > app_.project().duration().value)
            return message("Choose a non-empty range inside the session. Use Full range to reset.", true);

        static constexpr std::array formats{
            audio::ExportEncoding::wavFloat32, audio::ExportEncoding::wavPcm16,
            audio::ExportEncoding::wavPcm24, audio::ExportEncoding::aiffPcm16,
            audio::ExportEncoding::aiffPcm24};
        const auto index = format_.getSelectedItemIndex();
        if (index < 0 || rate_.getSelectedId() <= 0) return message("Choose an output format and rate.", true);
        audio::WavExportRequest request;
        request.render = {{start}, {end}, timeline::SampleRate{static_cast<double>(rate_.getSelectedId())}, 2};
        request.encoding = formats[static_cast<std::size_t>(index)];
        request.dither = index != 0 && dither_.getToggleState();
        const auto extension = index < 3 ? ".wav" : ".aiff";

        std::vector<audio::WavExportRequest> requests;
        if (mode_.getSelectedId() == 1) {
            request.destination = (name + extension).toStdString();
            requests.push_back(request);
        } else {
            for (const auto& track : app_.project().tracks()) {
                request.stem = track.id;
                const auto number = juce::String(static_cast<int>(requests.size()) + 1).paddedLeft('0', 3);
                request.destination = (name + "-" + number + extension).toStdString();
                requests.push_back(request);
            }
        }
        if (requests.empty()) return message("No tracks to export.", true);
        std::string error;
        auto job = app_.captureExport(error);
        if (!job) return message(error, true);
        chooser_ = std::make_unique<juce::FileChooser>("Choose an export folder");
        choosing_ = true;
        refresh();
        message("Existing files will be preserved.");
        chooser_->launchAsync(juce::FileBrowserComponent::openMode |
                              juce::FileBrowserComponent::canSelectDirectories,
            [safe = juce::Component::SafePointer<ExportPanel>{this},
             job = std::move(job), requests = std::move(requests)](const juce::FileChooser& f) mutable {
                if (!safe) return;
                const auto destination = f.getResult();
                safe->choosing_ = false;
                if (destination.isDirectory()) {
                    try {
                        for (auto& r : requests)
                            r.destination = std::filesystem::path{destination.getFullPathName().toStdString()} / r.destination;
                        safe->batch_ = std::make_unique<application::ExportBatch>(std::move(job), std::move(requests));
                        safe->progressValue_ = 0;
                        safe->message("Rendering to " + destination.getFullPathName());
                        safe->startTimerHz(15);
                    } catch (...) {
                        safe->message("Could not start background export.", true);
                    }
                } else {
                    job = {};
                    safe->message("Export cancelled.");
                }
                safe->refresh();
            });
    }

    void cancelExport() {
        if (analysis_) {
            analysis_->cancel();
            cancel_.setEnabled(false);
            return message("Cancelling analysis.");
        }
        if (!batch_) return;
        batch_->cancel();
        cancel_.setEnabled(false);
        message("Cancelling. Files already published will be kept.");
    }

    void timerCallback() override {
        if (analysis_) {
            const auto* report = analysis_->report();
            progressValue_ = analysis_->progress();
            if (!report) return;
            stopTimer();
            if (report->error) message(report->error, true);
            else {
                spectrum_.display(report->signal, analysisName_);
                message("Analysis complete. Sample peaks and RMS are shown in L / R order.");
            }
            analysis_.reset();
            refresh();
            return;
        }
        if (!batch_) return;
        const auto* report = batch_->report();
        progressValue_ = batch_->progress();
        if (!report) return;
        stopTimer();
        auto summary = juce::String(static_cast<int>(report->published)) + " file(s) exported.";
        if (report->unexpectedFailure) summary << " Unexpected export error.";
        if (!report->error.empty())
            summary << " " << juce::String(report->failedPath.filename().string()) << " - " << juce::String(report->error);
        if (report->clippedSamples > 0)
            summary << " Clipped samples: " << static_cast<juce::int64>(report->clippedSamples)
                    << ". Lower the master level or use float WAV.";
        if (report->published > 0) summary << " Hidden temporary links retained.";
        message(summary, report->unexpectedFailure || !report->error.empty() || report->clippedSamples > 0);
        batch_.reset();
        refresh();
    }

    application::DawApplication& app_;
    juce::ComboBox mode_, format_, rate_;
    juce::TextEditor name_, start_, end_;
    juce::ToggleButton dither_{"TPDF dither for integer PCM"};
    juce::TextButton full_{"Full range"}, go_{"Choose folder and export"}, cancel_{"Cancel"};
    juce::TextButton inspect_{"Analyze file"};
    SpectrumPanel spectrum_;
    juce::String analysisName_;
    std::unique_ptr<OfflineFileAnalysis> analysis_;
    juce::Label info_, result_;
    std::array<juce::Label, 6> labels_;
    double progressValue_{};
    juce::ProgressBar progress_{progressValue_};
    bool choosing_{};
    std::unique_ptr<juce::FileChooser> chooser_;
    std::unique_ptr<application::ExportBatch> batch_;
};

class ExportWindow final : public juce::DialogWindow {
public:
    explicit ExportWindow(application::DawApplication& app)
        : DialogWindow("VitaDAW  /  Export audio", juce::Colour{0xff1a1e23}, true) {
        setUsingNativeTitleBar(true);
        setContentOwned(new ExportPanel(app), true);
        if (juce::Desktop::getInstance().getDisplays().getPrimaryDisplay()) centreWithSize(626, 568);
    else setBounds(0,0,626,568);
        setVisible(true);
    }
    void closeButtonPressed() override {
        if (auto* panel = dynamic_cast<ExportPanel*>(getContentComponent()); panel && panel->canClose())
            setVisible(false);
    }
};

} // namespace vitadaw::platform::juce_adapter
