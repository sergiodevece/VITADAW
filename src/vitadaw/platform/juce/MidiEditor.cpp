#include "vitadaw/platform/juce/MidiEditor.h"
#include "vitadaw/platform/juce/MidiMedia.h"
#include "vitadaw/platform/juce/MidiHeritage.h"
#include "vitadaw/audio/MidiPreviewBus.h"
#include <juce_audio_devices/juce_audio_devices.h>
#include <algorithm>
#include <atomic>
#include <bitset>
#include <chrono>
#include <deque>
#include <utility>

namespace vitadaw::platform::juce_adapter {
namespace {
namespace live = ::vitadaw::midi;
using Clock = std::chrono::steady_clock;
using midi::quarter;
using midi::Tick;
constexpr int rows = 24;

constexpr Tick step = quarter / 4;
const auto ink = juce::Colour{0xffd5e0e9};
const auto accent = juce::Colour{0xff4ce3bd};

struct MidiCapture final : juce::MidiInputCallback {
    Clock::time_point origin;
    double startSeconds{};
    std::array<midi::Arrival, midi::maxNotes * 2> data{};
    std::atomic<std::size_t> count{};
    struct Change { double seconds{}; int number{}, value{}, channel{}; };
    std::array<Change, live::maxControls> changes{};
    std::atomic<std::size_t> changed{};
    std::atomic<bool> overflow{};
    live::Port* route{};
    int channel{};
    std::atomic_flag writing = ATOMIC_FLAG_INIT;
    // Set before starting this input, cleared after its callbacks stop.
    audio::MidiPreview* instrument{};
    bool keyboardOnly{};
    double position() const {
        return startSeconds + std::chrono::duration<double>(Clock::now() - origin).count();
    }
    void handleIncomingMidiMessage(juce::MidiInput*, const juce::MidiMessage& m) override {
        if (channel && channel != m.getChannel()) return;
        const bool note = m.isNoteOn() || m.isNoteOff();
        if (!note && !m.isController() && !m.isPitchWheel()) return;
        // Never block a platform MIDI callback, including on concurrent delivery.
        if (writing.test_and_set(std::memory_order_acquire)) {
            overflow.store(true);
            return;
        }
        const int number = note ? m.getNoteNumber() : m.isController() ? m.getControllerNumber() : live::pitchBend;
        const int value = note ? (m.isNoteOn() ? m.getVelocity() : 0)
                               : m.isController() ? m.getControllerValue() : m.getPitchWheelValue();
        const auto kind = !note ? live::Message::Kind::control :
                          value ? live::Message::Kind::on : live::Message::Kind::off;
        if (route && !route->push({kind, m.getChannel(), number, value})) overflow.store(true);
        if (instrument && note) instrument->push({number, value, m.getChannel()});
        if (keyboardOnly) {
            writing.clear(std::memory_order_release);
            return;
        }
        if (!note) {
            const auto i = changed.load(std::memory_order_relaxed);
            if (i < changes.size()) {
                changes[i] = {position(), number, value, m.getChannel()};
                changed.store(i+1, std::memory_order_release);
            } else overflow.store(true);
            writing.clear(std::memory_order_release);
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
    Editor(MidiEditorWindow* owner, commands::ICommandDispatcher& dispatcher,
           application::DawApplication& app, std::optional<tracks::TrackId> selected)
        : owner_(owner), dispatcher_(dispatcher), app_(app) {
        setWantsKeyboardFocus(true);
        for (auto* b : {&open_, &save_, &freeze_, &undo_, &redo_, &remove_, &quantize_,
                        &up_, &down_, &higher_, &lower_, &next_, &prev_, &record_,
                        &audition_, &stop_, &refresh_, &preview_, &keys_, &zoomIn_, &zoomOut_}) addAndMakeVisible(*b);
        addAndMakeVisible(monitor_);
        setupRegion();
        monitor_.setTooltip("Monitor through the applied track during playback. Sine monitor for standalone drafts.");
        keys_.setTooltip("Play the applied instrument during playback, or the standalone sine while stopped");
        preview_.setTooltip("Play this draft from the start using the project tempo, without creating audio files");
        preview_.setColour(juce::TextButton::buttonColourId,juce::Colour{0xff236c65});
        zoomIn_.onClick = [this]{zoom(true);};
        zoomOut_.onClick = [this]{zoom(false);};
        zoomIn_.setTooltip("Zoom in around the selected note");
        zoomOut_.setTooltip("Show more beats");
        preview_.onClick=[this]{protect([this]{preview();});};
        keys_.onClick=[this]{protect([this]{record(true);});};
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
        length_.setTooltip("Note length in ticks. 3,840 = 1/16, 7,680 = 1/8, 15,360 = one quarter.");
        velocity_.setTooltip("Velocity of the selected notes, 1 to 127");
        channel_.setTooltip("MIDI channel of the selected notes, 1 to 16");
        length_.setRange(1, midi::lastTick, 1);
        length_.setValue(quarter, juce::dontSendNotification);
        auto edit=[this](juce::Slider* control){
            return [this,control]{
                if (busy() || selected_>=notes_.size()) return;
                auto next=notes_;
                for (std::size_t i=0;i<next.size();++i) if(marked_.test(i)) {
                    auto& n=next[i];
                    if(control==&channel_) n.channel=int(channel_.getValue());
                    if(control==&velocity_) n.velocity=int(velocity_.getValue());
                    if(control==&length_) n.end=n.start+Tick(length_.getValue());
                }
                apply(std::move(next),selected_,true);
            };
        };
        velocity_.onValueChange=edit(&velocity_);
        channel_.onValueChange=edit(&channel_);
        length_.onValueChange=edit(&length_);
        open_.onClick = [this] { choose(true); };
        save_.onClick = [this] { choose(false); };
        addChildComponent(cancel_);
        addChildComponent(confirm_);
        cancel_.onClick = [this] {
            confirmAction_ = {};
            update();
            status("Draft preserved. Apply to a project track to keep edits.");
        };
        confirm_.onClick = [this] {
            auto action = std::exchange(confirmAction_, {});
            update();
            if (action) protect(action);
        };
        freeze_.onClick = [this] {
            if (!app_.studioMixHistoryEnabled() && !app_.session().projectFilePath.empty() && (app_.canUndo() || app_.canRedo()))
                confirm("Adding a frozen track clears the project's undo and redo history.",
                        "Freeze track", [this] { freeze(); });
            else protect([&] { freeze(); });
        };
        undo_.onClick = [this] { recall(undoStack_, redoStack_); };
        redo_.onClick = [this] { recall(redoStack_, undoStack_); };
        remove_.onClick = [this] {
            if (selected_ >= notes_.size()) return;
            midi::Notes next;
            next.reserve(notes_.size());
            for(std::size_t i=0;i<notes_.size();++i) if(!marked_.test(i)) next.push_back(notes_[i]);
            apply(std::move(next), none);
        };
        up_.onClick = [this] { transform(1, 0); };
        down_.onClick = [this] { transform(-1, 0); };
        quantize_.onClick = [this] { transform(0, step); };
        higher_.onClick = [this] { scroll(12, 0); };
        lower_.onClick = [this] { scroll(-12, 0); };
        prev_.onClick = [this] { scroll(0, -page()); };
        next_.onClick = [this] { scroll(0, page()); };
        record_.onClick = [this] { protect([&] { record(); }); };
        audition_.onClick = [this] { protect([&] { audition(); }); };
        stop_.onClick = [this] { stop(); };
        refresh_.onClick = [this] { discover(); };
        freeze_.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff166452});
        record_.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff8a303f});
        if (owner_) discover();
        else {
            // Off-screen inspection of repeated independent test strikes at
            // different velocities. Never enumerate devices or start sound.
            inputs_.setTextWhenNothingSelected("No MIDI input");
            outputs_.setTextWhenNothingSelected("No MIDI output");
            for (int i=0;i<4;++i)
                notes_.push_back({2*quarter*i,2*quarter*i+(i+1)*step,60,30+i*30,1});
            saved_=notes_;
            select(1);
        }
        message_ = "Click to add. Cmd-click for multiple notes. Drag the right edge to resize. Space auditions the draft.";
        if (selected && app_.project().findTrack(*selected) && app_.project().findTrack(*selected)->midiRegion) {
            track_ = *selected;
            settings_ = *app_.project().findTrack(*selected)->midiRegion;
            notes_ = saved_ = std::move(settings_.notes);
            controls_ = savedControls_ = std::move(settings_.controls);
            settings_.notes.clear();
            settings_.controls.clear();
            if (auto* bus = app_.midiPreviewBus()) port_ = bus->midiPort(track_);
            select(notes_.empty() ? none : 0);
            message_ = settings_.sound == live::Sound::heritage && !hasHeritage()
                ? "Heritage is inactive. Click LAB-S1 to authorise the verified 0.1.3 instrument."
                : "Editing " + juce::String(app_.project().findTrack(*selected)->name) +
                    ". Apply MIDI updates this track. Play project uses the applied region.";
        } else if (selected) {
            const auto clips = app_.project().clipsForTrack(*selected);
            if (!clips.empty()) {
                const auto* source = app_.project().findSource(clips.front().source);
                if (source && source->media.originalPath.filename().string().starts_with("MIDI-"))
                    protect([&] { load(source->media.originalPath); });
            }
        }
        restoreRegion();
        update();
        if (owner_) startTimerHz(20);
    }

    ~Editor() override {
        stopTimer();
        releaseInput();
        releasePreview();
        releaseOutput();
    }
    bool pending() const {
        return (input_ && !capture_.keyboardOnly) || notes_ != saved_ ||
               controls_ != savedControls_ || settingsChanged() || guiTouched_;
    }
    bool ownsEditor(const juce::Component* component) const {
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
        if (auto* h = heritage()) return h->owns(component);
#else
        (void)component;
#endif
        return false;
    }
    bool finish() {
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
        // Discard must revert the audible device too. Construct its replacement
        // while the existing one remains owned by the preview bus.
        if (guiTouched_) {
            if (auto* current = heritage()) {
                if (app_.transport().playback != transport::PlaybackState::stopped) {
                    status("Stop project before discarding a live Heritage draft. Apply MIDI keeps it.");
                    return false;
                }
                try {
                    const auto* t = app_.project().findTrack(track_);
                    if (!t || !t->midiRegion || t->midiRegion->liveGrant != settings_.liveGrant) {
                        status("Instrument changed. Reopen or apply the current region.");
                        return false;
                    }
                    auto saved = std::make_unique<MidiHeritage>(current->sampleRate(), t->midiRegion->state);
                    current->hide();
                    app_.midiPreviewBus()->connect(track_,settings_.liveGrant,std::move(saved));
                } catch (...) {
                    status("Cannot restore LAB-S1. Keep the draft open or apply it.");
                    return false;
                }
            }
        }
#endif
        stopTimer();
        hideEditor();
        return true;
    }
    void hideEditor() {
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
        if (auto* h = heritage()) h->hide();
#endif
    }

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
        const bool keyboardOnly = input_ && capture_.keyboardOnly;
        if (instrument_) status("Instrument preview stopped");
        const bool captured = input_ && !keyboardOnly;
        releaseInput();
        releasePreview();
        if (captured) {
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
                midi::Controls changes;
                changes.reserve(capture_.changed.load());
                for (std::size_t i = 0; i < capture_.changed.load(); ++i) {
                    const auto& c = capture_.changes[i];
                    const auto q = app_.musicalTime().quarterNotePositionAt(timeline::Seconds{c.seconds});
                    if (!q || q.value.value * quarter > midi::lastTick)
                        return status("Controller time out of range. Previous region retained.");
                    changes.push_back({std::llround(q.value.value * quarter), c.number, c.value, c.channel});
                }
                apply(std::move(next), 0, false, std::move(changes));
                reveal();
                status(capture_.overflow.load() ? "Incomplete take: input overload. Verify notes before saving."
                                                : "MIDI captured. Apply MIDI to keep notes and controllers in the project.");
            });
        }
        update();
        if (owner_) startTimerHz(20);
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
        row.removeFromLeft(6); place(zoomOut_,49); place(zoomIn_,49);
        row = body.removeFromBottom(30);
        cancel_.setBounds(row.removeFromRight(112).reduced(2, 1));
        confirm_.setBounds(row.removeFromRight(130).reduced(2, 1));
        row = body.removeFromBottom(34);
        place(preview_,101);
        place(inputs_,155); place(keys_,72); place(monitor_,79); place(record_,107);
        place(outputs_,148); place(audition_,114);
        place(stop_,72); place(refresh_,78);
        row = body.removeFromBottom(35);
        place(commit_, 128); place(playProject_, 108); place(stopProject_, 109);
        place(panic_, 68); place(inputChannel_, 115); place(lab_, 108);
        place(nativeUI_, 88); place(sine_, 86); place(mute_, 70); place(clear_, 78);
        row = body.removeFromBottom(36);
        place(gridSize_, 121);
        for (auto* slider : {&transpose_, &velShift_, &gate_, &strength_, &swing_, &delay_}) {
            const auto width = slider == &delay_ ? 143 : 141;
            row.removeFromLeft(42);
            place(*slider, width - 42);
        }
        body.removeFromTop(26);
        body.removeFromLeft(52);
        grid_ = body.withTrimmedBottom(8);
    }

    void paint(juce::Graphics& g) override {
        g.fillAll(juce::Colour{0xff14191f});
        g.setColour(ink);
        g.setFont(13.0f);
        const auto left = juce::Justification::centredLeft;
        int x = 138;
        for (auto label : {"Pitch", "Vel +/-", "Gate %", "Q %", "Swg %", "Delay"}) {
            g.drawText(label, x, getHeight()-149, 43, 36, left);
            x += 141;
        }
        g.drawText("Velocity", 328, 48, 56, 34, left);
        g.drawText("Chan.", 508, 48, 50, 34, left);
        g.drawText("Ticks", 683, 48, 60, 34, left);
        g.drawText(juce::String(int(marked_.count())) + " / " + juce::String(int(notes_.size())) +
                   " notes" + (pending() ? "  *" : ""),
                   876, 14, getWidth() - 889, 34, left);
        g.setColour(confirming() ? juce::Colour{0xfff9c169} : ink);
        g.drawText(message_, 16, getHeight() - 44, getWidth() - (confirming() ? 282 : 32), 30, left);
        if (grid_.isEmpty()) return;
        for (int i = 0; i < rows; ++i) {
            const int key = low_ + rows - 1 - i;
            const auto line = lane(key);
            const bool black=juce::MidiMessage::isMidiNoteBlack(key);
            g.setColour(black ? juce::Colour{0xff1a2129} : juce::Colour{0xff242e39});
            g.fillRect(line.withTrimmedBottom(1));
            auto keyCap=line.withLeft(14).withRight(grid_.getX()).withTrimmedBottom(1);
            g.setColour(key%12 ? juce::Colour{0xffc7d2dd} : accent);
            g.fillRect(keyCap);
            const auto blackKey=keyCap.withTrimmedRight(14);
            g.setColour(juce::Colour{0xff111820});
            if(black) g.fillRect(blackKey);
            g.setColour(black?ink:juce::Colour{0xff15212d});
            g.setFont(juce::FontOptions{11.5f,key%12?juce::Font::plain:juce::Font::bold});
            g.drawText(juce::MidiMessage::getMidiNoteName(key, true, true, 4),
                       19, line.getY(), 33, line.getHeight(), left);
        }
        g.setFont(juce::FontOptions{12.5f,juce::Font::bold});
        for (int i = 0; i <= beats_*4; ++i) {
            const auto x = atX(first_ + step * i);
            g.setColour(i % 4 ? juce::Colour{0xff313c46} : juce::Colour{0xff536575});
            g.drawVerticalLine(x, float(grid_.getY()), float(grid_.getBottom()));
            if (i % 4 == 0 && i < beats_*4) {
                g.setColour(ink);
                g.drawText("Q" + juce::String(int(first_ / quarter + i / 4 + 1)),
                           x + 3, grid_.getY() - 24, 88, 23, left);
            }
        }
        for (std::size_t i = 0; i < notes_.size(); ++i) {
            const auto n = drag_ ? dragged(i) : notes_[i];
            const auto note = bounds(n);
            if (note.isEmpty()) continue;
            g.setColour(marked_.test(i) ? juce::Colour{0xfff9c169} :
                accent.withAlpha(0.35f + n.velocity * (0.65f / 127)));
            g.fillRoundedRectangle(note.toFloat(), 2.0f);
            if(note.getWidth()>41 && note.getHeight()>11) {
                g.setColour(juce::Colour{0xff10171a});
                g.setFont(11.f);
                g.drawText(juce::MidiMessage::getMidiNoteName(n.key,true,true,4),note.reduced(5,0),left);
            }
            g.setColour(juce::Colours::black.withAlpha(0.5f));
            g.fillRect(note.withTrimmedLeft(std::max(0, note.getWidth() - 4)));
        }
        if (cursor_ >= first_ && cursor_ < first_ + page()) {
            g.setColour(juce::Colour{0xfff57780});
            g.drawVerticalLine(atX(cursor_), float(grid_.getY()), float(grid_.getBottom()));
        }
    }

    void mouseDown(const juce::MouseEvent& e) override {
        if (busy()) return;
        drag_.reset();
        reduceSelection_=false;
        if (!grid_.contains(e.getPosition())) return;
        grabKeyboardFocus();
        for (auto i = notes_.size(); i > 0; --i) {
            auto r = bounds(notes_[i - 1]);
            if (r.contains(e.getPosition())) {
                const auto hit=i-1;
                if(e.mods.isCommandDown() || e.mods.isShiftDown()) {
                    marked_.flip(hit);
                    if(marked_.test(hit)) select(hit,true);
                    else {
                        std::size_t other=none;
                        for(std::size_t j=0;j<notes_.size();++j) if(marked_.test(j)){other=j;break;}
                        select(other,true);
                    }
                    resize_=false;
                    return;
                }
                reduceSelection_=marked_.test(hit) && marked_.count()>1;
                select(hit,marked_.test(hit));
                resize_ = e.x >= r.getRight() - std::min(7, r.getWidth() / 2);
                return;
            }
        }
        if(e.mods.isCommandDown() || e.mods.isShiftDown()) {select(none); return;}
        const auto start = first_ + (e.x - grid_.getX()) * beats_*4 / grid_.getWidth() * step;
        auto next = notes_;
        next.push_back({start, start + Tick(length_.getValue()), atKey(e.y),
                        int(velocity_.getValue()), int(channel_.getValue())});
        resize_ = false;
        apply(std::move(next), notes_.size());
    }

    void mouseDrag(const juce::MouseEvent& e) override {
        if (busy() || selected_ >= notes_.size() || e.mods.isCommandDown() || e.mods.isShiftDown() ||
            !e.mouseWasDraggedSinceMouseDown()) return;
        auto n = notes_[selected_];
        const Tick delta = std::llround(e.getDistanceFromDragStartX() * (4.0*beats_) / grid_.getWidth()) * step;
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
        if(busy() || selected_>=notes_.size()) return;
        if (!drag_) {
            if(reduceSelection_) select(selected_);
            return;
        }
        auto next = notes_;
        for(std::size_t i=0;i<next.size();++i) if(marked_.test(i)) next[i]=dragged(i);
        drag_.reset();
        apply(std::move(next), selected_,true);
    }

    bool keyPressed(const juce::KeyPress& k) override {
        if (dynamic_cast<juce::TextEditor*>(juce::Component::getCurrentlyFocusedComponent())) return false;
        if(!busy() && k.getModifiers().isCommandDown()) {
            if (k.isKeyCode('A') && !notes_.empty()) {
                for(std::size_t i=0;i<notes_.size();++i) marked_.set(i);
                select(0,true);
                return true;
            }
            if(k.isKeyCode('Z')) {
                auto& b=k.getModifiers().isShiftDown()?redo_:undo_;
                if (b.isEnabled()) b.triggerClick();
                return true;
            }
        }
        if (k == juce::KeyPress::spaceKey && !confirming()) {
            if (input_ || instrument_ || output_) stop();
            else if (preview_.isEnabled()) preview_.triggerClick();
            return true;
        }
        if (busy()) return false;
        if (k == juce::KeyPress::deleteKey || k == juce::KeyPress::backspaceKey) {
            remove_.triggerClick();
            return true;
        }
        return false;
    }

private:
    static constexpr std::size_t none = std::size_t(-1);
    bool busy() const { return input_ || output_ || instrument_ || confirming(); }
    void status(juce::String text) { message_ = std::move(text); repaint(); }
    template<typename Action> void protect(Action action) {
        try { action(); }
        catch (const std::exception& e) { status(juce::String("MIDI error: ") + e.what()); }
    }
    Tick page() const noexcept { return quarter*beats_; }
    void zoom(bool in) {
        const auto anchor=selected_<notes_.size()?notes_[selected_].start:first_;
        beats_=std::clamp(in ? beats_/2 : beats_*2,2,16);
        first_=anchor/page()*page();
        update();
    }
    midi::Note dragged(std::size_t i) const {
        auto n=notes_[i];
        if(!drag_ || !marked_.test(i) || selected_>=notes_.size()) return n;
        const auto& base=notes_[selected_];
        if(resize_) n.end=std::max(n.start+step,n.end+drag_->end-base.end);
        else {
            const auto shift=drag_->start-base.start;
            n.start+=shift;
            n.end+=shift;
            n.key+=drag_->key-base.key;
        }
        return n;
    }
    int atX(Tick t) const {
        return grid_.getX() + int((t - first_) * grid_.getWidth() / page());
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
        if (n.key < low_ || n.key >= low_ + rows || n.end <= first_ || n.start >= first_ + page())
            return {};
        const auto left = atX(std::max(n.start, first_));
        return lane(n.key).withLeft(left).withRight(std::min(grid_.getRight(),
            std::max(left + 3, atX(n.end)))).reduced(0, 1);
    }
    void scroll(int keys, Tick ticks) {
        low_ = std::clamp(low_ + keys, 0, 128 - rows);
        first_ = std::clamp(first_ + ticks, Tick{}, midi::lastTick / page() * page());
        repaint();
    }
    void reveal() {
        if (notes_.empty()) return;
        const auto& n = notes_[selected_ < notes_.size() ? selected_ : 0];
        first_ = n.start / page() * page();
        low_ = std::clamp(n.key - rows / 2, 0, 128 - rows);
        repaint();
    }
    void update() {
        for (juce::Component* c : getChildren()) c->setEnabled(!busy());
        stop_.setEnabled(input_ || output_ || instrument_);
        stopProject_.setEnabled(!confirming());
        panic_.setEnabled(!confirming());
        commit_.setButtonText(track_.isValid() ? "Apply MIDI" : "Create MIDI");
        clear_.setEnabled(!busy() && track_.isValid());
        nativeUI_.setEnabled(!busy() && hasHeritage());
        sine_.setEnabled(!busy() && settings_.sound == live::Sound::heritage);
        lab_.setEnabled(!busy() && labAvailable());
        lab_.setToggleState(hasHeritage(), juce::dontSendNotification);
        zoomIn_.setEnabled(!busy() && beats_>2);
        zoomOut_.setEnabled(!busy() && beats_<16);
        const auto prefix=marked_.any()?"Sel. ":"All ";
        up_.setButtonText(juce::String(prefix)+"+1");
        down_.setButtonText(juce::String(prefix)+"-1");
        quantize_.setButtonText(marked_.any()?"Snap selected 1/16":"Snap all 1/16");
        preview_.setEnabled(!busy() && !notes_.empty());
        preview_.setToggleState(instrument_ && !input_,juce::dontSendNotification);
        keys_.setToggleState(input_ && capture_.keyboardOnly,juce::dontSendNotification);
        record_.setToggleState(input_ && !capture_.keyboardOnly,juce::dontSendNotification);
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
    void select(std::size_t index,bool preserve=false) {
        if(!preserve) marked_.reset();
        if(index<notes_.size()) marked_.set(index);
        selected_ = index;
        if (index < notes_.size()) {
            const auto n = notes_[index];
            velocity_.setValue(n.velocity, juce::dontSendNotification);
            length_.setValue(double(n.end - n.start), juce::dontSendNotification);
            channel_.setValue(n.channel, juce::dontSendNotification);
        }
        update();
    }
    struct Take { midi::Notes notes; midi::Controls controls; };
    using History = std::deque<Take>;
    void apply(midi::Notes next, std::size_t index, bool preserve=false,
               std::optional<midi::Controls> controls = {}) {
        if (auto error = midi::validate(next); !error.empty()) {
            select(selected_,true);
            return status(error);
        }
        if (next != notes_ || (controls && *controls != controls_)) {
            undoStack_.push_back({std::move(notes_), controls_});
            if (controls) controls_ = std::move(*controls);
            if (undoStack_.size() > 16) undoStack_.pop_front();
            redoStack_.clear();
            notes_ = std::move(next);
            status("Draft changed. Apply MIDI to update the project.");
        }
        select(index,preserve);
    }
    void recall(History& from, History& to) {
        if (from.empty()) return;
        to.push_back({std::move(notes_), std::move(controls_)});
        notes_ = std::move(from.back().notes);
        controls_ = std::move(from.back().controls);
        from.pop_back();
        select(none);
        reveal();
    }
    void transform(int shift, Tick snap) {
        auto next = notes_;
        if(marked_.any()) {
            midi::Notes part;
            for(std::size_t i=0;i<next.size();++i) if(marked_.test(i)) part.push_back(next[i]);
            if (auto error=midi::edit(part,shift,snap);!error.empty()) return status(error);
            std::size_t j=0;
            for(std::size_t i=0;i<next.size();++i) if(marked_.test(i)) next[i]=part[j++];
        } else if (auto error=midi::edit(next,shift,snap);!error.empty()) return status(error);
        apply(std::move(next), selected_,true);
        reveal();
    }

    void setupRegion() {
        for (auto* b : {&commit_, &playProject_, &stopProject_, &panic_, &lab_, &nativeUI_, &sine_, &clear_})
            addAndMakeVisible(*b);
        addAndMakeVisible(mute_);
        addAndMakeVisible(gridSize_);
        addAndMakeVisible(inputChannel_);
        commit_.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff166452});
        panic_.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff8a303f});
        commit_.setTooltip("Store source notes, controls and playback settings on an instrument track");
        panic_.setTooltip("Release the instrument, pedal and external keys owned by this editor");
        clear_.setTooltip("Remove this region from the project. Its track and draft remain.");
        lab_.setTooltip("Load only the verified LAB-S1 Heritage 0.1.3 VST3. Worker delay 2048 samples.");
        nativeUI_.setTooltip("Open the original Heritage editor. Apply MIDI captures its state.");
        gridSize_.addItem("Q off", 1);
        for (int d : {4, 8, 16, 32, 64}) gridSize_.addItem("Q 1/" + juce::String(d), int(4*quarter/d) + 1);
        gridSize_.setTooltip("Playback quantisation preserves original notes");
        inputChannel_.addItem("In • All", 1);
        for (int i = 1; i <= 16; ++i) inputChannel_.addItem("In • " + juce::String(i), i + 1);
        auto slider = [&](juce::Slider& s, int low, int high, const char* tip) {
            addAndMakeVisible(s);
            s.setScrollWheelEnabled(false);
            s.setSliderStyle(juce::Slider::IncDecButtons);
            s.setTextBoxStyle(juce::Slider::TextBoxLeft, false, 57, 24);
            s.setRange(low, high, 1);
            s.setTooltip(tip);
            s.onValueChange = [this]{ repaint(); };
        };
        slider(transpose_, -127, 127, "Transpose playback in semitones");
        slider(velShift_, -126, 126, "Velocity offset");
        slider(gate_, 1, 400, "Gate as a percentage of the original duration");
        slider(strength_, 0, 100, "Quantisation strength");
        slider(swing_, 0, 75, "Swing as a percentage of one grid interval");
        slider(delay_, -int(live::lastTick), int(live::lastTick), "Shift the region in project ticks");
        commit_.onClick = [this]{protect([this]{commitRegion();});};
        sine_.onClick = [this]{confirm("Replace Heritage with the built-in sine instrument?",
            "Use sine", [this]{commitRegion(false, true);});};
        lab_.onClick = [this]{confirm("Load verified LAB-S1 0.1.3 and apply this draft? Live delay 2048 samples.",
            "Load LAB-S1", [this]{commitRegion(true);});};
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
        nativeUI_.onClick = [this]{
            protect([this]{if (auto* h = heritage()) {
                h->show();
                guiTouched_ = true;
                status("Use Apply MIDI to store the current Heritage state with this region.");
            }});
        };
#endif
        playProject_.onClick = [this] {
            auto result = dispatcher_.dispatch(commands::Play{});
            status(result.status == commands::CommandStatus::accepted
                ? "Project playback. Apply MIDI to hear changes." : juce::String(result.message));
        };
        stopProject_.onClick = [this] {
            if (input_ || instrument_ || output_) stop();
            if (app_.transport().playback != transport::PlaybackState::stopped) {
                auto result = dispatcher_.dispatch(commands::Stop{});
                if (result.status != commands::CommandStatus::accepted) status(result.message);
            }
        };
        panic_.onClick = [this] {
            if (input_ || instrument_ || output_) stop();
            if (port_) port_->panic();
            status("Panic sent. Held keys and sustain released.");
        };
        clear_.onClick = [this]{confirm("Remove MIDI from the selected project track?",
            "Remove MIDI", [this] {
                const auto result = dispatcher_.dispatch(commands::SetMidiRegion{track_, std::nullopt});
                if (result.status != commands::CommandStatus::accepted) return status(result.message);
                hideEditor();
                if (port_) port_->panic();
                if (auto* bus = app_.midiPreviewBus()) bus->connect(track_, 0, {});
                track_ = {};
                port_.reset();
                settings_.liveGrant = 0;
                guiTouched_ = false;
                update();
                if (owner_ && owner_->trackPrinted) owner_->trackPrinted();
                status("Region removed. The draft stays open.");
            });};
    }

    static constexpr bool labAvailable() {
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
        return true;
#else
        return false;
#endif
    }
    bool hasHeritage() const {
        auto* bus = app_.midiPreviewBus();
        return bus && bus->connected(track_, settings_.liveGrant);
    }
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
    MidiHeritage* heritage() const {
        auto* bus = app_.midiPreviewBus();
        return bus ? dynamic_cast<MidiHeritage*>(bus->connected(track_, settings_.liveGrant)) : nullptr;
    }
#endif
    void restoreRegion() {
        const auto silent = juce::dontSendNotification;
        inputChannel_.setSelectedId(settings_.inputChannel + 1, silent);
        const auto id = int(settings_.grid) + 1;
        if (gridSize_.indexOfItemId(id) < 0) gridSize_.addItem("Q " + juce::String(int(settings_.grid)) + " ticks", id);
        gridSize_.setSelectedId(id, silent);
        transpose_.setValue(settings_.transpose, silent);
        velShift_.setValue(settings_.velocity, silent);
        gate_.setValue(settings_.gate, silent);
        strength_.setValue(settings_.strength, silent);
        swing_.setValue(settings_.swing, silent);
        delay_.setValue(double(settings_.delay), silent);
        mute_.setToggleState(settings_.muted, silent);
        for (int i = 0; i < inList_.size(); ++i)
            if (inList_[i].identifier == juce::String(settings_.inputId))
                inputs_.setSelectedItemIndex(i, silent);
    }
    bool settingsChanged() const {
        return settings_.inputChannel != inputChannel_.getSelectedId()-1 ||
               settings_.transpose != int(transpose_.getValue()) ||
               settings_.velocity != int(velShift_.getValue()) ||
               settings_.gate != int(gate_.getValue()) ||
               settings_.grid != gridSize_.getSelectedId()-1 ||
               settings_.strength != int(strength_.getValue()) ||
               settings_.swing != int(swing_.getValue()) ||
               settings_.delay != Tick(delay_.getValue()) ||
               settings_.muted != mute_.getToggleState();
    }
    void commitRegion(bool loadLab=false, bool sine=false) {
        auto next = settings_;
        next.notes = notes_;
        next.controls = controls_;
        next.inputChannel = inputChannel_.getSelectedId()-1;
        next.transpose = int(transpose_.getValue());
        next.velocity = int(velShift_.getValue());
        next.gate = int(gate_.getValue());
        next.grid = gridSize_.getSelectedId()-1;
        next.strength = int(strength_.getValue());
        next.swing = int(swing_.getValue());
        next.delay = Tick(delay_.getValue());
        next.muted = mute_.getToggleState();
        if (const auto i = inputs_.getSelectedItemIndex(); i >= 0)
            next.inputId = inList_[i].identifier.toStdString();
        if (!next.valid()) return status("Check pitch, delay and overlaps after quantisation or gate.");
        auto* bus = app_.midiPreviewBus();
        std::unique_ptr<live::External> newDevice;
        if (sine) {
            next.sound = live::Sound::sine;
            next.state.clear();
            next.liveGrant = 0;
        }
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
        if (!sine) {
            if (auto* h = heritage()) {
                next.state = h->capture();
                // A historical state must never resolve to a different sounding
                // preset. Bind each changed chunk to a new approval generation.
                // Undo to a retired generation needs explicit reconnection.
                if (next.state != settings_.state) loadLab = true;
            }
            if (loadLab) {
                if (!bus) return status("MIDI runtime unavailable");
                const auto device = app_.deviceLatencyReadModel();
                if (!device.configurationAvailable) return status("Select an audio device before loading LAB-S1");
                auto plugin = std::make_unique<MidiHeritage>(device.sampleRateHz, next.state);
                static std::uint64_t grantId{};
                next.sound = live::Sound::heritage;
                next.liveGrant = ++grantId;
                next.state = plugin->capture();
                newDevice = std::move(plugin);
            }
        }
#else
        if (loadLab) return status("LAB-S1 is unavailable in this build");
#endif
        const auto result = dispatcher_.dispatch(commands::SetMidiRegion{track_, next});
        if (result.status != commands::CommandStatus::accepted) return status(result.message);
        if (!track_.isValid()) track_ = app_.project().tracks().back().id;
        hideEditor();
        guiTouched_ = false;
        if (bus) {
            port_ = bus->midiPort(track_);
            if (loadLab || sine) bus->connect(track_, next.liveGrant, std::move(newDevice));
        }
        next.notes.clear();
        next.controls.clear();
        settings_ = std::move(next);
        saved_ = notes_;
        savedControls_ = controls_;
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
        if (loadLab) { reportedFailure_ = false; misses_ = 0; }
#endif
        if (owner_ && owner_->trackPrinted) owner_->trackPrinted();
        update();
        status(hasHeritage() ? "LAB-S1 applied. Open UI edits the original instrument. Apply MIDI stores its state."
             : settings_.sound == live::Sound::heritage ? "Region stored. Authorise LAB-S1 to hear this instrument."
             : "MIDI applied to the project. Play project uses the track mixer and inserts.");
    }

    void load(const std::filesystem::path& path) {
        midi::Notes next;
        if (auto e = midi::load(path, next, &controls_); !e.empty()) return status(e);
        savedControls_ = controls_;
        notes_.swap(next);
        saved_ = notes_;
        undoStack_.clear();
        redoStack_.clear();
        select(0);
        reveal();
        status("Source notes and controllers loaded at project tempo. Apply MIDI to add the region.");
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
                    auto e = midi::exportSmf(path, safe->notes_, safe->app_.project().musicalTime(), safe->controls_);
                    if (e.empty()) {
                        safe->saved_ = safe->notes_;
                        safe->savedControls_ = safe->controls_;
                    }
                    safe->status(e.empty() ? "SMF 0 contains source notes, controls and tempo. Playback modifiers stay in the project." : e);
                });
            });
    }
    void freeze() {
        if (!controls_.empty() || settings_.sound == live::Sound::heritage)
            return status("Freeze supports plain sine notes only. Apply MIDI to retain the instrument and controls.");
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
        if (owner_ && owner_->trackPrinted) owner_->trackPrinted();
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
    void releaseInput() {
        if(input_) input_->stop();
        input_.reset();
        if (capture_.route) capture_.route->panic();
        capture_.route=nullptr;
        capture_.instrument=nullptr;
        capture_.keyboardOnly=false;
    }
    void releasePreview() {
        if (instrument_) {
            if(auto* bus=app_.midiPreviewBus()) bus->detach(*instrument_);
            instrument_.reset();
        }
    }

    bool beginPreview(bool live) {
        auto* bus=app_.midiPreviewBus();
        const auto device=app_.deviceLatencyReadModel();
        const auto hz=device.sampleRateHz;
        const auto capture=app_.recordingPhase();
        if(!bus || !device.configurationAvailable || !(hz>=8000 && hz<=384000) ||
           app_.loopbackLatencyReadModel().busy() || capture==audio::RecordingPhase::capturing ||
           capture==audio::RecordingPhase::prepared || capture==audio::RecordingPhase::finalizing) {
            status("Preview requires a ready audio output and no active capture or calibration.");
            return false;
        }
        std::vector<audio::MidiPreview::Note> schedule;
        if(!live) {
            if(notes_.empty()) return false;
            schedule.reserve(notes_.size());
            const auto frame=[&](Tick t) -> std::uint64_t {
                const auto time=app_.musicalTime().secondsAt({double(t)/quarter});
                if(!time || !(time.value.value>=0 && time.value.value<=43200))
                    throw std::invalid_argument("Note time exceeds preview range");
                return static_cast<std::uint64_t>(std::llround(time.value.value*hz));
            };
            for(const auto& n:notes_)
                schedule.push_back({frame(n.start),frame(n.end),{n.key,n.velocity,n.channel}});
        }
        auto p=std::make_unique<audio::MidiPreview>(hz,std::move(schedule));
        if(!bus->attach(*p)) {
            status("Another instrument preview is active.");
            return false;
        }
        instrument_=std::move(p);
        lastPosition_=0;
        latestCallback_=Clock::now();
        return true;
    }

    void preview() {
        if(busy()) return;
        if(app_.transport().playback!=transport::PlaybackState::stopped)
            return status("Stop project playback before auditioning this draft");
        if(!beginPreview(false)) return;
        cursor_=0;
        first_=0;
        update();
        startTimerHz(30);
        status("Sine preview from beat 1. Listening only. Stop or Space releases notes.");
    }

    void record(bool keyboardOnly=false) {
        if (busy()) return;
        if (!keyboardOnly && (notes_ != saved_ || controls_ != savedControls_ || guiTouched_)) return status("Save, freeze or undo the draft first. Recording starts a separate take.");
        const auto i = inputs_.getSelectedItemIndex();
        if (i < 0) return status("Select a MIDI input");
        const bool playing = app_.transport().playback == transport::PlaybackState::playing;
        if ((!keyboardOnly && (app_.loopEnabled() || playing)) ||
            app_.transport().playback == transport::PlaybackState::paused)
            return status("Stop and disable looping before MIDI capture");
        const bool start = !keyboardOnly && (app_.project().duration().value > 0 || app_.metronomeEnabled());
        const bool listen = keyboardOnly || monitor_.getToggleState();
        const bool route = listen && port_ && (playing || start);
        if (listen && settings_.sound == live::Sound::heritage && (!route || !hasHeritage()))
            return status("Load LAB-S1 and start project playback to monitor the Heritage keyboard.");
        if (route && settings_.muted) return status("Unmute this MIDI region before monitoring.");
        auto input = juce::MidiInput::openDevice(inList_[i].identifier, &capture_);
        if (!input) return status("Cannot open MIDI input");
        if(listen && !route && !beginPreview(true)) return;
        capture_.channel = inputChannel_.getSelectedId()-1;
        capture_.count.store(0);
        capture_.changed.store(0);
        capture_.overflow.store(false);
        capture_.startSeconds = double(app_.transport().position.value) / app_.project().sampleRate().hertz();
        capture_.origin = Clock::now();
        if (start) {
            const auto result = dispatcher_.dispatch(commands::Play{});
            if (result.status != commands::CommandStatus::accepted) {
                releasePreview();
                return status(result.message);
            }
            transportStarted_ = true;
        }
        capture_.route = route ? port_.get() : nullptr;
        capture_.instrument=instrument_.get();
        capture_.keyboardOnly=keyboardOnly;
        input_ = std::move(input);
        input_->start();
        update();
        startTimerHz(30);
        if(keyboardOnly) return status(route ? "Keyboard to project track. Stop or Panic releases notes."
                                              : "Sine keyboard monitor. Stop or Space releases notes.");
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
        if (!input_ && !output_ && !instrument_) {
            const auto position = app_.transport();
            const auto tick = app_.musicalTime().absoluteTickAt(position.position);
            const auto cursor = tick && position.playback == transport::PlaybackState::playing
                ? tick.value.value : Tick{-1};
            if (cursor != cursor_) { cursor_ = cursor; repaint(); }
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
            if (auto* h = heritage(); h && !confirming()) {
                if (h->failed() && !reportedFailure_) {
                    reportedFailure_ = true;
                    status("Heritage stopped. Check audio format and reload LAB-S1.");
                } else if (h->misses() > misses_) {
                    misses_ = h->misses();
                    status("Heritage worker missed audio deadlines. Check device buffer or CPU load.");
                }
            }
#endif
            return;
        }
        if (capture_.route && app_.transport().playback != transport::PlaybackState::playing)
            return stop();
        if (instrument_) {
            const auto pos=instrument_->positionSeconds();
            if(lastPosition_!=pos) {latestCallback_=Clock::now();lastPosition_=pos;}
            const auto phase=instrument_->state();
            const auto* bus=app_.midiPreviewBus();
            if(!bus || !bus->attached(*instrument_) ||
                Clock::now()-latestCallback_ > std::chrono::seconds{2} ||
                phase!=audio::MidiPreview::State::playing || (input_ && capture_.overflow.load())) {
                const bool complete=phase==audio::MidiPreview::State::complete;
                stop();
                if (complete) status("Draft preview complete");
                else status("Preview stopped. Check audio output, MIDI event rate and 16-voice limit. Check any recorded notes.");
                return;
            }
            if(input_ && capture_.keyboardOnly) return;
        }
        const auto elapsed = output_ ? std::chrono::duration<double>(Clock::now() - origin_).count()
                                     : instrument_ && !input_ ? instrument_->positionSeconds() : capture_.position();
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
        first_ = cursor_ / page() * page();
        repaint();
    }

    juce::TextButton commit_{"Create MIDI"}, playProject_{"Play project"}, stopProject_{"Stop project"};
    juce::TextButton panic_{"Panic"}, lab_{"LAB-S1"}, nativeUI_{"Open UI"}, sine_{"Use sine"}, clear_{"Clear"};
    juce::ToggleButton mute_{"Mute"};
    juce::ComboBox gridSize_, inputChannel_;
    juce::Slider transpose_, velShift_, gate_, strength_, swing_, delay_;
    live::Region settings_;
    midi::Controls controls_, savedControls_;
    std::shared_ptr<live::Port> port_;
    tracks::TrackId track_;
    bool guiTouched_{};
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
    bool reportedFailure_{};
    std::uint64_t misses_{};
#endif

    MidiEditorWindow* owner_;
    commands::ICommandDispatcher& dispatcher_;
    application::DawApplication& app_;
    std::function<void()> confirmAction_;
    juce::TextButton cancel_{"Cancel"}, confirm_{"Confirm"};
    juce::TextButton open_{"Open MIDI / WAV"}, save_{"Export MIDI"}, freeze_{"Freeze to new track"};
    juce::TextButton undo_{"Undo"}, redo_{"Redo"}, remove_{"Delete"};
    juce::TextButton quantize_{"Quantize all 1/16"}, up_{"All +1"}, down_{"All -1"};
    juce::TextButton prev_{"Earlier"}, next_{"Later"}, higher_{"Oct +"}, lower_{"Oct -"};
    juce::TextButton record_{"Record MIDI"}, audition_{"Play MIDI out"}, stop_{"Stop"}, refresh_{"Rescan"};
    juce::TextButton preview_{"Play draft"},keys_{"Keys"};
    juce::ToggleButton monitor_{"Hear"};
    std::unique_ptr<audio::MidiPreview> instrument_;
    Clock::time_point latestCallback_;
    double lastPosition_{};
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
    std::bitset<midi::maxNotes> marked_;
    int low_{48},beats_{8};
    juce::TextButton zoomIn_{"H+"},zoomOut_{"H-"};
    bool resize_{}, transportStarted_{}, reduceSelection_{};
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
    editor_ = new Editor(this, dispatcher, app, selected);
    setContentOwned(editor_, false);
    if (juce::Desktop::getInstance().getDisplays().getPrimaryDisplay() != nullptr)
        centreWithSize(1010, 679);
    else
        setBounds(0, 0, 1010, 679); // no monitor in a headless component test
    enterModalState(true, nullptr, false);
}

juce::Image MidiEditorWindow::diagnosticView(commands::ICommandDispatcher& dispatcher,
                                              application::DawApplication& app) {
    auto panel = std::make_unique<Editor>(nullptr, dispatcher, app, std::nullopt);
    panel->setSize(1010,679);
    return panel->createComponentSnapshot(panel->getLocalBounds());
}

bool MidiEditorWindow::canModalEventBeSentToComponent(const juce::Component* c) {
    return (editor_ && editor_->ownsEditor(c)) || DialogWindow::canModalEventBeSentToComponent(c);
}
bool MidiEditorWindow::hasPendingEdits() const {
    return isVisible() && editor_->pending();
}
void MidiEditorWindow::closeButtonPressed() {
    if (editor_->confirming()) return;
    editor_->stop();
    auto close = [this] {
        if (!editor_->finish()) return;
        exitModalState(0);
        setVisible(false);
    };
    if (!hasPendingEdits()) return close();
    editor_->confirm("Discard draft edits? Apply MIDI to keep the region and instrument state.",
                     "Discard draft", std::move(close));
}
} // namespace vitadaw::platform::juce_adapter
