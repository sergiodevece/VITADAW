#pragma once

#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include "vitadaw/ui/timeline/TimelineModel.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <bitset>
#include <functional>

namespace vitadaw::platform::juce_adapter {

// Message-thread editor. A drag edits only a preview. The release submits
// one atomic history entry provided the session has not changed underneath.
class AutomationLane final : public juce::Component, public juce::SettableTooltipClient {
    using Frame = std::int64_t;
    using Point = mixer::AutomationPoint;
    using Lane = mixer::AutomationPoints;
    using Curve = mixer::TrackAutomation;
    using Selection = std::bitset<mixer::maximumPointsPerLane>;
public:
    enum class Placement { editor, arrange };
    AutomationLane(commands::ICommandDispatcher& dispatcher, const application::DawApplication& app,
                   Placement placement = Placement::editor)
        : dispatcher_(dispatcher), app_(app), inline_(placement == Placement::arrange) {
        setWantsKeyboardFocus(true);
        setTitle(inline_ ? "Arrange automation" : "Track automation");
        if (inline_) {
            setTooltip("Click to add. Shift-click points to select a group. Drag to move. Delete to remove.");
            return;
        }
        for (auto* b : {&volume_, &pan_, &read_, &remove_, &fit_}) addAndMakeVisible(*b);
        volume_.setTooltip("Edit track volume in dB");
        pan_.setTooltip("Edit track pan or stereo balance");
        read_.setTooltip("Read both curves or temporarily follow the static controls");
        remove_.setTooltip("Delete selected points. Shift-click to select more than one.");
        fit_.setTooltip("Fit project. Wheel to zoom, Shift-wheel to scroll.");
        volume_.onClick = [this] { choose(false); };
        pan_.onClick = [this] { choose(true); };
        read_.onClick = [this] {
            if (!editable() || dragging_ || !hasData()) return;
            readEnabled_ = !readEnabled_;
            commit();
        };
        remove_.onClick = [this] { removeSelected(); };
        fit_.onClick = [this] { if (!dragging_) fit(); };
        refresh({});
    }
    std::function<void(const commands::CommandResult&)> commandCompleted;
    std::function<void()> activated;

    // In Arrange the parent owns zoom, scroll and track choice. Both views
    // use exactly the same point gestures, preview, interpolation and commit.
    void setArrangeView(tracks::TrackId id, bool pan, const ui::timeline::CoordinateTransform& view) {
        const double left = view.visibleStartSeconds() * rate();
        const double span = getWidth() * rate() / view.pixelsPerSecond();
        if (dragging_ && (left != left_ || span != span_)) reload();
        left_ = left;
        span_ = std::max(1.0,span);
        refresh(id);
        if (isPan_ != pan) choose(pan);
        repaint();
    }

    void closeArrangeView() {
        track_ = {};
        dragging_ = false;
        selected_.reset();
    }

    void refresh(std::optional<tracks::TrackId> requested) {
        const auto* t = requested ? app_.project().findTrack(*requested) : nullptr;
        if (!inline_ && !t && !app_.project().tracks().empty()) t = &app_.project().tracks().front();
        const auto next = t ? t->id : tracks::TrackId{};
        const bool changed = next != track_ || revision_ != app_.timelineRevision();
        if (changed || (dragging_ && !canEdit())) {
            const bool newTrack = next != track_;
            track_ = next;
            reload();
            if (newTrack && !inline_) fit();
        }
        const auto frame = app_.transport().position.value;
        if (changed || frame != cursor_ || canEdit() != editingAllowed_) {
            cursor_ = frame;
            editingAllowed_ = canEdit();
            buttons();
            repaint();
        }
    }

    void resized() override {
        if (inline_) return;
        auto row = getLocalBounds().removeFromTop(36).reduced(10, 5);
        row.removeFromLeft(std::clamp(row.getWidth()/5, 65, 195));
        for (auto* b : {&volume_, &pan_, &read_, &remove_, &fit_}) {
            const auto width = b == &pan_ || b == &fit_ ? 52 : 75;
            b->setBounds(row.removeFromLeft(width).reduced(2, 0));
        }
    }

    void paint(juce::Graphics& g) override {
        const auto area = graph();
        const auto* t = app_.project().findTrack(track_);
        if (inline_) {
            g.fillAll(juce::Colour{0xb0000000});
            if (!t || area.isEmpty()) return;
        } else {
            g.fillAll(juce::Colour{0xff0d1310});
            g.setColour(juce::Colour{0xff101612});
            g.fillRect(0,0,getWidth(),36);
            g.setColour(juce::Colour{0xff39404c});
            g.fillRect(0,0,getWidth(),1);
            g.setColour(juce::Colour{0xffe6edf7});
            g.setFont(juce::Font{juce::FontOptions{14.f,juce::Font::bold}});
            g.drawText(t ? juce::String::fromUTF8(t->name.c_str()) : "No track",
                       12,0,std::max(0,volume_.getX()-20),36,juce::Justification::centredLeft);
            if (!t || area.isEmpty()) {
                g.drawText("Add a track to edit automation",area,juce::Justification::centred);
                return;
            }
        }
        const auto accent = !readEnabled_ ? juce::Colour{0xff8c9aaa}
            : (isPan_ ? juce::Colour{0xffb7a3ff} : juce::Colour{0xff65ff95});
        const auto& lane = active();
        const auto focus = firstSelected();
        juce::String hint = "Click to add   /   Shift-click to select   /   Wheel to zoom";
        if (!canEdit()) hint = app_.liveEditingSupported() ? "Editing locked during a take" : "Stop to edit";
        else if (focus < lane.size()) {
            hint = seconds(lane[focus].frame.value) + "     " + label(lane[focus].value);
            if (selected_.count() > 1)
                hint << "     " << static_cast<int>(selected_.count()) << " selected";
        }
        g.setFont(juce::Font{juce::FontOptions{12.5f}});
        if (inline_) {
            g.setColour(juce::Colour{0xd5080c0a});
            g.fillRect(0,0,getWidth(),17);
            g.setColour(accent);
            auto caption = juce::String(isPan_ ? "Pan" : "Volume");
            if (!readEnabled_) caption << " (Off)";
            if (canEdit() && focus >= lane.size()) hint = "Click to add  /  Shift-click to select";
            g.drawText(caption + "     " + hint,7,0,std::max(0,getWidth()-14),17,
                       juce::Justification::centredLeft);
        } else {
            g.setColour(juce::Colour{0xffafbfcd});
            g.drawText(hint,fit_.getRight()+8,0,std::max(0,getWidth()-fit_.getRight()-20),
                       36,juce::Justification::centredRight);
        }
        const auto line = [&](float v, const juce::String& text) {
            const auto y = yAt(v);
            g.setColour(juce::Colour{v == 0 ? 0xff455262 : 0xff29323f});
            g.drawHorizontalLine(juce::roundToInt(y),area.getX(),area.getRight());
            g.setColour(juce::Colour{0xffa4b3c3});
            g.drawText(text,2,juce::roundToInt(y)-8,41,16,juce::Justification::centredRight);
        };
        if (inline_) {
            g.setColour(juce::Colour{0x7786988a});
            g.drawHorizontalLine(juce::roundToInt(yAt(0)),area.getX(),area.getRight());
            g.drawText(isPan_ ? "C" : "0 dB",getWidth()-44,juce::roundToInt(yAt(0))-14,
                       38,14,juce::Justification::centredRight);
        } else if (isPan_) { line(1,"R"); line(0,"C"); line(-1,"L"); }
        else { line(12,"+12"); line(0,"0 dB"); line(-12,"-12"); line(-36,"-36"); line(-100,"Mute"); }
        const auto ticks = std::clamp(static_cast<int>(area.getWidth()/130),2,12);
        for (int i=0; !inline_ && i<=ticks; ++i) {
            const auto f = left_ + span_*i/ticks;
            const auto x = juce::roundToInt(xAt(f));
            g.setColour(juce::Colour{0xff29323f});
            g.drawVerticalLine(x,area.getY(),area.getBottom());
            g.setColour(juce::Colour{0xffa4b3c3});
            g.drawText(seconds(f),std::clamp(x-42,0,std::max(0,getWidth()-85)),getHeight()-21,
                       84,18,juce::Justification::centred);
        }
        // Draw the same coefficient law as the renderer, including legacy
        // ramps and normalization. Bypass keeps the editable curve visible.
        auto initial = mixer::prepare(t->mix);
        juce::Path path;
        for (int x=0; x<=static_cast<int>(area.getWidth()); ++x) {
            const auto frame = left_ + x*span_/area.getWidth();
            const auto value = preview_.apply(initial,frame);
            const auto v = isPan_ ? std::atan2(value.monoRight,value.monoLeft) *
                (4.f/std::numbers::pi_v<float>) - 1.f :
                std::max(-100.f,20.f*std::log10(std::max(value.linearGain,1.0e-5f)));
            if (x==0) path.startNewSubPath(area.getX(),yAt(v));
            else path.lineTo(area.getX()+x,yAt(v));
        }
        g.setColour(accent);
        g.strokePath(path,juce::PathStrokeType(2.f));
        if (!isPan_) {
            path.lineTo(area.getRight(),area.getBottom());
            path.lineTo(area.getX(),area.getBottom());
            path.closeSubPath();
            g.setColour(accent.withAlpha(.08f));
            g.fillPath(path);
        }
        for (std::size_t i=0; i<lane.size(); ++i) {
            const auto x = xAt(lane[i].frame.value);
            if (x < area.getX() || x > area.getRight()) continue;
            const auto y = yAt(lane[i].value);
            g.setColour(selected_[i] ? juce::Colours::white : accent);
            const auto r = selected_[i] ? 6.f : 4.5f;
            g.fillEllipse(x-r,y-r,2*r,2*r);
            g.setColour(juce::Colour{0xff14191f});
            g.fillEllipse(x-2.5f,y-2.5f,5.f,5.f);
        }
        const auto head = xAt(cursor_);
        if (head >= area.getX() && head <= area.getRight()) {
            g.setColour(juce::Colour{0xbbf6fbff});
            g.drawVerticalLine(juce::roundToInt(head),area.getY()-5,area.getBottom()+4);
        }
    }

    void mouseDown(const juce::MouseEvent& e) override {
        if (!editable() || !graph().expanded(6).contains(e.position)) return;
        grabKeyboardFocus();
        if (activated) activated();
        if (!editable()) return;
        auto& lane = active();
        auto i = hit(e.position);
        if (e.mods.isPopupMenu()) {
            if (i < lane.size()) {
                selected_.reset();
                selected_.set(i);
                removeSelected();
            }
            return;
        }
        if (!e.mods.isLeftButtonDown()) return;
        editingNew_ = (i == lane.size());
        if (editingNew_) {
            selected_.reset();
            if (lane.size() >= mixer::maximumPointsPerLane) {
                if (commandCompleted) commandCompleted({commands::CommandStatus::rejected, "Automation lane full"});
                return;
            }
            auto where = std::lower_bound(lane.begin(),lane.end(),frameAt(e.position.x),
                [](const Point& point,Frame pos){ return point.frame.value < pos; });
            i = static_cast<std::size_t>(where - lane.begin());
            if (where == lane.end() || where->frame.value != frameAt(e.position.x))
                lane.insert(where,Point{{frameAt(e.position.x)},valueAt(e.position.y)});
            else where->value = valueAt(e.position.y);
            selected_.set(i);
        } else if (e.mods.isShiftDown()) {
            selected_.flip(i);
            if (!selected_[i]) { buttons(); repaint(); return; }
        } else if (!selected_[i]) {
            selected_.reset();
            selected_.set(i);
        }
        dragging_ = true;
        down_ = e.position;
        original_ = lane;
        rebuildPreview();
        buttons();
        repaint();
    }

    void mouseDrag(const juce::MouseEvent& e) override {
        if (!dragging_) return;
        if (!editable()) { reload(); return; }
        auto& lane = active();
        const auto dt = frameAt(e.position.x) - frameAt(down_.x);
        Frame lo = -limit_, hi = limit_;
        for (std::size_t i=0; i<lane.size(); ++i) {
            if (!selected_[i]) continue;
            const auto frame = original_[i].frame.value;
            if (i==0 || !selected_[i-1])
                lo = std::max(lo,(i==0 ? 0 : original_[i-1].frame.value+1) - frame);
            if (i+1==lane.size() || !selected_[i+1])
                hi = std::min(hi,(i+1==lane.size() ? limit_ : original_[i+1].frame.value-1) - frame);
        }
        const auto delta = std::clamp(dt,lo,hi);
        for (std::size_t i=0; i<lane.size(); ++i) {
            if (!selected_[i]) continue;
            lane[i].frame.value = original_[i].frame.value + delta;
            lane[i].value = e.position.y == down_.y ? original_[i].value :
                valueAt(yAt(original_[i].value) + e.position.y - down_.y);
        }
        rebuildPreview();
        repaint();
    }

    void mouseUp(const juce::MouseEvent&) override {
        if (!dragging_) return;
        dragging_ = false;
        if (!editingNew_ && original_ == active()) { buttons(); return; }
        commit();
    }

    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override {
        if (dragging_) return;
        if (inline_) {
            juce::Component::mouseWheelMove(e,wheel);
            return;
        }
        if (!graph().contains(e.position)) return;
        if (e.mods.isShiftDown() || std::abs(wheel.deltaX)>std::abs(wheel.deltaY)) {
            const auto delta = e.mods.isShiftDown() ? wheel.deltaY : wheel.deltaX;
            left_ = std::clamp(left_-delta*span_,0.0,limit_-span_);
        } else {
            const auto anchor = (e.position.x-graph().getX())/graph().getWidth();
            const auto old = span_;
            span_ = std::clamp(span_*std::exp(-2.0*wheel.deltaY),std::min(128.0,double(limit_)),double(limit_));
            left_ = std::clamp(left_+anchor*(old-span_),0.0,limit_-span_);
        }
        repaint();
    }

    bool keyPressed(const juce::KeyPress& k) override {
        if (k == juce::KeyPress::escapeKey) { reload(); return true; }
        if (dragging_) return false;
        if (k == juce::KeyPress::deleteKey || k == juce::KeyPress::backspaceKey) {
            removeSelected();
            return true;
        }
        if (k.getModifiers().isCommandDown() && juce::CharacterFunctions::toLowerCase(k.getTextCharacter()) == 'a') {
            selected_.reset();
            for (std::size_t i=0; i<active().size(); ++i) selected_.set(i);
            buttons();
            repaint();
            return true;
        }
        return false;
    }

private:
    bool canEdit() const {
        return ui::timeline::canEditTimeline(app_.transport().playback, app_.recordingPhase(),
                                              app_.liveEditingSupported());
    }
    bool editable() const {
        return track_.isValid() && canEdit() && revision_ == app_.timelineRevision();
    }
    bool hasData() const { return !gainPoints_.empty() || !panPoints_.empty(); }
    Lane& active() { return isPan_ ? panPoints_ : gainPoints_; }
    const Lane& active() const { return isPan_ ? panPoints_ : gainPoints_; }
    std::size_t firstSelected() const {
        for (std::size_t i=0; i<active().size(); ++i) if (selected_[i]) return i;
        return active().size();
    }
    void choose(bool pan) {
        if (dragging_) reload();
        isPan_ = pan;
        selected_.reset();
        buttons();
        repaint();
    }
    void buttons() {
        if (inline_) return;
        volume_.setToggleState(!isPan_,juce::dontSendNotification);
        pan_.setToggleState(isPan_,juce::dontSendNotification);
        read_.setToggleState(readEnabled_ && hasData(),juce::dontSendNotification);
        read_.setButtonText(readEnabled_ || !hasData() ? "Read" : "Off");
        read_.setEnabled(editable() && hasData() && !dragging_);
        remove_.setEnabled(editable() && selected_.any() && !dragging_);
    }
    void removeSelected() {
        if (dragging_ || !editable() || !selected_.any()) return;
        auto& lane = active();
        for (std::size_t i=lane.size(); i-- > 0;)
            if (selected_[i]) lane.erase(lane.begin()+static_cast<std::ptrdiff_t>(i));
        selected_.reset();
        commit();
    }
    void rebuildPreview() {
        if (hasData()) preview_.prepare(Curve::curves(gainPoints_,panPoints_));
        else {
            preview_.gainNodes.clear();
            preview_.panNodes.clear();
        }
    }
    void reload() {
        revision_ = app_.timelineRevision();
        dragging_ = false;
        selected_.reset();
        gainPoints_.clear();
        panPoints_.clear();
        readEnabled_ = true;
        const auto* t = app_.project().findTrack(track_);
        if (t && t->automation) {
            const auto& a = *t->automation;
            readEnabled_ = a.enabled;
            if (a.hasPoints()) {
                gainPoints_ = a.gainPoints;
                panPoints_ = a.panPoints;
            } else {
                gainPoints_.push_back({a.end,a.gain.value});
                panPoints_.push_back({a.end,a.pan.value});
            }
        }
        const bool fitPreviously = span_ == limit_;
        limit_ = std::max<Frame>(1,app_.project().duration().value);
        if (limit_<=1) limit_ = std::max<Frame>(1,static_cast<Frame>(rate()*10.0));
        if (t && t->automation) limit_ = std::max(limit_,t->automation->end.value);
        if (inline_) limit_ = timeline::maximumSupportedProjectFrame().value;
        else if (fitPreviously || left_ + span_ > limit_) fit();
        rebuildPreview();
        buttons();
        repaint();
    }
    void commit() {
        if (!editable()) { reload(); return; }
        const auto selection = selected_;
        commands::SetTrackAutomation edit{track_,{},{},!hasData()};
        if (hasData()) edit.envelope = Curve::curves(gainPoints_,panPoints_,readEnabled_);
        const auto result = dispatcher_.dispatch(edit);
        reload();
        if (result.status == commands::CommandStatus::accepted) {
            selected_ = selection;
            buttons();
        }
        if (commandCompleted) commandCompleted(result);
    }
    void fit() {
        left_=0;
        span_=static_cast<double>(limit_);
        repaint();
    }
    double rate() const { return std::max(1.0,app_.project().sampleRate().hertz()); }
    juce::String seconds(double frame) const {
        return juce::String(frame/rate(),span_/rate() < 1 ? 4 : 2) + " s";
    }
    juce::String label(float v) const {
        if (!isPan_) return v<=-100 ? "Mute" : juce::String(v,1) + " dB";
        if (std::abs(v)<0.005f) return "Centre";
        return juce::String(v<0 ? "L " : "R ") + juce::String(juce::roundToInt(std::abs(v)*100));
    }
    juce::Rectangle<float> graph() const {
        if (inline_) return {0.f,23.f,float(std::max(1,getWidth())),float(std::max(1,getHeight()-31))};
        return {53.f,48.f,static_cast<float>(std::max(1,getWidth()-79)),
                static_cast<float>(std::max(1,getHeight()-78))};
    }
    float xAt(double frame) const {
        return graph().getX()+static_cast<float>((frame-left_)/span_)*graph().getWidth();
    }
    Frame frameAt(float x) const {
        const auto unit = std::clamp(double(x-graph().getX())/graph().getWidth(),0.0,1.0);
        return std::clamp<Frame>(std::llround(left_+unit*span_),0,limit_);
    }
    // A piecewise scale gives useful space to ordinary fader movements.
    float yAt(float value) const {
        float f;
        if (isPan_) f = (1.f-value)*.5f;
        else if (value >= -12.f) f = (12.f-value)/48.f;
        else if (value >= -36.f) f = .5f + (-12.f-value)/96.f;
        else f = .75f + (-36.f-value)/256.f;
        return graph().getY()+f*graph().getHeight();
    }
    float valueAt(float y) const {
        const auto f = std::clamp((y-graph().getY())/graph().getHeight(),0.f,1.f);
        if (isPan_) return std::round((1.f-2.f*f)*100.f)/100.f;
        const auto db = f<=.5f ? 12.f-48.f*f : (f<=.75f ? -12.f-96.f*(f-.5f) : -36.f-256.f*(f-.75f));
        return std::round(db*10.f)/10.f;
    }
    std::size_t hit(juce::Point<float> pt) const {
        const auto& lane = active();
        std::size_t index = lane.size();
        float best = 8.f;
        for (std::size_t i=0; i<lane.size(); ++i) {
            const juce::Point<float> p{xAt(lane[i].frame.value),yAt(lane[i].value)};
            const auto d = p.getDistanceFrom(pt);
            if (d < best) { best=d; index=i; }
        }
        return index;
    }

    commands::ICommandDispatcher& dispatcher_;
    const application::DawApplication& app_;
    const bool inline_;
    juce::TextButton volume_{"Volume"},pan_{"Pan"},read_{"Read"},remove_{"Delete"},fit_{"Fit"};
    tracks::TrackId track_{};
    std::uint64_t revision_{};
    Frame cursor_{}, limit_{1};
    double left_{}, span_{1};
    bool editingAllowed_{}, isPan_{}, readEnabled_{true}, dragging_{}, editingNew_{};
    juce::Point<float> down_{};
    Selection selected_;
    Lane gainPoints_, panPoints_, original_;
    mixer::PreparedTrackAutomation preview_;
};
} // namespace vitadaw::platform::juce_adapter
