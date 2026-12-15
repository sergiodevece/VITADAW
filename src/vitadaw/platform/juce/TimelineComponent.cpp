#include "vitadaw/platform/juce/TimelineComponent.h"

#include "vitadaw/platform/juce/StudioTrackColour.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace vitadaw::platform::juce_adapter {
using ui::timeline::GestureKind;
using ui::timeline::TimelineEdit;

TimelineComponent::TimelineComponent(commands::ICommandDispatcher& dispatcher,
                                     const application::DawApplication& application)
    : dispatcher_(dispatcher), application_(application),
      snapshot_(application.timelineSnapshot()), midiLanes_(snapshot_.tracks.size()),
      transform_(snapshot_.projectSampleRate) {
    waveformRevision_ = application_.waveformCache().revision();
    transport_.synchronise(snapshot_.playback,
                           snapshot_.transportPosition,
                           snapshot_.contentDuration);
    setWantsKeyboardFocus(true);
    setMouseClickGrabsKeyboardFocus(true);
    addChildComponent(curveViewport_);
    curveViewport_.setInterceptsMouseClicks(false,true);
    curveViewport_.addAndMakeVisible(curve_);
    curve_.activated = [this] {
        interaction_.selectTrack(curveTrack_);
        notifySelection();
    };
    curve_.commandCompleted = [this](const commands::CommandResult& result) {
        refreshModel();
        if (commandCompleted) commandCompleted(result);
    };
    addChildComponent(rename_);
    rename_.setTitle("Track name");
    rename_.setInputRestrictions(4096);
    rename_.onReturnKey = [this] { endRename(true); };
    rename_.onEscapeKey = [this] { endRename(false); };
    rename_.onFocusLost = [this] { endRename(true); };
    addAndMakeVisible(fit_);
    fit_.onClick = [this] { fitSession(); };
    fit_.setTooltip("Fit session horizontally  (F)");
    zoomOut_.setTooltip("Zoom out  (-)");
    zoomIn_.setTooltip("Zoom in  (+)");
    shorter_.setTooltip("Decrease track height");
    taller_.setTooltip("Increase track height");
    split_.setTooltip("Split selected region at playhead  (S)");
    duplicate_.setTooltip("Duplicate selected regions  (Cmd + D)");
    delete_.setTooltip("Remove selected regions from the arrangement  (Delete)");
    gain_.setTooltip("Region fades, gain or crossfade between two regions");
    setLoopFromSelection_.setTooltip("Set cycle range from ruler selection");
    snap_.setTooltip("Snap to region edges, beat grid and playhead");
    markers_.setTooltip("Jump to or remove a marker");
    markerName_.setTooltip("Enter a name and press Return to mark the playhead");
    addMarker_.setTooltip("Add marker at playhead");
    for (auto* bar : {&horizontal_, &vertical_}) {
        addAndMakeVisible(*bar);
        bar->addListener(this);
    }
    zoomOut_.onClick = [this] { setZoom(transform_.pixelsPerSecond() / 1.5,
                                       viewportBounds().getWidth() * 0.5); };
    zoomIn_.onClick = [this] { setZoom(transform_.pixelsPerSecond() * 1.5,
                                      viewportBounds().getWidth() * 0.5); };
    const auto height = [this](int dy) {
        const auto old = laneHeight;
        laneHeight = std::clamp(laneHeight + dy, 70, 258);
        verticalOffset_ *= static_cast<double>(laneHeight) / old;
        updateScrollBars();
        repaint();
    };
    shorter_.onClick = [height] { height(-16); };
    taller_.onClick = [height] { height(16); };
    shorter_.setTitle("Decrease track height");
    taller_.setTitle("Increase track height");
    addAndMakeVisible(shorter_);
    addAndMakeVisible(taller_);
    addAndMakeVisible(markers_);
    addAndMakeVisible(markerName_);
    addAndMakeVisible(addMarker_);
    markerName_.setInputRestrictions(32);
    markerName_.setTitle("Marker name");
    markerName_.setTextToShowWhenEmpty("Marker name", juce::Colour{0xffb7c8d6});
    markerName_.onReturnKey = [this] { addMarker(); };
    addMarker_.setTitle("Add marker at playhead");
    addMarker_.onClick = [this] { addMarker(); };
    markers_.onClick = [this] { showMarkers(); };
    addAndMakeVisible(gain_);
    gain_.onClick = [this] {
        using Edit = commands::EditRegionGain;
        using Mode = Edit::Mode;
        const auto ids = interaction_.selections();
        juce::PopupMenu menu;
        const auto revision = application_.timelineRevision();
        auto add = [&](const juce::String& name, Mode mode, double ms=0, float start=1, float end=1) {
            Edit edit{{ids.begin(),ids.end()}, mode, ms * snapshot_.projectSampleRate.hertz() / 1000, start, end};
            juce::Component::SafePointer<TimelineComponent> safe{this};
            menu.addItem(name,[safe,edit,revision] {
                if (safe && safe->application_.timelineRevision()==revision) safe->dispatchEdit(edit);
            });
        };
        if (ids.size()==2) add("Crossfade overlap", Mode::crossfade);
        else if (ids.size()==1) {
            for (int ms : {5, 20, 100, 500, 2000}) {
                add("Fade in  /  " + juce::String(ms) + " ms", Mode::fadeIn, ms);
                add("Fade out  /  " + juce::String(ms) + " ms", Mode::fadeOut, ms);
            }
            menu.addSeparator();
            add("Gain  /  -6 dB", Mode::ramp,0,0.501187F,0.501187F);
            add("Ramp  /  -12 dB to unity", Mode::ramp,0,0.251189F,1);
            add("Ramp  /  unity to -12 dB", Mode::ramp,0,1,0.251189F);
            add("Reset region gain and fades", Mode::reset);
        } else menu.addItem(1,"Select one region or two overlapping regions",false);
        menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(gain_));
    };
    split_.onClick = [this] { dispatchEdit(interaction_.splitCommand(snapshot_, transport_.position), TimelineEdit::region); };
    duplicate_.onClick = [this] { dispatchEdit(interaction_.duplicateCommand(snapshot_), TimelineEdit::region); };
    delete_.onClick = [this] { dispatchEdit(interaction_.deleteCommand(), TimelineEdit::region); };
    snap_.setClickingTogglesState(true);
    snap_.setToggleState(false, juce::dontSendNotification);
    snap_.onClick = [this] {
        interaction_.setSnapEnabled(snap_.getToggleState());
        repaint();
    };
    setLoopFromSelection_.onClick = [this] {
        const auto command = interaction_.setLoopFromTimeSelectionCommand(
            application_.musicalTime());
        if (command) {
            dispatch(command);
        } else if (commandCompleted) {
            commandCompleted({commands::CommandStatus::rejected,
                              "Time selection cannot define a valid loop",
                              commands::CommandError::validationFailed});
        }
    };
    for (juce::Button* button : std::array<juce::Button*, 7>{
             &zoomOut_, &zoomIn_, &split_, &duplicate_, &delete_, &snap_,
             &setLoopFromSelection_})
        addAndMakeVisible(*button);
    rulerMode_.addItem("Seconds", 1);
    rulerMode_.addItem("Frames", 2);
    rulerMode_.addItem("Bars / Beats", 3);
    rulerMode_.setSelectedId(3);
    rulerMode_.onChange = [this] { repaint(); }; // presentation only; never dirty
    addAndMakeVisible(rulerMode_);
    updateSelectionActions();
    updateScrollBars();
}

void TimelineComponent::addMarker() {
    const auto frame = application_.transport().position;
    auto name = markerName_.getText().trim().toStdString();
    if (name.empty()) name = "Mark " + std::to_string(frame.value);
    const auto oldRevision = application_.timelineRevision();
    dispatchEdit(commands::EditMarker{{frame, std::move(name)}});
    if (application_.timelineRevision() != oldRevision) {
        markerName_.clear();
        grabKeyboardFocus();
    }
}

void TimelineComponent::showMarkers() {
    juce::PopupMenu menu, remove;
    const auto revision = application_.timelineRevision();
    juce::Component::SafePointer<TimelineComponent> safe{this};
    const auto available = [safe, revision] {
        return safe && safe->application_.timelineRevision() == revision &&
               safe->editable();
    };
    menu.addItem("Add at playhead", [safe, available] { if (available()) safe->addMarker(); });
    const auto& markers = application_.project().markers();
    if (!markers.empty()) {
        menu.addSectionHeader("Jump to marker");
        for (const auto& m : markers) {
            const auto label = juce::String(m.name) + "   /   " +
                juce::String(static_cast<juce::int64>(m.frame.value)) + " fr";
            menu.addItem(label, [safe, available, frame = m.frame] {
                if (!available()) return;
                safe->dispatch(commands::SeekToProjectFrame{frame});
                if (!available() || safe->application_.transport().position != frame) return;
                const auto seconds = timeline::projectPositionToSeconds(
                    frame, safe->snapshot_.projectSampleRate).value;
                safe->transform_.setVisibleStartSeconds(seconds -
                    safe->viewportBounds().getWidth() * 0.25 / safe->transform_.pixelsPerSecond());
                safe->setTransportState(safe->application_.transport());
                safe->updateScrollBars();
            });
            remove.addItem(label, [safe, available, m] {
                if (available()) safe->dispatchEdit(commands::EditMarker{m, true});
            });
        }
        menu.addSeparator();
        menu.addSubMenu("Delete marker", remove);
    }
    menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(markers_));
}

void TimelineComponent::refreshModel(bool resetViewport) {
    if (!resetViewport && snapshot_.revision == application_.timelineRevision() &&
        snapshot_.musicalRevision == application_.musicalRevision() &&
        snapshot_.loop.enabled == application_.loopEnabled() &&
        snapshot_.metronome == application_.metronomeReadModel() &&
        waveformRevision_ == application_.waveformCache().revision()) return;
    if (resetViewport) {
        endRename(false);
        clipboard_.clear();
        curveTrack_.reset();
        interaction_.selectTrack({});
        interaction_.clearTimeSelection();
    }
    fade_.reset();
    reordering_.reset();
    marquee_.reset();
    reorderTarget_ = -1;
    dragCopy_ = false;
    const bool midiChanged = resetViewport || snapshot_.revision != application_.timelineRevision() ||
                             snapshot_.musicalRevision != application_.musicalRevision();
    snapshot_ = application_.timelineSnapshot();
    if (midiChanged || midiLanes_.size() != snapshot_.tracks.size()) {
        midiLanes_.clear();
        midiLanes_.resize(snapshot_.tracks.size());
    }
    waveformRevision_ = application_.waveformCache().revision();
    interaction_.reconcile(snapshot_);
    focusSelectedRegion();
    transform_ = ui::timeline::CoordinateTransform{snapshot_.projectSampleRate,
        transform_.pixelsPerSecond(), resetViewport ? 0.0 : transform_.visibleStartSeconds()};
    if (resetViewport) verticalOffset_ = 0.0;
    updateSelectionActions();
    updateScrollBars();
    repaint();
}

void TimelineComponent::setTransportState(const transport::TransportState& state) {
    transport_ = state;
    refreshModel(false);
    // Do not rebuild the document on each tick. Snap captures this position
    // once at gesture start and keeps that target fixed until release.
    snapshot_.transportPosition = state.position;
    snapshot_.playback = state.playback;
    if (curveTrack_) curve_.refresh(curveTrack_);
    if (!editable(TimelineEdit::region)) cancelEdit();
    updateSelectionActions();
    repaint();
}

void TimelineComponent::stopCommandCompleted(const transport::TransportState& before,
                                            const commands::CommandResult& result) {
    const auto& after = application_.transport();
    if (!ui::timeline::revealOriginAfterStop(transform_, before, after,
            result.status == commands::CommandStatus::accepted)) return;
    // The accepted application projection already includes both queued Stops;
    // update the playhead and scroll synchronously, without waiting for audio.
    setTransportState(after);
    updateScrollBars();
    repaint();
}

juce::Rectangle<int> TimelineComponent::viewportBounds() const noexcept {
    return {headerWidth, toolbarHeight + rulerHeight,
            std::max(0, getWidth() - headerWidth - scrollBarThickness),
            std::max(0, getHeight() - toolbarHeight - rulerHeight - scrollBarThickness)};
}

juce::Rectangle<float> TimelineComponent::clipBounds(
    std::size_t trackIndex, const ui::timeline::ClipSnapshot& clip) const noexcept {
    auto start = clip.projectStart;
    auto duration = clip.duration;
    auto displayTrackIndex = trackIndex;
    if (const auto* preview = interaction_.previewFor(clip.id)) {
        start = preview->projectStart;
        duration = preview->duration;
        const auto target = std::find_if(
            snapshot_.tracks.begin(), snapshot_.tracks.end(),
            [&](const auto& lane) {
                return lane.id == preview->track;
            });
        if (target != snapshot_.tracks.end()) {
            displayTrackIndex = static_cast<std::size_t>(
                target - snapshot_.tracks.begin());
        }
    }
    const auto left = static_cast<float>(headerWidth + transform_.projectFrameToX(start));
    const auto right = static_cast<float>(headerWidth + transform_.preciseProjectFrameToX(
        static_cast<double>(start.value) + duration.value));
    const auto top = static_cast<float>(toolbarHeight + rulerHeight +
        static_cast<double>(displayTrackIndex * laneHeight) - verticalOffset_ + 7.0);
    return {left, top, std::max(1.0F, right - left), static_cast<float>(laneHeight - 14)};
}

TimelineComponent::Hit TimelineComponent::timelineHitTest(juce::Point<float> point) const noexcept {
    const auto viewport = viewportBounds().toFloat();
    if (!viewport.contains(point)) return {};
    const auto logicalY = point.y - static_cast<float>(toolbarHeight + rulerHeight) +
                          static_cast<float>(verticalOffset_);
    if (logicalY < 0.0F) return {};
    const auto track = static_cast<std::size_t>(logicalY / laneHeight);
    if (track >= snapshot_.tracks.size()) return {};
    // Reverse order makes the later deterministic draw win if rectangles overlap.
    for (auto i = snapshot_.tracks[track].clips.rbegin();
         i != snapshot_.tracks[track].clips.rend(); ++i) {
        const auto bounds = clipBounds(track, *i);
        if (!bounds.intersects(viewport) || !bounds.contains(point)) continue;
        constexpr float handle = 7.0F;
        if (point.x <= bounds.getX() + handle)
            return {&snapshot_.tracks[track], &*i, GestureKind::trimLeft};
        if (point.x >= bounds.getRight() - handle)
            return {&snapshot_.tracks[track], &*i, GestureKind::trimRight};
        return {&snapshot_.tracks[track], &*i, GestureKind::move};
    }
    return {};
}

const ui::timeline::ClipSnapshot* TimelineComponent::selectedClip() const noexcept {
    if (interaction_.selections().size() != 1) return nullptr;
    for (const auto& lane : snapshot_.tracks)
        for (const auto& clip : lane.clips)
            if (clip.id == interaction_.selections().front()) return &clip;
    return nullptr;
}

void TimelineComponent::focusSelectedRegion() {
    // A cross-track move (or its undo) changes the owner without changing the
    // region ID. Keep the inspector and the console attached to that owner.
    if (interaction_.selections().size()!=1 || interaction_.preview()) return;
    const auto id=interaction_.selections().front();
    const auto owner=application_.project().trackContainingClip(id);
    if (owner.isValid() && interaction_.selectedTrack()!=owner)
        interaction_.selectClip(owner,id);
}

void TimelineComponent::notifySelection() {
    focusSelectedRegion();
    updateSelectionActions();
    repaint();
    if (selectionChanged) selectionChanged();
}

void TimelineComponent::fitSession() {
    const auto seconds = static_cast<double>(snapshot_.contentDuration.value) /
                         snapshot_.projectSampleRate.hertz();
    transform_.setVisibleStartSeconds(0);
    transform_.setPixelsPerSecond(seconds > 0 && viewportBounds().getWidth() > 0
        ? viewportBounds().getWidth() * 0.96 / seconds : 100.0);
    updateScrollBars();
    repaint();
}

void TimelineComponent::selectAddedTrack(std::optional<tracks::TrackId> after) {
    const auto& tracks=application_.project().tracks();
    if(tracks.empty())return;
    if(!after){selectTrack(tracks.back().id);return;}
    const auto it=std::find_if(tracks.begin(),tracks.end(),[&](const auto& t){return t.id==*after;});
    if(it!=tracks.end()&&std::next(it)!=tracks.end())selectTrack(std::next(it)->id);
}

void TimelineComponent::selectTrack(tracks::TrackId id) {
    refreshModel();
    const auto it = std::find_if(snapshot_.tracks.begin(), snapshot_.tracks.end(),
                                  [id](const auto& t) { return t.id == id; });
    if (it == snapshot_.tracks.end()) return;
    const auto before = interaction_.selectedTrack();
    if (before != id) interaction_.selectTrack(id);
    const auto top = static_cast<double>(it - snapshot_.tracks.begin()) * laneHeight;
    const int height = viewportBounds().getHeight();
    if (height > 0) {
        if (top < verticalOffset_) verticalOffset_ = top;
        else if (top + laneHeight > verticalOffset_ + height)
            verticalOffset_ = top + std::max(0, laneHeight - height);
        updateScrollBars();
    }
    if (id != before) notifySelection();
    else repaint();
}

int TimelineComponent::trackIndexAt(int y) const noexcept {
    const int top = toolbarHeight + rulerHeight;
    if (y < top || y >= getHeight() - scrollBarThickness) return -1;
    const auto index = static_cast<int>((y - top + verticalOffset_) / laneHeight);
    return index < static_cast<int>(snapshot_.tracks.size()) ? index : -1;
}

juce::Rectangle<int> TimelineComponent::headerButton(HeaderAction slot, int y, bool stereo) const noexcept {
    if (slot == HeaderAction::volumeCurve || slot == HeaderAction::panCurve)
        return {slot == HeaderAction::volumeCurve ? 132 : 156,y+5,22,22};
    const int width = stereo && slot == HeaderAction::primary ? 61 : 29;
    return {14 + static_cast<int>(slot) * 32, y + 32, width, 23};
}

TimelineComponent::HeaderAction TimelineComponent::headerActionAt(juce::Point<int> p) const noexcept {
    const auto i = trackIndexAt(p.y);
    if (p.x < 0 || p.x >= headerWidth || i < 0) return HeaderAction::none;
    const int y = toolbarHeight + rulerHeight + i * laneHeight - static_cast<int>(verticalOffset_);
    if (p.y < y+30) {
        for (auto slot : {HeaderAction::volumeCurve,HeaderAction::panCurve})
            if (headerButton(slot,y).contains(p)) return slot;
        return p.x > headerWidth-35 || p.x < 31 ? HeaderAction::options : HeaderAction::name;
    }
    const bool stereo = snapshot_.tracks[i].layout == media::AudioChannelLayout::stereo;
    for (auto slot : {HeaderAction::mute, HeaderAction::solo, HeaderAction::primary,
                      HeaderAction::secondary, HeaderAction::monitor, HeaderAction::polarity})
        if (headerButton(slot,y,stereo).contains(p)) return slot;
    return HeaderAction::none;
}

bool TimelineComponent::canArm() const noexcept {
    return editable() && transport_.playback == transport::PlaybackState::stopped;
}

bool TimelineComponent::canArmSecond(tracks::TrackId id) const noexcept {
    const auto first = application_.armedTrack();
    if (!canArm() || !first || *first == id) return false;
    const auto* primary = application_.project().findTrack(*first);
    return primary && primary->layout == media::AudioChannelLayout::mono;
}

void TimelineComponent::togglePolarity(tracks::TrackId id) {
    // The application decides when this non-structural command is safe,
    // including the monitoring path while a raw take is being captured.
    if (const auto* track = application_.project().findTrack(id))
        dispatch(commands::SetTrackPolarity{id,!track->mix.polarityInverted});
}

void TimelineComponent::toggleCurve(tracks::TrackId id, bool pan) {
    if (curveTrack_ == id && curvePan_ == pan) curveTrack_.reset();
    else {
        curveTrack_ = id;
        curvePan_ = pan;
    }
    updateCurveBounds();
    repaint();
}

void TimelineComponent::updateCurveBounds() {
    const auto it = std::find_if(snapshot_.tracks.begin(),snapshot_.tracks.end(),
        [this](const auto& t) { return curveTrack_ == t.id; });
    if (it == snapshot_.tracks.end()) {
        curveViewport_.setVisible(false);
        curveTrack_.reset();
        curve_.closeArrangeView();
        return;
    }
    const auto viewport = viewportBounds();
    curveViewport_.setBounds(viewport);
    const int row = static_cast<int>(it-snapshot_.tracks.begin());
    curve_.setBounds(0,row*laneHeight-static_cast<int>(verticalOffset_),viewport.getWidth(),laneHeight-1);
    curve_.setArrangeView(it->id,curvePan_,transform_);
    curveViewport_.setVisible(true);
}

void TimelineComponent::beginRename(tracks::TrackId id) {
    selectTrack(id);
    const auto* t = application_.project().findTrack(id);
    if (!t || !editable()) return;
    const auto& tracks = snapshot_.tracks;
    const auto it = std::find_if(tracks.begin(),tracks.end(),[id](const auto& x){return x.id==id;});
    if (it == tracks.end()) return;
    const auto y = toolbarHeight + rulerHeight + int(it - tracks.begin()) * laneHeight -
                   static_cast<int>(verticalOffset_);
    renaming_ = id;
    renameRevision_ = application_.timelineRevision();
    rename_.setBounds(9,y+3,headerWidth-18,27);
    rename_.setText(juce::String::fromUTF8(t->name.c_str()), false);
    rename_.setVisible(true);
    rename_.toFront(true);
    rename_.grabKeyboardFocus();
    rename_.selectAll();
}

void TimelineComponent::endRename(bool commit) {
    if (!renaming_) return;
    const auto id = *renaming_;
    renaming_.reset();
    rename_.setVisible(false);
    if (!commit || renameRevision_ != application_.timelineRevision()) return;
    if (const auto* t = application_.project().findTrack(id)) {
        const auto text = rename_.getText().trim().toStdString();
        if (text != t->name) dispatchEdit(commands::SetTrackIdentity{id,text,t->colour});
    }
}

void TimelineComponent::headerMenu(tracks::TrackId id) {
    const auto* t = application_.project().findTrack(id);
    if (!t) return;
    juce::PopupMenu menu, colours;
    juce::Component::SafePointer<TimelineComponent> safe{this};
    const auto revision = application_.timelineRevision();
    auto current = [safe,revision] {return safe && safe->application_.timelineRevision()==revision;};
    if (t->midiRegion)
        menu.addItem("Open MIDI editor (E)",bool(openMidiEditor),false,
                     [safe,current,id]{ if (current()) safe->editMidi(id); });
    menu.addItem("Rename track", [safe,current,id]{ if (current()) safe->beginRename(id); });
    static constexpr const char* names[] = {"Automatic","Sea glass","Iris","Ocean","Amber",
                                              "Fern","Rose","Lagoon","Slate"};
    for (std::uint8_t i=0; i<std::size(names); ++i) {
        auto item = juce::PopupMenu::Item{names[i]}.setTicked(t->colour==i);
        if (i) item.setColour(juce::Colour{studioTrackPalette[i-1]});
        item.setAction([safe,current,id,i] {
            if (current()) if (const auto* track=safe->application_.project().findTrack(id))
                safe->dispatchEdit(commands::SetTrackIdentity{id,track->name,i});
        });
        colours.addItem(std::move(item));
    }
    menu.addSubMenu("Track colour",colours);
    menu.addSeparator();
    menu.addItem("Add mono track", [safe,current]{
        if (current()) safe->dispatchEdit(commands::AddAudioTrack{});
    });
    menu.addItem("Add stereo track", [safe,current]{
        if (current()) safe->dispatchEdit(commands::AddAudioTrack{"",media::AudioChannelLayout::stereo});
    });
    menu.addItem("Duplicate track", [safe,current,id]{
        if (current()) safe->dispatchEdit(commands::AddAudioTrack::duplicate(id));
    });
    const auto& list = snapshot_.tracks;
    for (std::size_t n=0;n<list.size();++n) if (list[n].id==id) {
        if (n) menu.addItem("Move up", [safe,current,id,anchor=list[n-1].id]{
            if (current()) safe->dispatchEdit(commands::ReorderAudioTrack{id,anchor});
        });
        if (n+1<list.size()) menu.addItem("Move down", [safe,current,id,anchor=list[n+1].id]{
            if (current()) safe->dispatchEdit(commands::ReorderAudioTrack{id,anchor,commands::TrackPlacement::after});
        });
        break;
    }
    menu.addSeparator();
    menu.addItem("Delete track", [safe,current,id]{
        if (current()) safe->dispatchEdit(commands::DeleteAudioTrack{id});
    });
    menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetScreenArea(
        {juce::Desktop::getMousePosition(),juce::Desktop::getMousePosition()}));
}

void TimelineComponent::regionMenu() {
    juce::PopupMenu menu;
    juce::Component::SafePointer<TimelineComponent> safe{this};
    const auto revision=application_.timelineRevision();
    auto current=[safe,revision]{return safe && safe->application_.timelineRevision()==revision;};
    menu.addItem("Copy", [safe,current]{if (current()) safe->copyRegions();});
    menu.addItem("Paste at playhead", !clipboard_.empty(), false,
                 [safe,current]{if (current()) safe->pasteRegions();});
    menu.addItem("Duplicate", [safe,current]{if (current()) safe->duplicate_.onClick();});
    menu.addItem("Split at playhead", split_.isEnabled(), false,
                 [safe,current]{if (current()) safe->split_.onClick();});
    menu.addItem("Gain and fades", gain_.isEnabled(), false,
                 [safe,current]{if (current()) safe->gain_.onClick();});
    menu.addSeparator();
    menu.addItem("Delete regions", [safe,current]{if (current()) safe->delete_.onClick();});
    menu.showMenuAsync(juce::PopupMenu::Options{});
}

void TimelineComponent::copyRegions() {
    if (interaction_.selections().empty()) return;
    std::vector<CopiedRegion> selection;
    for (const auto& track : snapshot_.tracks)
        for (const auto& clip : track.clips)
            if (interaction_.isSelected(clip.id)) selection.push_back({track.id,clip});
    clipboard_=std::move(selection);
    if (commandCompleted) commandCompleted({commands::CommandStatus::accepted,
        "Regions copied. Position the playhead and press Cmd + V."});
}

void TimelineComponent::pasteRegions() {
    // All sources remain session-local. Never silently paste a changed region.
    if (clipboard_.empty()) return;
    commands::DuplicateClips batch;
    auto first = clipboard_.front().region.projectStart.value;
    for (const auto& [track,c]: clipboard_) {
        const auto* ref = application_.project().findClip(c.id);
        if (!ref || application_.project().trackContainingClip(c.id)!=track || ref->source!=c.source || ref->sourceOffset!=c.sourceOffset ||
            ref->duration!=c.duration || ref->projectStart!=c.projectStart || ref->envelope!=c.envelope) {
            if (commandCompleted) commandCompleted({commands::CommandStatus::rejected,
                "The copied regions have changed. Copy again before pasting."});
            return;
        }
        batch.clips.push_back(c.id);
        first = std::min(first,c.projectStart.value);
    }
    batch.deltaFrames = application_.transport().position.value - first;
    dispatchEdit(batch, TimelineEdit::region);
}

const TimelineComponent::MidiLane& TimelineComponent::midiLane(
    std::size_t row, const midi::Region& region) {
    // Resolve only visible lanes, once per document or tempo-map revision.
    // Quantisation, swing, delay, gate, transposition and velocity come from playback().
    auto& cache = midiLanes_[row];
    if (cache) return *cache;
    MidiLane lane;
    lane.notes.reserve(region.notes.size());
    lane.controls.reserve(region.controls.size());
    const auto& time = application_.musicalTime();
    const auto include = [&](double start, double end) {
        lane.start = lane.empty() ? start : std::min(start,lane.start);
        lane.end = std::max(end,lane.end);
    };
    for (const auto& source : region.notes) {
        const auto note = region.playback(source);
        const auto start = time.preciseProjectFrameAtTick({note.start});
        const auto end = time.preciseProjectFrameAtTick({note.end});
        if (!start || !end) continue;
        include(start.value.value,end.value.value);
        lane.low = std::min(lane.low,note.key);
        lane.high = std::max(lane.high,note.key);
        lane.notes.push_back({start.value.value,end.value.value,note.key,note.velocity});
    }
    for (const auto& c : region.controls) {
        const auto at = time.preciseProjectFrameAtTick({c.tick + region.delay});
        if (!at) continue;
        include(at.value.value,at.value.value);
        lane.controls.push_back(at.value.value);
    }
    return cache.emplace(std::move(lane));
}

juce::Rectangle<float> TimelineComponent::midiBounds(std::size_t row, const MidiLane& lane) const noexcept {
    if (lane.empty()) return {};
    // The musical span excludes the instrument's release allowance after the last event.
    const auto start = headerWidth + transform_.preciseProjectFrameToX(lane.start);
    const auto end = headerWidth + transform_.preciseProjectFrameToX(lane.end);
    const auto left = std::max(double(headerWidth), start);
    const auto right = std::min(double(viewportBounds().getRight()), std::max(start+1.0,end));
    if (right <= left) return {};
    return {float(left),float(toolbarHeight+rulerHeight+int(row)*laneHeight-int(verticalOffset_)+7),
            float(right-left),float(laneHeight-14)};
}

std::optional<tracks::TrackId> TimelineComponent::midiAt(juce::Point<int> point) {
    const auto row = trackIndexAt(point.y);
    if (row < 0 || !viewportBounds().contains(point)) return {};
    const auto* t = application_.project().findTrack(snapshot_.tracks[row].id);
    if (t && t->midiRegion && midiBounds(row,midiLane(row,*t->midiRegion)).contains(point.toFloat()))
        return t->id;
    return {};
}

void TimelineComponent::editMidi(tracks::TrackId id) {
    const auto* t = application_.project().findTrack(id);
    if (t && t->midiRegion && editable() && openMidiEditor) openMidiEditor(id);
}

void TimelineComponent::paintMidi(juce::Graphics& g, std::size_t row, const tracks::AudioTrack& track) {
    const auto& region = *track.midiRegion;
    const auto& lane = midiLane(row,region);
    const auto box = midiBounds(row,lane);
    if (box.isEmpty()) return;
    juce::Graphics::ScopedSaveState save{g};
    g.reduceClipRegion(box.getSmallestIntegerContainer());
    const bool muted = region.muted || track.mix.muted;
    const bool selected = interaction_.selectedTrack() == track.id;
    const auto accent = muted ? juce::Colour{0xff89938e} : trackColour(track);
    g.setColour(juce::Colour{0xff080c0a}.interpolatedWith(accent, selected ? .29f : .16f));
    g.fillRect(box);
    g.setColour(accent);
    g.fillRect(box.withHeight(17));
    if (box.getWidth() > 38) {
        g.setColour(juce::Colour{0xff080c0a});
        g.setFont(juce::FontOptions{12.f,juce::Font::bold});
        juce::String label = muted ? "MIDI   /   Muted" : "MIDI";
        if (!lane.notes.empty()) label << "   /   " << int(lane.notes.size()) << (lane.notes.size()==1 ? " note" : " notes");
        if (!lane.controls.empty()) label << "   /   Controls";
        g.drawText(label,box.withHeight(17).reduced(5,0),juce::Justification::centredLeft,true);
    }
    const auto area = box.withTrimmedTop(20).withTrimmedBottom(lane.controls.empty() ? 3 : 8);
    const auto step = area.getHeight()/std::max(12,lane.high-lane.low+1);
    const auto height = std::clamp(.8f*step,1.f,7.f);
    const auto centre = .5f*(lane.high+lane.low);
    const auto xAt = [&](double frame) { return headerWidth + transform_.preciseProjectFrameToX(frame); };
    for (const auto& n : lane.notes) {
        const auto start = xAt(n.start);
        const auto left = std::max(start,double(box.getX()));
        const auto right = std::min(std::max(start+1.0,xAt(n.end)),double(box.getRight()));
        if (right <= left) continue;
        const float y = area.getCentreY() + (centre-n.key)*step - height*.5f;
        g.setColour(accent.withAlpha(.42f + .58f*n.velocity/127.f));
        g.fillRect(float(left),y,float(right-left),height);
    }
    g.setColour(accent);
    for (const auto at : lane.controls) {
        const auto x = xAt(at);
        if (x >= box.getX() && x <= box.getRight())
            g.fillRect(std::min(float(x),box.getRight()-1),box.getBottom()-6,1.f,4.f);
    }
    g.setColour(selected ? juce::Colours::white : accent);
    g.drawRect(box,1.f);
}

void TimelineComponent::paintHeader(juce::Graphics& g,std::size_t index,int y,
                                    const mixer::MeterSnapshot& meters) {
    const auto& lane=snapshot_.tracks[index];
    const auto* track=application_.project().findTrack(lane.id);
    if (!track) return;
    const auto accent=trackColour(*track);
    const bool active=interaction_.selectedTrack()==lane.id;
    const bool first=!track->midiRegion && application_.armedTrack()==lane.id;
    const bool second=!track->midiRegion && application_.secondArmedTrack()==lane.id;
    const bool stereo=lane.layout==media::AudioChannelLayout::stereo;
    const bool recording = (first || second) &&
        application_.recordingPhase() == audio::RecordingPhase::capturing;
    g.setColour(active ? juce::Colour{0xff152820} : juce::Colour{0xff080c0a});
    g.fillRect(0,y,headerWidth,laneHeight-1);
    if (active && hasKeyboardFocus(false)) {
        g.setColour(juce::Colour{0xff65ff95});
        g.drawRect(0,y,headerWidth,laneHeight-1);
    }
    g.setColour(accent.withAlpha(active?1.f:0.72f));
    g.fillRoundedRectangle(3.f,float(y+5),4.f,float(laneHeight-10),2.f);
    g.setFont(juce::FontOptions{12.f,juce::Font::bold});
    g.setColour(accent);
    g.drawText(juce::String(int(index+1)).paddedLeft('0',2),10,y+5,23,23,juce::Justification::centred);
    g.setColour(juce::Colour{0xffeff5fb});
    g.setFont(juce::FontOptions{14.f,juce::Font::bold});
    g.drawText(juce::String::fromUTF8(lane.name.c_str()),37,y+5,91,23,
               juce::Justification::centredLeft,true);
    g.setColour(juce::Colour{0xffbdc8d2});
    for (int i=0;i<3;++i) g.fillEllipse(float(headerWidth-26+5*i),float(y+15),2.75f,2.75f);
    const auto button = [&](HeaderAction slot, const juce::String& text, bool enabled,
                            bool on, juce::uint32 tint) {
        const auto box = headerButton(slot,y,stereo);
        g.setColour(on ? juce::Colour{tint} : juce::Colour{0xff202823});
        g.fillRoundedRectangle(box.toFloat(),4.f);
        g.setColour(on ? juce::Colour{0xff080c0a} : juce::Colour{enabled?0xffdeebe3:0xff89938e});
        g.setFont(juce::FontOptions{12.f,juce::Font::bold});
        g.drawText(text,box,juce::Justification::centred);
        if (on) g.fillRect(box.getCentreX()-6,box.getBottom()-4,12,1);
    };
    button(HeaderAction::volumeCurve, "V", true, curveTrack_ == lane.id && !curvePan_, 0xff65ff95);
    button(HeaderAction::panCurve, "P", true, curveTrack_ == lane.id && curvePan_, 0xffb7a3ff);
    button(HeaderAction::mute, "M", true, track->mix.muted, 0xff65ff95);
    button(HeaderAction::solo, "S", true, track->mix.solo, 0xffffda62);
    const auto red = recording ? 0xffff4848u :
        (juce::Time::getMillisecondCounter()/500 % 2 == 0 ? 0xffff7976u : 0xffde5555u);
    if (track->midiRegion) {
        button(HeaderAction::primary,"MIDI",editable() && bool(openMidiEditor),false,0xff65ff95);
    } else {
        button(HeaderAction::primary, stereo ? "R 1+2" : "R1", canArm(), first, red);
        if (!stereo) button(HeaderAction::secondary, "R2", canArmSecond(lane.id), second, red);
    }
    button(HeaderAction::monitor, "", true, application_.inputMonitoringEnabled(), 0xff65ff95);
    const auto phones = headerButton(HeaderAction::monitor,y).getCentre().toFloat();
    juce::Path band;
    band.addCentredArc(phones.x,phones.y+1,6,6,0,-juce::MathConstants<float>::halfPi,
                       juce::MathConstants<float>::halfPi,true);
    g.strokePath(band,juce::PathStrokeType{1.7f});
    for (const int side : {-1,1})
        g.fillRoundedRectangle(phones.x+side*5.f-1.6f,phones.y,3.2f,5.f,1.f);
    const bool inverted = track->mix.polarityInverted;
    button(HeaderAction::polarity, juce::String::fromUTF8(inverted ? "Ø−" : "Ø+"),
           true, inverted, 0xff65ff95);
    if (recording) {
        g.setColour(juce::Colour{0xffff4848});
        g.fillRoundedRectangle(10.f,float(y+5),25.f,21.f,3.f);
        g.setColour(juce::Colours::black);
        g.setFont(juce::FontOptions{10.5f,juce::Font::bold});
        g.drawText("REC",10,y+5,25,21,juce::Justification::centred);
    }
    mixer::StereoPeak peak{};
    for (std::size_t n=0;n<meters.trackCount;++n)
        if (meters.tracks[n].track==lane.id) {peak=meters.tracks[n].peak;break;}
    if ((first || second) && meters.inputAvailable &&
        ((application_.recordingPhase()==audio::RecordingPhase::capturing) || application_.inputMonitoringEnabled()))
        peak = stereo ? meters.input : second ? mixer::StereoPeak{meters.input.right,meters.input.right}
                                              : mixer::StereoPeak{meters.input.left,meters.input.left};
    const int bottom = y + laneHeight - (laneHeight < 85 ? 9 : 17);
    const auto bar=[&](int top, float value){
        g.setColour(juce::Colour{0xff101720});
        g.fillRect(15,top,139,3);
        if (!std::isfinite(value) || value<=0) return;
        const auto ratio=std::clamp(1.0f+std::log10(value)/3.f,0.f,1.f);
        g.setColour(value>=1?juce::Colour{0xfffe7771}:value>=.75f?juce::Colour{0xffffca65}:accent);
        g.fillRect(15,top,juce::roundToInt(139*ratio),3);
    };
    bar(bottom-4,peak.left);bar(bottom,peak.right);
    if (laneHeight>=85) {
        g.setColour(juce::Colour{0xffb7c8db});
        g.setFont(juce::FontOptions{11.5f});
        g.drawText(juce::String(track->mix.gain.value,1)+" dB",156,bottom-10,52,19,
                   juce::Justification::centredRight);
    }
}

void TimelineComponent::paint(juce::Graphics& g) {
    constexpr int top = toolbarHeight + rulerHeight;
    const auto viewport = viewportBounds();
    g.fillAll(juce::Colour{0xff000000});
    g.setColour(juce::Colour{0xff101612});
    g.fillRect(0,0,getWidth(),toolbarHeight);
    g.setColour(juce::Colour{0xff090e0b});
    g.fillRect(0,toolbarHeight,getWidth(),rulerHeight);
    if (viewport.isEmpty()) return;
    const auto meters = application_.meterSnapshot();
    const int bottom = viewport.getBottom();
    const auto pos = [&](double f) {
        return float(headerWidth+transform_.preciseProjectFrameToX(f));
    };
    const auto rowY = [&](int i){ return top + i * laneHeight - static_cast<int>(verticalOffset_); };
    const auto start = std::min(int(snapshot_.tracks.size()),int(verticalOffset_/laneHeight));
    const auto end = std::min(int(snapshot_.tracks.size()),start+viewport.getHeight()/laneHeight+2);
    g.saveState();
    g.reduceClipRegion(0,top,viewport.getRight(),viewport.getHeight());
    for (int i=start; i<end; ++i) {
        const auto& lane=snapshot_.tracks[i];
        const int y=rowY(i);
        g.setColour(i%2==0?juce::Colour{0xff0d1310}:juce::Colour{0xff080c0a});
        g.fillRect(headerWidth,y,viewport.getWidth(),laneHeight);
        if (lane.id==interaction_.selectedTrack()) {
            g.setColour(juce::Colour{0x1265ff95});
            g.fillRect(headerWidth,y,viewport.getWidth(),laneHeight);
        }
        g.setColour(juce::Colour{0xff39404c});
        g.drawHorizontalLine(y+laneHeight-1,0,float(viewport.getRight()));
        paintHeader(g,i,y,meters);
    }
    if (reorderTarget_>=0 && reordering_) {
        for (int i=0;i<int(snapshot_.tracks.size());++i) if(snapshot_.tracks[i].id==*reordering_ && i!=reorderTarget_) {
            g.setColour(juce::Colour{0xff52daca});
            g.fillRect(0,rowY(reorderTarget_+(reorderTarget_>i))-2,headerWidth,3);
        }
    }
    g.restoreState();
    g.saveState();
    g.reduceClipRegion(headerWidth,toolbarHeight,viewport.getWidth(),bottom-toolbarHeight);
    if (snapshot_.loop.prepared) {
        const auto left = pos(snapshot_.loop.prepared->presentationStart().value);
        const auto right = pos(snapshot_.loop.prepared->presentationEnd().value);
        const auto tint = snapshot_.loop.enabled ? juce::Colour{0xff59e1cc} : juce::Colour{0xff73889a};
        const auto l=std::max(left,float(headerWidth)),r=std::min(right,float(viewport.getRight()));
        if (r>l) {
            g.setColour(tint.withAlpha(snapshot_.loop.enabled ? .095f : .042f));
            g.fillRect(l,float(toolbarHeight),r-l,float(bottom-toolbarHeight));
            g.setColour(tint);
            g.fillRect(l,float(toolbarHeight),r-l,3.f);
            if (l==left) g.fillRect(l,float(toolbarHeight),3.f,8.f);
            if (r==right) g.fillRect(r-3.f,float(toolbarHeight),3.f,8.f);
        }
    }
    const auto pixels = transform_.pixelsPerSecond();
    const auto rate = snapshot_.projectSampleRate.hertz();
    const auto lo=transform_.visibleStartSeconds(), hi=lo+viewport.getWidth()/pixels;
    auto grid=[&](float x,bool main,const juce::String& text){
        g.setColour(juce::Colours::white.withAlpha(main?.15f:.055f));
        g.drawVerticalLine(juce::roundToInt(x),float(toolbarHeight+22),float(bottom));
        if (text.isNotEmpty()) {
            g.setColour(juce::Colour{main?0xffdeebf5:0xff9faebe});
            g.setFont(juce::FontOptions{main?12.f:11.f,main?juce::Font::bold:juce::Font::plain});
            g.drawText(text,juce::roundToInt(x)+5,toolbarHeight+4,85,16,juce::Justification::centredLeft);
        }
    };
    if (rulerMode_.getSelectedId()==3) {
        const auto& map=application_.musicalTime();
        const auto frame=transform_.xToProjectFrame(0);
        const auto bpm=map.tempoAt(frame);
        const auto sig=map.timeSignatureAt(frame);
        const auto beatPixels=bpm && sig ? pixels * 60.0 / bpm.value.value * 4 / sig.value.denominator : 0;
        const musical::GridSubdivision density = beatPixels < 24 ? musical::GridSubdivision{musical::GridKind::bars,1} :
            beatPixels < 125 ? musical::GridSubdivision{musical::GridKind::beats,1} :
                              musical::GridSubdivision{musical::GridKind::subdivisions,4};
        std::array<musical::GridLine,512> lines;
        const auto result=map.enumerateGridLines({lo*rate},{hi*rate},density,lines);
        float last=-1000;
        if (!result.hasMore) {
            for (std::size_t n=0;n<result.count;++n) {
                const auto& line=lines[n];
                const auto x=pos(line.frame.value);
                juce::String label;
                if (line.barStart && x-last>=35) {
                    label=juce::String(line.position.bar.value+1);
                    last=x;
                } else if (line.position.tick.value==0 && beatPixels>=55 && x-last>=45) {
                    label=juce::String(line.position.bar.value+1)+"."+juce::String(line.position.beat.value+1);
                    last=x;
                }
                grid(x,line.barStart,label);
            }
        } else {
            // At overview zoom, sample the map and draw a sparse grid at actual bar starts.
            for (int px=0;px<viewport.getWidth();px+=72) {
                const auto place=map.musicalPositionAt(transform_.xToProjectFrame(px));
                if (!place) continue;
                auto p=place.value; p.beat={};p.tick={};
                if (auto f=map.projectFrameAt(p)) {
                    const auto x=pos(double(f.value.value));
                    if(x-last>=48) { grid(x,true,juce::String(p.bar.value+1));last=x; }
                }
            }
        }
    } else {
        constexpr std::array<double,14> steps{.1,.2,.5,1,2,5,10,20,30,60,120,300,600,1200};
        auto interval = steps.back();
        for (auto v:steps) if (v*pixels>=86) {interval=v;break;}
        for (auto sec=std::floor(lo/interval)*interval; sec<=hi;sec+=interval) {
            if (sec+interval<=sec) break;
            auto label=rulerMode_.getSelectedId()==2 ?
                juce::String(static_cast<juce::int64>(std::llround(sec*rate))) :
                juce::String(sec,interval<1?1:0)+" s";
            grid(float(headerWidth+(sec-lo)*pixels),true,label);
        }
    }
    g.saveState();
    g.reduceClipRegion(viewport);
    for (int i=start;i<end;++i) {
        const auto& lane=snapshot_.tracks[i];
        const auto* t=application_.project().findTrack(lane.id);
        if (!t) continue;
        const auto accent=trackColour(*t);
        if (t->midiRegion) {
            paintMidi(g,i,*t);
            continue;
        }
        if (application_.recordingPhase()==audio::RecordingPhase::capturing &&
            (application_.armedTrack()==lane.id || application_.secondArmedTrack()==lane.id)) {
            g.setColour(juce::Colour{0x2dff625b});
            g.fillRect(headerWidth,rowY(i),viewport.getWidth(),laneHeight-1);
        }
        for (const auto& clip:lane.clips) {
            const auto b=clipBounds(i,clip);
            if(!b.intersects(viewport.toFloat())) continue;
            const auto* preview=interaction_.previewFor(clip.id);
            const bool selected=interaction_.isSelected(clip.id);
            const auto tint=preview && !preview->validTarget ? juce::Colour{0xffff7373} : accent;
            g.saveState();
            g.reduceClipRegion(b.getSmallestIntegerContainer());
            auto body=juce::Colour{0xff101924}.interpolatedWith(tint, selected?.39f:.24f);
            g.setColour(body);
            g.fillRoundedRectangle(b,4.f);
            const auto fill=selected?juce::Colours::white:tint.brighter(.22f);
            const auto wave=b.withTrimmedTop(19).withTrimmedBottom(3);
            g.setColour(fill.withAlpha(.22f));
            g.drawHorizontalLine(juce::roundToInt(wave.getCentreY()),b.getX(),b.getRight());
            if (const auto data=application_.waveformCache().find(clip.source)) {
                const auto offset=preview?preview->sourceOffset:clip.sourceOffset;
                const auto duration=preview?preview->duration:clip.duration;
                const auto first=std::max(0.f,std::floor(float(viewport.getX())-b.getX()));
                const auto count=std::ceil(std::min(b.getRight(),float(viewport.getRight())) -
                                           std::max(b.getX(),float(viewport.getX())));
                // Square-root compression only in the display keeps quiet takes visible.
                const float band=wave.getHeight()/data->channelCount;
                g.setColour(fill.withAlpha(t->mix.muted?.43f:.97f));
                ui::timeline::visitWaveformColumns(*data,offset,duration,snapshot_.projectSampleRate,
                    std::uint32_t(std::max(1.f,std::ceil(b.getWidth()))),std::uint32_t(first),
                    std::uint32_t(std::max(0.f,count)),[&](const ui::timeline::WaveformColumn& col) noexcept {
                        const auto x=juce::roundToInt(b.getX()+col.pixel);
                        for (std::uint32_t n=0;n<data->channelCount;++n) {
                            const auto centre=wave.getY()+band*(n+.5f);
                            const auto point=[&](float p){
                                return centre - std::copysign(std::sqrt(std::min(1.f,std::abs(p))),p)*band*.48f;
                            };
                            const auto& pair=col.channels[n];
                            g.drawVerticalLine(x,point(pair.maximum),point(pair.minimum));
                        }
                    });
            } else if (b.getWidth()>70) {
                g.setColour(fill);
                g.drawText("No preview",wave.toNearestInt(),juce::Justification::centred);
            }
            auto env=clip.envelope;
            if (fade_ && fade_->id==clip.id) {
                env.length=clip.duration.value;
                (fade_->in?env.fadeIn:env.fadeOut)=fade_->frames;
            }
            if (env.length>0 && b.getWidth()>1 && (!preview || preview->duration==clip.duration)) {
                auto point=[&](double frame) {
                    const auto f=std::clamp(frame,0.0,clip.duration.value);
                    return juce::Point<float>{b.getX()+b.getWidth()*static_cast<float>(f/clip.duration.value),
                        wave.getBottom()-std::min(env.at(f),1.f)*wave.getHeight()};
                };
                juce::Path line;
                line.startNewSubPath(point(0));
                const auto edge=[&](double a,double z){
                    const int steps=env.startGain==env.endGain?1:16;
                    for (int k=1;k<=steps;++k) line.lineTo(point(a+(z-a)*k/steps-env.offset));
                };
                edge(0,env.fadeIn);line.lineTo(point(env.length-env.fadeOut-env.offset));
                edge(env.length-env.fadeOut,env.length);line.lineTo(point(clip.duration.value));
                auto mask=line;
                mask.lineTo(wave.getBottomRight());mask.lineTo(wave.getBottomLeft());mask.closeSubPath();
                // Only shade the attenuated areas above the envelope.
                juce::Path shading;
                shading.addRectangle(wave); shading.addPath(mask);shading.setUsingNonZeroWinding(false);
                g.setColour(juce::Colours::black.withAlpha(.37f));g.fillPath(shading);
                g.setColour(juce::Colour{0xffffeabe});
                g.strokePath(line,juce::PathStrokeType(1.45f));
            }
            g.setColour(selected?juce::Colours::white:tint);
            g.fillRoundedRectangle(b.withHeight(17),3.f);
            g.fillRect(b.withY(b.getY()+10).withHeight(7));
            g.drawRoundedRectangle(b.reduced(.7f),3.5f,selected?1.4f:1.f);
            if (b.getWidth()>42.f) {
                g.setColour(juce::Colour{0xff0f1b28});
                g.setFont(juce::FontOptions{12.f,juce::Font::bold});
                const auto label=b.toNearestInt().reduced(15,0).withHeight(17);
                g.drawText(clip.label,label,juce::Justification::centredLeft,true);
                for (int direction : {-1,1}) {
                    const auto x=direction<0?b.getX()+4:b.getRight()-4;
                    juce::Path notch;
                    notch.addTriangle(x,b.getY()+5,x-direction*6.f,b.getY()+5,x,b.getY()+12);
                    g.fillPath(notch);
                }
            }
            g.restoreState();
        }
    }
    if (marquee_) {
        g.setColour(juce::Colour{0x2952daca});g.fillRect(*marquee_);
        g.setColour(juce::Colour{0xff52daca});g.drawRect(*marquee_);
    }
    g.restoreState();
    if (const auto& selection = interaction_.timeSelection()) {
        const auto left = static_cast<float>(headerWidth +
            transform_.projectFrameToX(selection->startFrame));
        const auto right = static_cast<float>(headerWidth +
            transform_.projectFrameToX(selection->exclusiveEndFrame));
        const auto clippedLeft = std::max(left, static_cast<float>(headerWidth));
        const auto clippedRight = std::min(
            right, static_cast<float>(viewport.getRight()));
        if (clippedRight > clippedLeft) {
            const juce::Rectangle<float> region{
                clippedLeft, static_cast<float>(toolbarHeight),
                clippedRight - clippedLeft,
                static_cast<float>(getHeight() - toolbarHeight -
                                   scrollBarThickness)};
            g.setColour(juce::Colour{0x385b8def});
            g.fillRect(region);
            g.setColour(juce::Colour{0xff79a7ff});
            g.drawVerticalLine(static_cast<int>(std::round(left)),
                               static_cast<float>(toolbarHeight),
                               static_cast<float>(getHeight() - scrollBarThickness));
            g.drawVerticalLine(static_cast<int>(std::round(right)),
                               static_cast<float>(toolbarHeight),
                               static_cast<float>(getHeight() - scrollBarThickness));
        }
    }

    int previousLabelEnd = headerWidth;
    g.setFont(juce::FontOptions{11.0F});
    for (const auto& m : application_.project().markers()) {
        const auto x = headerWidth + transform_.projectFrameToX(m.frame);
        if (!(x >= headerWidth && x <= viewport.getRight())) continue;
        const auto anchor = int(std::round(x));
        g.setColour(juce::Colour{0x66ffbf64});
        g.drawVerticalLine(anchor, float(toolbarHeight + 22), float(viewport.getBottom()));
        g.setColour(juce::Colour{0xffffbf64});
        g.fillRect(anchor, toolbarHeight + 22, 3, 12);
        if (anchor < previousLabelEnd) continue;
        const int width = std::min(104, viewport.getRight() - anchor - 5);
        if (width < 18) continue;
        g.drawText(juce::String(m.name), anchor + 5, toolbarHeight + 21,
                   width, 13, juce::Justification::centredLeft, true);
        previousLabelEnd = anchor + width + 8;
    }

    const auto playheadX = static_cast<float>(headerWidth +
        transform_.projectFrameToX(transport_.position));
    if (playheadX >= headerWidth && playheadX <= viewport.getRight()) {
        g.setColour(application_.recordingPhase()==audio::RecordingPhase::capturing ?
            juce::Colour{0xffff7068}:juce::Colour{0xffecf8ff});
        juce::Path pointer;
        pointer.addTriangle(playheadX-5,toolbarHeight,playheadX+5,toolbarHeight,playheadX,toolbarHeight+9);
        g.fillPath(pointer);
        g.drawVerticalLine(static_cast<int>(std::round(playheadX)),
                           static_cast<float>(toolbarHeight),
                           static_cast<float>(getHeight() - scrollBarThickness));
    }
    g.restoreState();
    if (snapshot_.tracks.empty()) {
        g.setColour(juce::Colour{0xffb5c5d6});
        g.setFont(juce::FontOptions{17.0F});
        g.drawText("Import a WAV or add a track to begin", viewport.translated(0,-14),
                   juce::Justification::centred);
        g.setColour(juce::Colour{0xff8a9eb6});
        g.setFont(juce::FontOptions{14.0F});
        g.drawText("Save the project before recording. Select a track header to arm it.",
                   viewport.translated(0,14), juce::Justification::centred);
    }
}

void TimelineComponent::resized() {
    auto toolbar = getLocalBounds().removeFromTop(toolbarHeight).reduced(6, 4);
    const auto take = [&](int width) { return toolbar.removeFromLeft(width).reduced(2, 0); };
    markers_.setBounds(take(75));
    markerName_.setBounds(9,toolbarHeight+5,headerWidth-51,rulerHeight-10);
    addMarker_.setBounds(headerWidth-37,toolbarHeight+5,29,rulerHeight-10);
    rulerMode_.setBounds(take(118));
    toolbar.removeFromLeft(12);
    split_.setBounds(take(51));
    duplicate_.setBounds(take(79));
    delete_.setVisible(getWidth() >= 800);
    if (delete_.isVisible()) delete_.setBounds(take(59));
    gain_.setBounds(take(56));
    toolbar.removeFromLeft(6);
    snap_.setBounds(take(66));
    setLoopFromSelection_.setBounds(take(76));
    const auto right = [&](int width) { return toolbar.removeFromRight(width).reduced(1,0); };
    zoomIn_.setBounds(right(28));
    zoomOut_.setBounds(right(28));
    fit_.setBounds(right(40));
    toolbar.removeFromRight(7);
    taller_.setBounds(right(33));
    shorter_.setBounds(right(33));
    horizontal_.setBounds(headerWidth, getHeight() - scrollBarThickness,
                          std::max(0, getWidth() - headerWidth - scrollBarThickness), scrollBarThickness);
    vertical_.setBounds(getWidth() - scrollBarThickness, toolbarHeight + rulerHeight,
                        scrollBarThickness,
                        std::max(0, getHeight() - toolbarHeight - rulerHeight - scrollBarThickness));
    updateScrollBars();
}

void TimelineComponent::updateScrollBars() {
    const auto viewport = viewportBounds();
    const auto visibleSeconds = viewport.getWidth() > 0
        ? viewport.getWidth() / transform_.pixelsPerSecond() : 1.0;
    auto duration = snapshot_.projectSampleRate.isValid()
        ? static_cast<double>(std::max<std::int64_t>(0, snapshot_.contentDuration.value)) /
              snapshot_.projectSampleRate.hertz() : 0.0;
    if (snapshot_.loop.prepared && snapshot_.projectSampleRate.isValid())
        duration = std::max(duration, snapshot_.loop.prepared->presentationEnd().value /
                                         snapshot_.projectSampleRate.hertz());
    const auto& markers = application_.project().markers();
    if (!markers.empty() && snapshot_.projectSampleRate.isValid()) {
        const auto seconds = timeline::projectPositionToSeconds(
            markers.back().frame, snapshot_.projectSampleRate).value;
        if (std::isfinite(seconds)) duration = std::max(duration, seconds);
    }
    const auto totalSeconds = std::max(30.0, duration + 10.0);
    horizontal_.setRangeLimits(0.0, totalSeconds);
    horizontal_.setCurrentRange(std::min(transform_.visibleStartSeconds(),
        std::max(0.0, totalSeconds - visibleSeconds)), std::min(totalSeconds, visibleSeconds));
    transform_.setVisibleStartSeconds(horizontal_.getCurrentRangeStart());
    const auto totalHeight = static_cast<double>(snapshot_.tracks.size() * laneHeight);
    const auto visibleHeight = static_cast<double>(std::max(1, viewport.getHeight()));
    vertical_.setRangeLimits(0.0, std::max(totalHeight, visibleHeight));
    vertical_.setCurrentRange(std::min(verticalOffset_, std::max(0.0, totalHeight - visibleHeight)),
                              std::min(totalHeight, visibleHeight));
    verticalOffset_ = vertical_.getCurrentRangeStart();
    updateCurveBounds();
}

void TimelineComponent::setZoom(double zoom, double anchorX) {
    transform_.zoomAround(zoom, std::max(0.0, anchorX));
    updateScrollBars();
    repaint();
}

std::int64_t TimelineComponent::snapToleranceFrames() const noexcept {
    if (!snapshot_.projectSampleRate.isValid() ||
        transform_.pixelsPerSecond() <= 0.0) return 0;
    const auto frames = std::ceil(8.0 * snapshot_.projectSampleRate.hertz() /
                                  transform_.pixelsPerSecond());
    return static_cast<std::int64_t>(std::clamp(
        frames, 0.0, static_cast<double>(
            timeline::maximumSupportedProjectFrame().value)));
}

timeline::ProjectFramePosition TimelineComponent::supportedFrameAtX(
    float componentX) const noexcept {
    const auto frame = transform_.xToProjectFrame(componentX - headerWidth);
    return {std::clamp(frame.value, std::int64_t{},
                       timeline::maximumSupportedProjectFrame().value)};
}

bool TimelineComponent::editable(TimelineEdit kind) const noexcept {
    return snapshot_.revision == application_.timelineRevision() &&
           ui::timeline::canEditTimeline(transport_.playback, application_.recordingPhase(),
                                         application_.liveEditingSupported(), kind);
}

void TimelineComponent::cancelEdit() {
    endRename(false);
    fade_.reset();
    reordering_.reset();
    reorderTarget_ = -1;
    marquee_.reset();
    dragCopy_ = false;
    interaction_.cancelGesture();
    if (interaction_.timeSelectionGestureActive()) interaction_.clearTimeSelection();
}

void TimelineComponent::dispatchEdit(std::optional<commands::Command> command, TimelineEdit kind) {
    // A take or a different project revision can arrive between down/up,
    // a popup opening and its callback, or before a keyboard accelerator.
    if (!editable(kind)) {
        cancelEdit();
        refreshModel();
        updateSelectionActions();
        repaint();
        return;
    }
    dispatch(std::move(command));
}

void TimelineComponent::updateSelectionActions() noexcept {
    const bool regions = editable(TimelineEdit::region);
    const bool arrangement = editable();
    markers_.setEnabled(arrangement);
    addMarker_.setEnabled(arrangement);
    markerName_.setEnabled(arrangement);
    const auto count = interaction_.selections().size();
    split_.setEnabled(regions && count == 1 && interaction_.splitCommand(snapshot_,transport_.position).has_value());
    duplicate_.setEnabled(regions && count > 0);
    delete_.setEnabled(regions && count > 0);
    gain_.setEnabled(arrangement && (count == 1 || count == 2));
    setLoopFromSelection_.setEnabled(
        arrangement && transport_.playback == transport::PlaybackState::stopped &&
        interaction_.timeSelection().has_value());
}

void TimelineComponent::dispatch(std::optional<commands::Command> command) {
    if (!command) {
        repaint();
        return;
    }
    const auto result = dispatcher_.dispatch(*command);
    interaction_.cancelGesture();
    if (result.status == commands::CommandStatus::accepted &&
        !result.createdClips.empty()) {
        interaction_.selectClips(result.createdClips);
    }
    refreshModel(false); // model is authoritative for success and failure
    if(result.status==commands::CommandStatus::accepted)
        if(const auto* add=std::get_if<commands::AddAudioTrack>(&*command))
            selectAddedTrack(add->duplicateSource);
    repaint();
    updateSelectionActions();
    if (commandCompleted) commandCompleted(result);
}

void TimelineComponent::mouseMove(const juce::MouseEvent& event) {
    auto cursor=juce::MouseCursor::NormalCursor;
    juce::String tip;
    const auto slot=headerActionAt(event.getPosition());
    if (slot != HeaderAction::none) {
        static constexpr const char* labels[]{"Mute", "Solo", "Arm input 1 (stereo uses 1 + 2)",
            "Arm input 2 after arming a different mono track on input 1",
            "Input monitor for all inputs (shared)", "Toggle polarity (O)",
            "Track colour and options", "Double-click to rename. Drag to reorder.",
            "Show or hide volume automation on this track",
            "Show or hide pan automation on this track"};
        tip = labels[static_cast<int>(slot)];
        if (slot == HeaderAction::name)
            tip = juce::String::fromUTF8(snapshot_.tracks[trackIndexAt(event.y)].name.c_str()) + "   /   " + tip;
        if (slot == HeaderAction::polarity) {
            const auto id = snapshot_.tracks[trackIndexAt(event.y)].id;
            if (const auto* t = application_.project().findTrack(id))
                tip = t->mix.polarityInverted ? "Polarity inverted. Restore normal (O)"
                                              : "Normal polarity. Invert audio, linked L/R (O)";
        }
        if (slot == HeaderAction::primary || slot == HeaderAction::secondary) {
            const auto* t = application_.project().findTrack(snapshot_.tracks[trackIndexAt(event.y)].id);
            if (t && t->midiRegion) tip = "Open MIDI editor (E). Physical audio recording unavailable.";
            else if (!canArm()) tip = "Stop and finish the take before changing record arm";
        }
        cursor = slot == HeaderAction::name ? juce::MouseCursor::DraggingHandCursor
                                             : juce::MouseCursor::PointingHandCursor;
    } else if (midiAt(event.getPosition())) {
        tip = "Double-click to edit MIDI or press E";
        cursor = juce::MouseCursor::PointingHandCursor;
    } else if (auto hit=timelineHitTest(event.position); hit.clip) {
        const auto bounds=clipBounds(std::size_t(hit.track-snapshot_.tracks.data()),*hit.clip);
        const auto x=event.position.x-bounds.getX();
        if (bounds.getWidth()>42 && event.position.y<bounds.getY()+17 && (x<14 || x>=bounds.getWidth()-14)) {
            cursor=juce::MouseCursor::LeftRightResizeCursor;
            tip="Drag the top corner for a fade";
        } else if (hit.kind!=GestureKind::move) {
            cursor=juce::MouseCursor::LeftRightResizeCursor;
            tip="Drag the edge to trim";
        } else tip="Drag to move, Option-drag to copy. Left/right move 1 frame, Shift moves 10 ms. Option-up/down changes track.";
    } else if (event.position.y>=toolbarHeight && event.position.y<toolbarHeight+rulerHeight)
        tip="Click to locate or drag a range for Set cycle";
    else tip="Drag across regions to select. Cmd + wheel to zoom around the pointer.";
    setTooltip(tip);
    setMouseCursor(cursor);
}

void TimelineComponent::mouseDown(const juce::MouseEvent& event) {
    grabKeyboardFocus();
    dragCopy_=false;
    reordering_.reset();reorderTarget_=-1;
    marquee_.reset();fade_.reset();
    const auto index=trackIndexAt(event.y);
    if (index>=0 && event.x<headerWidth) {
        const auto id=snapshot_.tracks[index].id;
        interaction_.selectTrack(id);
        notifySelection();
        const auto* t=application_.project().findTrack(id);
        if (!t) return;
        const auto action = headerActionAt(event.getPosition());
        if (event.mods.isPopupMenu() || action == HeaderAction::options) {
            if (editable()) headerMenu(id);
            return;
        }
        switch (action) {
        case HeaderAction::name:
            if (event.getNumberOfClicks() >= 2) beginRename(id);
            else if (editable()) reordering_ = id;
            break;
        case HeaderAction::mute: dispatch(commands::SetTrackMute{id,!t->mix.muted}); break;
        case HeaderAction::solo: dispatch(commands::SetTrackSolo{id,!t->mix.solo}); break;
        case HeaderAction::primary:
            if (t->midiRegion) editMidi(id);
            else if (canArm()) dispatch(commands::SetTrackRecordArmed{id,application_.armedTrack()!=id});
            break;
        case HeaderAction::secondary:
            if (!t->midiRegion && canArmSecond(id)) dispatch(commands::SetTrackRecordArmed{id,application_.secondArmedTrack()!=id,true});
            break;
        case HeaderAction::monitor: dispatch(commands::ToggleInputMonitoring{}); break;
        case HeaderAction::polarity: togglePolarity(id); break;
        case HeaderAction::volumeCurve: toggleCurve(id,false); break;
        case HeaderAction::panCurve: toggleCurve(id,true); break;
        default: break;
        }
        return;
    }
    if (!editable(TimelineEdit::region)) return;
    if (event.position.y >= toolbarHeight &&
        event.position.y < toolbarHeight + rulerHeight &&
        event.position.x >= headerWidth &&
        event.position.x <= viewportBounds().getRight()) {
        interaction_.beginTimeSelection(
            supportedFrameAtX(event.position.x), snapshot_,
            application_.musicalTime(), snapToleranceFrames());
        return;
    }
    if (const auto id = midiAt(event.getPosition())) {
        interaction_.selectTrack(*id);
        interaction_.clearTimeSelection();
        notifySelection();
        if (event.getNumberOfClicks() == 2 && !event.mods.isPopupMenu()) editMidi(*id);
        return;
    }
    const auto hit = timelineHitTest(event.position);
    if (!hit.clip) {
        if (!viewportBounds().contains(event.getPosition())) return;
        interaction_.selectTrack(index>=0 ? std::optional{snapshot_.tracks[index].id}:std::nullopt);
        interaction_.clearTimeSelection();
        marquee_=juce::Rectangle<int>{event.x,event.y,0,0};
        notifySelection();
        return;
    }
    if (event.mods.isPopupMenu()) {
        interaction_.selectClip(hit.track->id, hit.clip->id);
        notifySelection();
        regionMenu();
        return;
    }
    if (event.mods.isCommandDown() || event.mods.isShiftDown()) {
        interaction_.toggleClip(hit.track->id, hit.clip->id);
        notifySelection();
        return;
    }
    const auto bounds=clipBounds(std::size_t(hit.track-snapshot_.tracks.data()),*hit.clip);
    const auto x=event.position.x-bounds.getX();
    interaction_.selectClip(hit.track->id, hit.clip->id);
    if (bounds.getWidth()>42 && event.position.y<bounds.getY()+17 && (x<14 || x>=bounds.getWidth()-14)) {
        const bool in=x<14;
        interaction_.select(hit.clip->id);
        fade_=Fade{hit.clip->id,in,bounds,in?hit.clip->envelope.fadeIn:hit.clip->envelope.fadeOut};
    } else if (hit.kind == GestureKind::move) {
        dragCopy_=event.mods.isAltDown();
        static_cast<void>(interaction_.beginMoveGesture(
            snapshot_, *hit.track, *hit.clip,
            event.position.x - headerWidth));
    } else if (interaction_.selections().size() == 1) {
        static_cast<void>(interaction_.beginGesture(
            hit.kind, snapshot_, *hit.track, *hit.clip,
            event.position.x - headerWidth));
    }
    notifySelection();
}

void TimelineComponent::mouseDrag(const juce::MouseEvent& event) {
    if (!editable(TimelineEdit::region)) return;
    if (reordering_) {
        reorderTarget_ = trackIndexAt(event.y);
        repaint();
        return;
    }
    if (marquee_) {
        *marquee_=juce::Rectangle<int>{event.getMouseDownPosition(),event.getPosition()}
            .getIntersection(viewportBounds());
        repaint();
        return;
    }
    if (fade_) {
        if (const auto* c=selectedClip(); c && c->id==fade_->id) {
            const auto part = std::clamp((event.position.x-fade_->bounds.getX()) / fade_->bounds.getWidth(),0.f,1.f);
            const auto frames = c->duration.value*(fade_->in?part:1.f-part);
            const auto opposite=fade_->in?c->envelope.fadeOut:c->envelope.fadeIn;
            fade_->frames=std::min(c->duration.value-opposite,std::max(1.0,std::round(frames)));
            repaint();
        }
        return;
    }
    if (interaction_.timeSelectionGestureActive()) {
        interaction_.updateTimeSelection(
            supportedFrameAtX(event.position.x), application_.musicalTime(),
            snapToleranceFrames());
        updateSelectionActions();
        repaint();
        return;
    }
    const auto target = ui::timeline::TimelineInteraction::trackAtVerticalPosition(
        snapshot_, event.position.y, toolbarHeight + rulerHeight,
        laneHeight, verticalOffset_);
    interaction_.updateGesture(event.position.x - headerWidth, transform_,
                               snapshot_, dragCopy_ ? interaction_.selectedTrack() : target,
                               application_.musicalTime(), snapToleranceFrames());
    repaint();
}

void TimelineComponent::mouseUp(const juce::MouseEvent& event) {
    if (!editable(TimelineEdit::region)) {
        cancelEdit();
        refreshModel();
        repaint();
        return;
    }
    if (reordering_) {
        const auto id=*reordering_;
        reordering_.reset();
        const auto target=trackIndexAt(event.y);
        reorderTarget_=-1;
        if (event.mouseWasDraggedSinceMouseDown() && event.x<headerWidth && event.x>=0 && target>=0 &&
            snapshot_.tracks[target].id!=id) {
            for (int i=0;i<int(snapshot_.tracks.size());++i) if(snapshot_.tracks[i].id==id) {
                dispatchEdit(commands::ReorderAudioTrack{id,snapshot_.tracks[target].id,
                    i<target?commands::TrackPlacement::after:commands::TrackPlacement::before});
                break;
            }
        }
        repaint();
        return;
    }
    if (marquee_) {
        const auto area=*marquee_;
        marquee_.reset();
        if (!area.isEmpty()) {
            std::vector<clips::ClipId> ids;
            for(std::size_t i=0;i<snapshot_.tracks.size();++i)
                for(const auto& clip:snapshot_.tracks[i].clips)
                    if (area.toFloat().intersects(clipBounds(i,clip))) ids.push_back(clip.id);
            interaction_.selectClips(ids);
        }
        notifySelection();
        return;
    }
    if (fade_) {
        const auto f=*fade_;fade_.reset();
        if (event.mouseWasDraggedSinceMouseDown() && f.frames>0) {
            using Edit=commands::EditRegionGain;
            dispatchEdit(Edit{{f.id},f.in?Edit::Mode::fadeIn:Edit::Mode::fadeOut,f.frames});
        }
        repaint();
        return;
    }
    if (interaction_.timeSelectionGestureActive()) {
        if (!event.mouseWasDraggedSinceMouseDown()) {
            interaction_.clearTimeSelection();
            updateSelectionActions();
            dispatch(commands::SeekToProjectFrame{
                supportedFrameAtX(event.position.x)});
            return;
        }
        interaction_.updateTimeSelection(
            supportedFrameAtX(event.position.x), application_.musicalTime(),
            snapToleranceFrames());
        const auto selected = interaction_.endTimeSelection();
        updateSelectionActions();
        if (!selected)
            dispatch(commands::SeekToProjectFrame{
                supportedFrameAtX(event.position.x)});
        else
            repaint();
        return;
    }
    if (interaction_.preview() && !interaction_.preview()->validTarget) {
        const auto hasTarget = interaction_.preview()->track.isValid();
        interaction_.cancelGesture();
        repaint();
        if (commandCompleted)
            commandCompleted({commands::CommandStatus::rejected,
                              hasTarget
                                  ? "Clip and target track layouts do not match"
                                  : "Drop the clip on an audio track",
                              hasTarget ? commands::CommandError::layoutMismatch
                                        : commands::CommandError::noTargetTrack});
        return;
    }
    auto gesture=interaction_.endGesture();
    if (gesture && dragCopy_) {
        if (const auto* batch=std::get_if<commands::MoveClips>(&*gesture)) {
            gesture=commands::DuplicateClips{batch->clips,batch->deltaFrames};
        } else if (const auto* move=std::get_if<commands::MoveClip>(&*gesture)) {
            if (const auto* c=selectedClip())
                gesture=commands::DuplicateClips{{move->clip},move->projectStart.value-c->projectStart.value};
            else gesture.reset();
        }
    }
    dragCopy_=false;
    if (gesture) {
        dispatchEdit(std::move(gesture), TimelineEdit::region);
        notifySelection();
    }
}
void TimelineComponent::mouseWheelMove(const juce::MouseEvent& event,
                                       const juce::MouseWheelDetails& wheel) {
    if (event.mods.isCommandDown() || event.mods.isCtrlDown()) {
        setZoom(transform_.pixelsPerSecond() * std::pow(1.35, wheel.deltaY * 3.0),
                event.position.x - headerWidth);
    } else if (event.mods.isShiftDown() || std::abs(wheel.deltaX) > std::abs(wheel.deltaY)) {
        horizontal_.setCurrentRangeStart(horizontal_.getCurrentRangeStart() -
                                          (wheel.deltaX + wheel.deltaY) * 3.0);
    } else {
        vertical_.setCurrentRangeStart(vertical_.getCurrentRangeStart() - wheel.deltaY * laneHeight * 3.0);
    }
}
bool TimelineComponent::keyPressed(const juce::KeyPress& key) {
    if (renaming_ || markerName_.hasKeyboardFocus(true) ||
        dynamic_cast<juce::TextEditor*>(juce::Component::getCurrentlyFocusedComponent())) return false;
    const auto mods=key.getModifiers();
    const auto code=key.getKeyCode();
    if (mods.isCommandDown() && code=='C') {copyRegions();return true;}
    if (mods.isCommandDown() && code=='V') {pasteRegions();return true;}
    if (mods.isCommandDown() && code=='S') return false;
    if (code==juce::KeyPress::escapeKey) {
        fade_.reset();reordering_.reset();marquee_.reset();
        interaction_.cancelGesture();interaction_.clearTimeSelection();
        notifySelection();
        return true;
    }
    if (!mods.isCommandDown() && !mods.isCtrlDown() && !interaction_.selections().empty() &&
        !interaction_.preview() && !fade_ && !curve_.hasKeyboardFocus(true)) {
        if (!mods.isAltDown() && (code == juce::KeyPress::leftKey || code == juce::KeyPress::rightKey)) {
            const auto step = mods.isShiftDown()
                ? std::max<std::int64_t>(1,std::llround(snapshot_.projectSampleRate.hertz() * 0.01)) : 1;
            const auto ids = interaction_.selections();
            dispatchEdit(commands::MoveClips{{ids.begin(),ids.end()},
                code == juce::KeyPress::leftKey ? -step : step}, TimelineEdit::region);
            return true;
        }
        if (mods.isAltDown() && (code == juce::KeyPress::upKey || code == juce::KeyPress::downKey)) {
            const auto* region = selectedClip();
            if (!region || !editable()) return true;
            const auto owner = application_.project().trackContainingClip(region->id);
            const auto& tracks = snapshot_.tracks;
            const auto current = std::find_if(tracks.begin(),tracks.end(),
                [owner](const auto& t) { return t.id == owner; });
            if (current == tracks.end()) return true;
            const auto index = current - tracks.begin() + (code == juce::KeyPress::upKey ? -1 : 1);
            if (index >= 0 && static_cast<std::size_t>(index) < tracks.size()) {
                dispatchEdit(commands::MoveClip{region->id,tracks[index].id,region->projectStart});
                if (const auto id = interaction_.selectedTrack()) selectTrack(*id);
                notifySelection();
            }
            return true;
        }
    }
    if (!mods.isCommandDown() && !mods.isAltDown() && !mods.isCtrlDown()) {
        if (code=='F') {fitSession();return true;}
        if (code=='E' && interaction_.selectedTrack()) {
            const auto id = *interaction_.selectedTrack();
            if (const auto* t = application_.project().findTrack(id); t && t->midiRegion) {
                editMidi(id);
                return true;
            }
        }
        if (code=='O' && interaction_.selectedTrack()) {
            togglePolarity(*interaction_.selectedTrack());
            return true;
        }
        if (code=='-' || code==juce::KeyPress::numberPadSubtract) {zoomOut_.onClick();return true;}
        if (code=='+' || code=='=' || code==juce::KeyPress::numberPadAdd) {zoomIn_.onClick();return true;}
    }
    if (key.getKeyCode() == juce::KeyPress::spaceKey) {
        dispatch(transport_.playback == transport::PlaybackState::playing
                     ? std::optional<commands::Command>{commands::Stop{}}
                     : std::optional<commands::Command>{commands::Play{}});
        return true;
    }
    if (key.getKeyCode() == juce::KeyPress::homeKey) {
        dispatch(commands::GoToStart{}); return true;
    }
    if (key.getKeyCode() == juce::KeyPress::endKey) {
        dispatch(commands::GoToEnd{}); return true;
    }
    if (key.getModifiers().isCommandDown() && key.getKeyCode() == 'Z') {
        dispatchEdit(mods.isShiftDown() ? std::optional<commands::Command>{commands::Redo{}}
                                        : std::optional<commands::Command>{commands::Undo{}},
                     TimelineEdit::region);
        return true;
    }
    if (key.getModifiers().isCommandDown() && key.getKeyCode() == 'D') {
        dispatchEdit(interaction_.duplicateCommand(snapshot_), TimelineEdit::region); return true;
    }
    if (mods.isCommandDown() || mods.isCtrlDown() || mods.isAltDown()) return false;
    if (key.getKeyCode() == juce::KeyPress::deleteKey || key.getKeyCode() == juce::KeyPress::backspaceKey) {
        dispatchEdit(interaction_.deleteCommand(), TimelineEdit::region); return true;
    }
    if (code == 'S' || key.getTextCharacter() == 's' || key.getTextCharacter() == 'S') {
        dispatchEdit(interaction_.splitCommand(snapshot_, transport_.position), TimelineEdit::region); return true;
    }
    return false;
}
void TimelineComponent::scrollBarMoved(juce::ScrollBar* bar, double start) {
    if (bar == &vertical_ && renaming_) endRename(true);
    if (bar == &horizontal_) transform_.setVisibleStartSeconds(start);
    else if (bar == &vertical_) verticalOffset_ = std::max(0.0, start);
    updateCurveBounds();
    repaint();
}
} // namespace vitadaw::platform::juce_adapter
