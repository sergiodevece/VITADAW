#include "vitadaw/platform/juce/MidiEditor.h"
#include "vitadaw/platform/juce/MidiMedia.h"
#include <juce_audio_devices/juce_audio_devices.h>
#include <algorithm>
#include <atomic>
#include <bitset>
#include <chrono>
#include <deque>
#include <utility>

namespace vitadaw::platform::juce_adapter {
namespace {
using Clock = std::chrono::steady_clock;
using midi::quarter;
using midi::Tick;
constexpr int rows = 24;
constexpr int beats = 8;
constexpr Tick page = quarter * beats;
constexpr Tick step = quarter / 4;
const auto ink = juce::Colour{0xffd5e0e9};
const auto accent = juce::Colour{0xff4ce3bd};

struct MidiCapture final : juce::MidiInputCallback {
    Clock::time_point origin;
    double startSeconds{};
    std::array<midi::Arrival, midi::maxNotes * 2> data{};
    std::atomic<std::size_t> count{};
    std::atomic<bool> overflow{};
    std::atomic_flag writing = ATOMIC_FLAG_INIT;
    double position() const {
        return startSeconds + std::chrono::duration<double>(Clock::now() - origin).count();
    }
    void handleIncomingMidiMessage(juce::MidiInput*, const juce::MidiMessage& m) override {
        if (!m.isNoteOn() && !m.isNoteOff()) return;
        // Never block a platform MIDI callback, including on concurrent delivery.
        if (writing.test_and_set(std::memory_order_acquire)) {
            overflow.store(true);
            return;
        }
        const auto i = count.load(std::memory_order_relaxed);
        if (i < data.size()) {
            data[i] = {position(), m.getNoteNumber(), m.isNoteOn() ? m.getVelocity() : 0,
                       m.getChannel()};
            count.store(i + 1, std::memory_order_release);
        } else overflow.store(true);
        writing.clear(std::memory_order_release);
    }
};
}

class MidiEditorWindow::Editor final : public juce::Component, private juce::Timer {
public:
    Editor(MidiEditorWindow& owner, commands::ICommandDispatcher& dispatcher,
           application::DawApplication& app, std::optional<tracks::TrackId> selected)
        : owner_(owner), dispatcher_(dispatcher), app_(app) {
        setWantsKeyboardFocus(true);
        for (auto* b : {&open_, &save_, &freeze_, &undo_, &redo_, &remove_, &quantize_,
                        &up_, &down_, &higher_, &lower_, &next_, &prev_, &record_,
                        &audition_, &stop_, &refresh_}) addAndMakeVisible(*b);
        for (auto* box : {&inputs_, &outputs_}) addAndMakeVisible(*box);
        for (auto* s : {&velocity_, &length_, &channel_}) {
            s->setScrollWheelEnabled(false);
            s->setSliderStyle(juce::Slider::IncDecButtons);
            s->setTextBoxStyle(juce::Slider::TextBoxLeft, false, 64, 24);
            addAndMakeVisible(*s);
        }
        velocity_.setRange(1, 127, 1);
        velocity_.setValue(96, juce::dontSendNotification);
        channel_.setRange(1, 16, 1);
        channel_.setValue(1, juce::dontSendNotification);
        length_.setRange(1, midi::lastTick, 1);
        length_.setValue(quarter, juce::dontSendNotification);
        velocity_.onValueChange = channel_.onValueChange = length_.onValueChange = [this] {
            if (selected_ >= notes_.size()) return;
            auto next = notes_;
            auto& n = next[selected_];
            n.channel = int(channel_.getValue());
            n.velocity = int(velocity_.getValue());
            n.end = n.start + Tick(length_.getValue());
            apply(std::move(next), selected_);
        };
        open_.onClick = [this] { choose(true); };
        save_.onClick = [this] { choose(false); };
        addChildComponent(cancel_);
        addChildComponent(confirm_);
        cancel_.onClick = [this] {
            confirmAction_ = {};
            update();
            status("Draft preserved. Export MIDI or freeze a new track before closing.");
        };
        confirm_.onClick = [this] {
            auto action = std::exchange(confirmAction_, {});
            update();
            if (action) protect(action);
        };
        freeze_.onClick = [this] {
            if (!app_.session().projectFilePath.empty() && (app_.canUndo() || app_.canRedo()))
                confirm("Adding a frozen track clears the project's undo and redo history.",
                        "Freeze track", [this] { freeze(); });
            else protect([&] { freeze(); });
        };
        undo_.onClick = [this] { recall(undoStack_, redoStack_); };
        redo_.onClick = [this] { recall(redoStack_, undoStack_); };
        remove_.onClick = [this] {
            if (selected_ >= notes_.size()) return;
            auto next = notes_;
            next.erase(next.begin() + selected_);
            apply(std::move(next), none);
        };
        up_.onClick = [this] { transform(1, 0); };
        down_.onClick = [this] { transform(-1, 0); };
        quantize_.onClick = [this] { transform(0, step); };
        higher_.onClick = [this] { scroll(12, 0); };
        lower_.onClick = [this] { scroll(-12, 0); };
        prev_.onClick = [this] { scroll(0, -page); };
        next_.onClick = [this] { scroll(0, page); };
        record_.onClick = [this] { protect([&] { record(); }); };
        audition_.onClick = [this] { protect([&] { audition(); }); };
        stop_.onClick = [this] { stop(); };
        refresh_.onClick = [this] { discover(); };
        freeze_.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff166452});
        record_.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff8a303f});
        discover();
        message_ = "Click to add. Drag to move, drag the right edge to resize. Length in ticks (15360 per quarter).";
        if (selected) {
            const auto clips = app_.project().clipsForTrack(*selected);
            if (!clips.empty()) {
                const auto* source = app_.project().findSource(clips.front().source);
                if (source && source->media.originalPath.filename().string().starts_with("MIDI-"))
                    protect([&] { load(source->media.originalPath); });
            }
        }
        update();
    }

    ~Editor() override {
        stopTimer();
        input_.reset();
        releaseOutput();
    }
    bool pending() const { return bool(input_) || notes_ != saved_; }

    bool confirming() const { return bool(confirmAction_); }
    void confirm(juce::String message, juce::String label, std::function<void()> action) {
        confirmAction_ = std::move(action);
        confirm_.setButtonText(label);
        status(message);
        update();
        cancel_.grabKeyboardFocus();
    }
    void stop() {
        stopTimer();
        if (output_) {
            releaseOutput();
            status("MIDI output stopped");
        }
        cursor_ = -1;
        if (input_) {
            input_->stop();
            input_.reset();
            const auto end = capture_.position();
            if (transportStarted_ && app_.transport().playback != transport::PlaybackState::stopped) {
                const auto result = dispatcher_.dispatch(commands::Stop{});
                if (result.status != commands::CommandStatus::accepted)
                    juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                        "Stop failed", result.message);
            }
            transportStarted_ = false;
            protect([&] {
                midi::Notes next;
                const auto error = midi::capture({capture_.data.data(), capture_.count.load()},
                                                 end, app_.musicalTime(), next);
                if (!error.empty()) return status(error);
                apply(std::move(next), 0);
                reveal();
                status(capture_.overflow.load() ? "Incomplete take: input overload. Verify notes before saving."
                                                : "MIDI captured. Export or freeze to keep this draft.");
            });
        }
        update();
    }

    void resized() override {
        auto body = getLocalBounds().reduced(14);
        auto row = body.removeFromTop(34);
        auto place = [&](juce::Component& c, int width) {
            c.setBounds(row.removeFromLeft(width).reduced(2, 2));
        };
        place(open_, 114); place(save_, 105); place(freeze_, 162);
        place(undo_, 64); place(redo_, 64); place(remove_, 74);
        place(quantize_, 132); place(down_, 68); place(up_, 68);
        row = body.removeFromTop(34);
        place(prev_, 76); place(next_, 76); place(lower_, 78); place(higher_, 78);
        row.removeFromLeft(60); place(velocity_, 118);
        row.removeFromLeft(55); place(channel_, 118);
        row.removeFromLeft(76); place(length_, 130);
        row = body.removeFromBottom(30);
        cancel_.setBounds(row.removeFromRight(112).reduced(2, 1));
        confirm_.setBounds(row.removeFromRight(130).reduced(2, 1));
        row = body.removeFromBottom(34);
        place(inputs_, 200); place(record_, 114); place(outputs_, 200); place(audition_, 129);
        place(stop_, 79); place(refresh_, 90);
        body.removeFromTop(26);
        body.removeFromLeft(52);
        grid_ = body.withTrimmedBottom(8);
    }

    void paint(juce::Graphics& g) override {
        g.fillAll(juce::Colour{0xff14191f});
        g.setColour(ink);
        g.setFont(13.0f);
        const auto left = juce::Justification::centredLeft;
        g.drawText("Velocity", 328, 48, 56, 34, left);
        g.drawText("Chan.", 508, 48, 50, 34, left);
        g.drawText("Length", 683, 48, 60, 34, left);
        g.drawText(juce::String(int(notes_.size())) + " notes" + (pending() ? "  *" : ""),
                   876, 14, getWidth() - 889, 34, left);
        g.setColour(confirming() ? juce::Colour{0xfff9c169} : ink);
        g.drawText(message_, 16, getHeight() - 44, getWidth() - (confirming() ? 282 : 32), 30, left);
        if (grid_.isEmpty()) return;
        for (int i = 0; i < rows; ++i) {
            const int key = low_ + rows - 1 - i;
            const auto line = lane(key);
            g.setColour(juce::MidiMessage::isMidiNoteBlack(key) ?
                juce::Colour{0xff1a2129} : juce::Colour{0xff242e39});
            g.fillRect(line.withLeft(14).withTrimmedBottom(1));
            g.setColour(key % 12 ? ink : accent);
            g.drawText(juce::MidiMessage::getMidiNoteName(key, true, true, 4),
                       20, line.getY(), 44, line.getHeight(), left);
        }
        for (int i = 0; i <= 32; ++i) {
            const auto x = atX(first_ + step * i);
            g.setColour(i % 4 ? juce::Colour{0xff313c46} : juce::Colour{0xff536575});
            g.drawVerticalLine(x, float(grid_.getY()), float(grid_.getBottom()));
            if (i % 4 == 0 && i < 32) {
                g.setColour(ink);
                g.drawText("Q" + juce::String(int(first_ / quarter + i / 4 + 1)),
                           x + 3, grid_.getY() - 24, 88, 23, left);
            }
        }
        for (std::size_t i = 0; i < notes_.size(); ++i) {
            const auto n = i == selected_ && drag_ ? *drag_ : notes_[i];
            const auto note = bounds(n);
            if (note.isEmpty()) continue;
            g.setColour(i == selected_ ? juce::Colour{0xfff9c169} :
                accent.withAlpha(0.35f + n.velocity * (0.65f / 127)));
            g.fillRoundedRectangle(note.toFloat(), 2.0f);
            g.setColour(juce::Colours::black.withAlpha(0.5f));
            g.fillRect(note.withTrimmedLeft(std::max(0, note.getWidth() - 4)));
        }
        if (cursor_ >= first_ && cursor_ < first_ + page) {
            g.setColour(juce::Colour{0xfff57780});
            g.drawVerticalLine(atX(cursor_), float(grid_.getY()), float(grid_.getBottom()));
        }
    }

    void mouseDown(const juce::MouseEvent& e) override {
        if (busy()) return;
        drag_.reset();
        if (!grid_.contains(e.getPosition())) return;
        grabKeyboardFocus();
        for (auto i = notes_.size(); i > 0; --i) {
            auto r = bounds(notes_[i - 1]);
            if (r.contains(e.getPosition())) {
                select(i - 1);
                resize_ = e.x >= r.getRight() - std::min(7, r.getWidth() / 2);
                return;
            }
        }
        const auto start = first_ + (e.x - grid_.getX()) * 32 / grid_.getWidth() * step;
        auto next = notes_;
        next.push_back({start, start + Tick(length_.getValue()), atKey(e.y),
                        int(velocity_.getValue()), int(channel_.getValue())});
        resize_ = false;
        apply(std::move(next), notes_.size());
    }

    void mouseDrag(const juce::MouseEvent& e) override {
        if (busy() || selected_ >= notes_.size() || !e.mouseWasDraggedSinceMouseDown()) return;
        auto n = notes_[selected_];
        const Tick delta = std::llround(e.getDistanceFromDragStartX() * 32.0 / grid_.getWidth()) * step;
        if (resize_) n.end = std::max(n.start + step, n.end + delta);
        else {
            const Tick shift = std::max(-n.start, delta);
            n.start += shift;
            n.end += shift;
            n.key = atKey(e.y);
        }
        drag_ = n;
        repaint();
    }

    void mouseUp(const juce::MouseEvent&) override {
        if (busy() || !drag_ || selected_ >= notes_.size()) return;
        auto next = notes_;
        next[selected_] = *drag_;
        drag_.reset();
        apply(std::move(next), selected_);
    }

    bool keyPressed(const juce::KeyPress& k) override {
        if (busy()) return false;
        if (k == juce::KeyPress::deleteKey || k == juce::KeyPress::backspaceKey) {
            remove_.triggerClick();
            return true;
        }
        return false;
    }

private:
    static constexpr std::size_t none = std::size_t(-1);
    bool busy() const { return input_ || output_ || confirming(); }
    void status(juce::String text) { message_ = std::move(text); repaint(); }
    template<typename Action> void protect(Action action) {
        try { action(); }
        catch (const std::exception& e) { status(juce::String("MIDI error: ") + e.what()); }
    }
    int atX(Tick t) const {
        return grid_.getX() + int((t - first_) * grid_.getWidth() / page);
    }
    int atKey(int y) const {
        return low_ + rows - 1 - std::clamp((y - grid_.getY()) * rows / grid_.getHeight(), 0, rows - 1);
    }
    juce::Rectangle<int> lane(int key) const {
        const auto y = [&](int n) {
            return grid_.getY() + (n * grid_.getHeight() + rows - 1) / rows;
        };
        const int row = rows - 1 - (key - low_);
        return grid_.withTop(y(row)).withBottom(y(row + 1));
    }
    juce::Rectangle<int> bounds(midi::Note n) const {
        if (n.key < low_ || n.key >= low_ + rows || n.end <= first_ || n.start >= first_ + page)
            return {};
        const auto left = atX(std::max(n.start, first_));
        return lane(n.key).withLeft(left).withRight(std::min(grid_.getRight(),
            std::max(left + 3, atX(n.end)))).reduced(0, 1);
    }
    void scroll(int keys, Tick ticks) {
        low_ = std::clamp(low_ + keys, 0, 128 - rows);
        first_ = std::clamp(first_ + ticks, Tick{}, midi::lastTick / page * page);
        repaint();
    }
    void reveal() {
        if (notes_.empty()) return;
        const auto& n = notes_[selected_ < notes_.size() ? selected_ : 0];
        first_ = n.start / page * page;
        low_ = std::clamp(n.key - rows / 2, 0, 128 - rows);
        repaint();
    }
    void update() {
        for (juce::Component* c : getChildren()) c->setEnabled(!busy());
        stop_.setEnabled(input_ || output_);
        for (auto* b : {&cancel_, &confirm_}) {
            b->setEnabled(confirming());
            b->setVisible(confirming());
        }
        save_.setEnabled(!busy() && !notes_.empty());
        freeze_.setEnabled(save_.isEnabled());
        remove_.setEnabled(!busy() && selected_ < notes_.size());
        undo_.setEnabled(!busy() && !undoStack_.empty());
        redo_.setEnabled(!busy() && !redoStack_.empty());
        repaint();
    }
    void select(std::size_t index) {
        selected_ = index;
        if (index < notes_.size()) {
            const auto n = notes_[index];
            velocity_.setValue(n.velocity, juce::dontSendNotification);
            length_.setValue(double(n.end - n.start), juce::dontSendNotification);
            channel_.setValue(n.channel, juce::dontSendNotification);
        }
        update();
    }
    using History = std::deque<midi::Notes>;
    void apply(midi::Notes next, std::size_t index) {
        if (auto error = midi::validate(next); !error.empty()) {
            select(selected_);
            return status(error);
        }
        if (next != notes_) {
            undoStack_.push_back(std::move(notes_));
            if (undoStack_.size() > 16) undoStack_.pop_front();
            redoStack_.clear();
            notes_ = std::move(next);
            status("Draft changed. Export MIDI or freeze a new track before closing.");
        }
        select(index);
    }
    void recall(History& from, History& to) {
        if (from.empty()) return;
        to.push_back(std::move(notes_));
        notes_ = std::move(from.back());
        from.pop_back();
        select(none);
        reveal();
    }
    void transform(int shift, Tick snap) {
        auto next = notes_;
        if (auto error = midi::edit(next, shift, snap); !error.empty()) return status(error);
        apply(std::move(next), selected_);
        reveal();
    }

    void load(const std::filesystem::path& path) {
        midi::Notes next;
        if (auto e = midi::load(path, next); !e.empty()) return status(e);
        notes_.swap(next);
        saved_ = notes_;
        undoStack_.clear();
        redoStack_.clear();
        select(0);
        reveal();
        status("Source notes loaded. Project tempo applies. Controllers, clip trims and track grouping are not imported.");
    }
    void choose(bool opening) {
        if (opening && pending()) return status("Export, freeze or undo the current draft first");
        chooser_ = std::make_unique<juce::FileChooser>(
            opening ? "Import notes or reopen a frozen MIDI WAV" : "Export notes to a new MIDI file",
            juce::File{}, opening ? "*.mid;*.midi;*.wav" : "*.mid");
        juce::Component::SafePointer<Editor> safe{this};
        chooser_->launchAsync((opening ? juce::FileBrowserComponent::openMode :
            juce::FileBrowserComponent::saveMode) | juce::FileBrowserComponent::canSelectFiles,
            [safe, opening](const juce::FileChooser& f) {
                if (!safe || f.getResult() == juce::File{}) return;
                safe->protect([&] {
                    auto file = f.getResult();
                    if (!opening) file = file.withFileExtension("mid");
                    const std::filesystem::path path{file.getFullPathName().toStdString()};
                    if (opening) return safe->load(path);
                    auto e = midi::exportSmf(path, safe->notes_, safe->app_.project().musicalTime());
                    if (e.empty()) safe->saved_ = safe->notes_;
                    safe->status(e.empty() ? "Exported notes and project tempo as SMF 0" : e);
                });
            });
    }
    void freeze() {
        const auto project = app_.session().projectFilePath;
        if (project.empty()) return status("Save the project in the main window first, or export the draft as MIDI");
        if (app_.transport().playback != transport::PlaybackState::stopped)
            return status("Stop the project before printing MIDI");
        const auto file = project.parent_path() / ("MIDI-" + juce::Uuid{}.toString().substring(0, 12).toStdString() + ".wav");
        if (auto error = midi::print(file, notes_, app_.project().musicalTime(), app_.musicalTime()); !error.empty())
            return status(error);
        const auto result = dispatcher_.dispatch(commands::ImportAudioFile{file, {0}, true});
        if (result.status != commands::CommandStatus::accepted)
            return status("Import failed. Recover notes from " + file.filename().string() + "  " + result.message);
        saved_ = notes_;
        if (owner_.trackPrinted) owner_.trackPrinted();
        status("Added frozen mono track. Save the project. Print again after tempo changes. Older tracks stay active.");
    }

    void discover() {
        inList_ = juce::MidiInput::getAvailableDevices();
        outList_ = juce::MidiOutput::getAvailableDevices();
        auto reload = [](auto& box, const auto& devices, juce::String name) {
            box.clear(juce::dontSendNotification);
            box.setTextWhenNothingSelected(devices.isEmpty() ? "No MIDI " + name : "Select MIDI " + name);
            int i = 0;
            for (const auto& d : devices) box.addItem(d.name, ++i);
        };
        reload(inputs_, inList_, "input");
        reload(outputs_, outList_, "output");
    }
    void record() {
        if (pending()) return status("Save, freeze or undo the draft first. Recording starts a separate take.");
        const auto i = inputs_.getSelectedItemIndex();
        if (i < 0) return status("Select a MIDI input");
        if (app_.loopEnabled() || app_.transport().playback != transport::PlaybackState::stopped)
            return status("Stop and disable looping before MIDI capture");
        auto input = juce::MidiInput::openDevice(inList_[i].identifier, &capture_);
        if (!input) return status("Cannot open MIDI input");
        capture_.count.store(0);
        capture_.overflow.store(false);
        capture_.startSeconds = double(app_.transport().position.value) / app_.project().sampleRate().hertz();
        capture_.origin = Clock::now();
        if (app_.project().duration().value > 0 || app_.metronomeEnabled()) {
            const auto result = dispatcher_.dispatch(commands::Play{});
            if (result.status != commands::CommandStatus::accepted) return status(result.message);
            transportStarted_ = true;
        }
        input_ = std::move(input);
        input_->start();
        update();
        startTimerHz(30);
        status(transportStarted_ ? "Recording MIDI with project playback. Stop ends the take."
                                 : "Recording MIDI from the current playhead using the project tempo. No backing.");
    }

    void audition() {
        const auto i = outputs_.getSelectedItemIndex();
        if (i < 0 || notes_.empty()) return status("Select an output and add notes first");
        schedule_.clear();
        for (auto event : midi::orderedEvents(notes_)) {
            const auto time = app_.musicalTime().secondsAt({double(event.tick) / quarter});
            if (!time) return status("MIDI time out of range");
            schedule_.push_back({time.value.value, event});
        }
        output_ = juce::MidiOutput::openDevice(outList_[i].identifier);
        if (!output_) return status("Cannot open MIDI output");
        nextEvent_ = 0;
        origin_ = Clock::now();
        update();
        status("External MIDI audition from Q1, project tempo. Stop releases held notes.");
        startTimerHz(120);
    }

    void releaseOutput() {
        if (!output_) return;
        // Only release keys this panel actually emitted. A global CC 123 could
        // silence another user of the same destination.
        for (std::size_t i = 0; i < active_.size(); ++i)
            if (active_.test(i)) output_->sendMessageNow(juce::MidiMessage::noteOff(
                int(i / 128) + 1, int(i % 128)));
        active_.reset();
        output_.reset();
    }
    void timerCallback() override {
        const auto elapsed = output_ ? std::chrono::duration<double>(Clock::now() - origin_).count()
                                     : capture_.position();
        if (input_ && (capture_.overflow.load() || (transportStarted_ &&
            app_.transport().playback != transport::PlaybackState::playing))) return stop();
        if (output_) {
            while (nextEvent_ < schedule_.size() && schedule_[nextEvent_].first <= elapsed) {
                const auto e = schedule_[nextEvent_++].second;
                output_->sendMessageNow(e.velocity ? juce::MidiMessage::noteOn(
                    e.channel, e.key, juce::uint8(e.velocity)) : juce::MidiMessage::noteOff(e.channel, e.key));
                active_.set((e.channel - 1) * 128 + e.key, e.velocity != 0);
            }
            if (nextEvent_ == schedule_.size()) return stop();
        }
        const auto q = app_.musicalTime().quarterNotePositionAt(timeline::Seconds{elapsed});
        if (!q || q.value.value > double(midi::lastTick) / quarter) return stop();
        cursor_ = Tick(q.value.value * quarter);
        first_ = cursor_ / page * page;
        repaint();
    }

    MidiEditorWindow& owner_;
    commands::ICommandDispatcher& dispatcher_;
    application::DawApplication& app_;
    std::function<void()> confirmAction_;
    juce::TextButton cancel_{"Cancel"}, confirm_{"Confirm"};
    juce::TextButton open_{"Open MIDI / WAV"}, save_{"Export MIDI"}, freeze_{"Freeze to new track"};
    juce::TextButton undo_{"Undo"}, redo_{"Redo"}, remove_{"Delete"};
    juce::TextButton quantize_{"Quantize all 1/16"}, up_{"All +1"}, down_{"All -1"};
    juce::TextButton prev_{"Earlier"}, next_{"Later"}, higher_{"Oct +"}, lower_{"Oct -"};
    juce::TextButton record_{"Record MIDI"}, audition_{"Play MIDI out"}, stop_{"Stop"}, refresh_{"Rescan"};
    juce::Slider length_, velocity_, channel_;
    juce::ComboBox inputs_, outputs_;
    juce::Array<juce::MidiDeviceInfo> inList_, outList_;
    juce::String message_;
    juce::Rectangle<int> grid_;
    midi::Notes notes_, saved_;
    History undoStack_, redoStack_;
    std::size_t selected_{none};
    std::optional<midi::Note> drag_;
    Tick first_{}, cursor_{-1};
    int low_{48};
    bool resize_{}, transportStarted_{};
    std::unique_ptr<juce::FileChooser> chooser_;
    MidiCapture capture_;
    std::unique_ptr<juce::MidiInput> input_;
    std::unique_ptr<juce::MidiOutput> output_;
    std::vector<std::pair<double, midi::Event>> schedule_;
    std::size_t nextEvent_{};
    Clock::time_point origin_;
    std::bitset<128 * 16> active_;
};

MidiEditorWindow::MidiEditorWindow(commands::ICommandDispatcher& dispatcher,
    application::DawApplication& app, std::optional<tracks::TrackId> selected)
    : DialogWindow("VitaDAW   /   MIDI notes", juce::Colour{0xff14191f}, true) {
    setUsingNativeTitleBar(true);
    editor_ = new Editor(*this, dispatcher, app, selected);
    setContentOwned(editor_, false);
    if (juce::Desktop::getInstance().getDisplays().getPrimaryDisplay() != nullptr)
        centreWithSize(1010, 608);
    else
        setBounds(0, 0, 1010, 608); // no monitor in a headless component test
    enterModalState(true, nullptr, false);
}

bool MidiEditorWindow::hasPendingEdits() const {
    return isVisible() && editor_->pending();
}
void MidiEditorWindow::closeButtonPressed() {
    if (editor_->confirming()) return;
    editor_->stop();
    auto close = [this] {
        exitModalState(0);
        setVisible(false);
    };
    if (!hasPendingEdits()) return close();
    editor_->confirm("Discard this MIDI draft? Export MIDI or freeze a new track to keep it.",
                     "Discard draft", std::move(close));
}
} // namespace vitadaw::platform::juce_adapter
