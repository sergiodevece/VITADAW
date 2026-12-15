#include "vitadaw/platform/juce/TimelineComponent.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace vitadaw::platform::juce_adapter {
using ui::timeline::GestureKind;

TimelineComponent::TimelineComponent(commands::ICommandDispatcher& dispatcher,
                                     const application::DawApplication& application)
    : dispatcher_(dispatcher), application_(application),
      snapshot_(application.timelineSnapshot()),
      transform_(snapshot_.projectSampleRate) {
    waveformRevision_ = application_.waveformCache().revision();
    transport_.synchronise(snapshot_.playback,
                           snapshot_.transportPosition,
                           snapshot_.contentDuration);
    setWantsKeyboardFocus(true);
    setMouseClickGrabsKeyboardFocus(true);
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
        laneHeight = std::clamp(laneHeight + dy, 40, 200);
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
                if (safe && safe->application_.timelineRevision()==revision) safe->dispatch(edit);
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
    split_.onClick = [this] { dispatch(interaction_.splitCommand(snapshot_, transport_.position)); };
    duplicate_.onClick = [this] { dispatch(interaction_.duplicateCommand(snapshot_)); };
    delete_.onClick = [this] { dispatch(interaction_.deleteCommand()); };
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
    rulerMode_.setSelectedId(1);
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
    dispatch(commands::EditMarker{{frame, std::move(name)}});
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
               safe->application_.transport().playback == transport::PlaybackState::stopped;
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
                if (available()) safe->dispatch(commands::EditMarker{m, true});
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
    snapshot_ = application_.timelineSnapshot();
    waveformRevision_ = application_.waveformCache().revision();
    interaction_.reconcile(snapshot_);
    transform_ = ui::timeline::CoordinateTransform{snapshot_.projectSampleRate,
        transform_.pixelsPerSecond(), resetViewport ? 0.0 : transform_.visibleStartSeconds()};
    if (resetViewport) verticalOffset_ = 0.0;
    updateScrollBars();
    repaint();
}

void TimelineComponent::setTransportState(const transport::TransportState& state) {
    transport_ = state;
    const auto editable = state.playback != transport::PlaybackState::playing;
    const bool stopped = state.playback == transport::PlaybackState::stopped;
    markers_.setEnabled(stopped);
    addMarker_.setEnabled(stopped);
    markerName_.setEnabled(stopped);
    split_.setEnabled(editable);
    duplicate_.setEnabled(editable);
    delete_.setEnabled(editable);
    updateSelectionActions();
    refreshModel(false);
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

void TimelineComponent::paint(juce::Graphics& g) {
    g.fillAll(juce::Colour{0xff17191d});
    g.setColour(juce::Colour{0xff252931});
    g.fillRect(0, 0, getWidth(), toolbarHeight);

    const auto viewport = viewportBounds();
    g.saveState();
    g.reduceClipRegion({0, toolbarHeight, getWidth() - scrollBarThickness,
                        getHeight() - toolbarHeight - scrollBarThickness});
    g.setColour(juce::Colour{0xff20242a});
    g.fillRect(headerWidth, toolbarHeight, viewport.getWidth(), rulerHeight);
    g.setColour(juce::Colour{0xff292d35});
    g.fillRect(0, toolbarHeight, headerWidth, rulerHeight);

    if (snapshot_.loop.prepared) {
        const auto left = static_cast<float>(headerWidth +
            transform_.preciseProjectFrameToX(
                snapshot_.loop.prepared->presentationStart().value));
        const auto right = static_cast<float>(headerWidth +
            transform_.preciseProjectFrameToX(
                snapshot_.loop.prepared->presentationEnd().value));
        const auto region = juce::Rectangle<float>{left,
            static_cast<float>(toolbarHeight), std::max(0.0F, right-left),
            static_cast<float>(getHeight()-toolbarHeight-scrollBarThickness)};
        g.setColour(snapshot_.loop.enabled ? juce::Colour{0x303dcc72}
                                          : juce::Colour{0x204b5968});
        g.fillRect(region);
        g.setColour(snapshot_.loop.enabled ? juce::Colour{0xff55d98a}
                                          : juce::Colour{0xff77818d});
        g.drawVerticalLine(static_cast<int>(std::round(left)),
                           static_cast<float>(toolbarHeight),
                           static_cast<float>(getHeight()-scrollBarThickness));
        g.drawVerticalLine(static_cast<int>(std::round(right)),
                           static_cast<float>(toolbarHeight),
                           static_cast<float>(getHeight()-scrollBarThickness));
        if (snapshot_.loop.startPosition && snapshot_.loop.endPosition) {
            const auto label = [](const musical::MusicalPosition& p) {
                return juce::String(p.bar.value + 1) + "|" +
                       juce::String(p.beat.value + 1) + "|" +
                       juce::String(p.tick.value);
            };
            g.setFont(juce::FontOptions{10.0F});
            g.drawText("Loop " + label(*snapshot_.loop.startPosition) + " - " +
                           label(*snapshot_.loop.endPosition),
                       static_cast<int>(left + 4), toolbarHeight,
                       std::max(1, static_cast<int>(right-left-8)), 14,
                       juce::Justification::centredLeft, true);
        }
    }

    const auto pixels = transform_.pixelsPerSecond();
    constexpr std::array<double, 12> intervals{0.1, 0.2, 0.5, 1.0, 2.0, 5.0,
                                               10.0, 20.0, 30.0, 60.0, 120.0, 300.0};
    auto tick = intervals.back();
    for (const auto candidate : intervals)
        if (candidate * pixels >= 72.0) { tick = candidate; break; }
    const auto first = std::floor(transform_.visibleStartSeconds() / tick) * tick;
    const auto visibleEnd = transform_.visibleStartSeconds() + viewport.getWidth() / pixels;
    g.setFont(juce::FontOptions{11.0F});
    if (rulerMode_.getSelectedId() == 3) {
        std::array<musical::GridLine, 512> lines;
        const auto& map = application_.musicalTime(); // UI-thread query; no copied events
        const auto rate = snapshot_.projectSampleRate.hertz();
        const auto frame = timeline::ProjectFramePosition{static_cast<std::int64_t>(transform_.visibleStartSeconds() * rate)};
        const auto bpm = map.tempoAt(frame);
        const auto signature = map.timeSignatureAt(frame);
        const auto beatPixels = bpm && signature ? pixels * 60.0 / bpm.value.value * 4 / signature.value.denominator : 0;
        const musical::GridSubdivision density = beatPixels < 32 ? musical::GridSubdivision{musical::GridKind::bars, 1} :
            beatPixels < 160 ? musical::GridSubdivision{musical::GridKind::beats, 1} :
                              musical::GridSubdivision{musical::GridKind::subdivisions, 4};
        const auto result = map.enumerateGridLines({transform_.visibleStartSeconds() * rate}, {visibleEnd * rate}, density, lines);
        float lastLabel = -1000;
        for (std::size_t n = 0; n < result.count; ++n) {
            const auto& line = lines[n];
            const auto x = static_cast<float>(headerWidth + transform_.preciseProjectFrameToX(line.frame.value));
            g.setColour(juce::Colours::white.withAlpha(line.barStart ? 0.35F : 0.12F));
            g.drawVerticalLine(static_cast<int>(std::round(x)), toolbarHeight + 17.0F,
                               static_cast<float>(getHeight() - scrollBarThickness));
            if (x - lastLabel >= 45) {
                g.setColour(juce::Colours::white.withAlpha(0.75F));
                g.drawText(juce::String(line.position.bar.value + 1) + "|" + juce::String(line.position.beat.value + 1),
                    static_cast<int>(x + 3), toolbarHeight, 80, 17, juce::Justification::centredLeft);
                lastLabel = x;
            }
        }
    } else for (auto seconds = std::max(0.0, first); seconds <= visibleEnd + tick; seconds += tick) {
        if (seconds + tick <= seconds) break; // avoid stalling at extreme sample/rate ratios
        const auto x = static_cast<float>(headerWidth +
            (seconds - transform_.visibleStartSeconds()) * pixels);
        g.setColour(juce::Colours::white.withAlpha(0.22F));
        g.drawVerticalLine(static_cast<int>(std::round(x)), static_cast<float>(toolbarHeight + 17),
                           static_cast<float>(getHeight() - scrollBarThickness));
        g.setColour(juce::Colours::white.withAlpha(0.75F));
        g.drawText(rulerMode_.getSelectedId() == 2 ?
                   juce::String(static_cast<juce::int64>(std::llround(seconds * snapshot_.projectSampleRate.hertz()))) :
                   juce::String(seconds, tick < 1.0 ? 1 : 0) + " s",
                   static_cast<int>(x + 3), toolbarHeight, 58, 17,
                   juce::Justification::centredLeft);
    }

    for (std::size_t track = 0; track < snapshot_.tracks.size(); ++track) {
        const auto y = toolbarHeight + rulerHeight + static_cast<int>(track * laneHeight - verticalOffset_);
        if (y + laneHeight < viewport.getY() || y > viewport.getBottom()) continue;
        g.setColour(track % 2 == 0 ? juce::Colour{0xff252a31} : juce::Colour{0xff21262c});
        g.fillRect(0, y, getWidth() - scrollBarThickness, laneHeight);
        if (interaction_.selectedTrack() &&
            *interaction_.selectedTrack() == snapshot_.tracks[track].id) {
            g.setColour(juce::Colour{0x303f8fd2});
            g.fillRect(0, y, headerWidth, laneHeight);
        }
        g.setColour(juce::Colour{0xff343b45});
        g.drawHorizontalLine(y + laneHeight - 1, 0.0F, static_cast<float>(getWidth()));
        g.setColour(juce::Colours::white.withAlpha(0.88F));
        g.setFont(juce::FontOptions{13.0F});
        const auto& lane=snapshot_.tracks[track];
        const bool first=application_.armedTrack()==lane.id;
        const bool second=application_.secondArmedTrack()==lane.id;
        g.drawText(juce::String(static_cast<int>(track + 1)) + "  " +
                       juce::String(snapshot_.tracks[track].name),
                   8, y, headerWidth - 12, laneHeight-16, juce::Justification::centredLeft, true);
        g.setColour(first || second ? juce::Colour{0xffff8885} : juce::Colour{0xff9cacc1});
        g.setFont(juce::FontOptions{11.0F});
        const bool stereo=lane.layout==media::AudioChannelLayout::stereo;
        g.drawText(first ? (stereo?"REC   /   1 + 2":"REC   /   1") : second?"REC   /   2":stereo?"STEREO":"MONO",
                   8, y+laneHeight/2, headerWidth-12, 17, juce::Justification::centredLeft);
        for (const auto& clip : snapshot_.tracks[track].clips) {
            const auto bounds = clipBounds(track, clip);
            if (!bounds.intersects(viewport.toFloat())) continue; // linear ordered culling, no component tree
            const auto selected = interaction_.isSelected(clip.id);
            const auto* preview = interaction_.previewFor(clip.id);
            const auto invalidPreview = preview != nullptr &&
                !preview->validTarget;
            g.setColour(invalidPreview ? juce::Colour{0xffb94b4b} :
                        selected ? juce::Colour{0xffe5a84b} : juce::Colour{0xff4c87b9});
            g.fillRoundedRectangle(bounds, 4.0F);
            g.setColour(selected ? juce::Colours::white : juce::Colours::white.withAlpha(0.82F));
            g.drawRoundedRectangle(bounds, 4.0F, selected ? 2.0F : 1.0F);
            if (const auto waveform = application_.waveformCache().find(clip.source)) {
                auto sourceOffset = clip.sourceOffset;
                auto waveformDuration = clip.duration;
                if (preview != nullptr) {
                    sourceOffset = preview->sourceOffset;
                    waveformDuration = preview->duration;
                }
                const auto visibleLeft = std::max(bounds.getX(),
                                                  static_cast<float>(viewport.getX()));
                const auto visibleRight = std::min(bounds.getRight(),
                                                   static_cast<float>(viewport.getRight()));
                const auto width = static_cast<std::uint32_t>(
                    std::max(1.0F, std::ceil(bounds.getWidth())));
                const auto firstPixel = static_cast<std::uint32_t>(
                    std::max(0.0F, std::floor(visibleLeft - bounds.getX())));
                const auto pixelCount = static_cast<std::uint32_t>(
                    std::max(0.0F, std::ceil(visibleRight - visibleLeft)));
                g.setColour(juce::Colours::white.withAlpha(0.72F));
                ui::timeline::visitWaveformColumns(
                    *waveform, sourceOffset, waveformDuration,
                    snapshot_.projectSampleRate, width, firstPixel, pixelCount,
                    [&](const ui::timeline::WaveformColumn& column) noexcept {
                        const auto x = bounds.getX() + column.pixel;
                        if (waveform->channelCount == 1) {
                            const auto centre = bounds.getCentreY();
                            const auto scale = bounds.getHeight() * 0.40F;
                            g.drawVerticalLine(static_cast<int>(std::round(x)),
                                centre - column.channels[0].maximum * scale,
                                centre - column.channels[0].minimum * scale);
                        } else {
                            const auto half = bounds.getHeight() * 0.5F;
                            const auto scale = half * 0.38F;
                            for (std::uint32_t channel = 0; channel < 2; ++channel) {
                                const auto centre = bounds.getY() +
                                    half * (static_cast<float>(channel) + 0.5F);
                                g.drawVerticalLine(static_cast<int>(std::round(x)),
                                    centre - column.channels[channel].maximum * scale,
                                    centre - column.channels[channel].minimum * scale);
                            }
                        }
                    });
            } else if (bounds.getWidth() > 42.0F) {
                g.setColour(juce::Colours::white.withAlpha(0.35F));
                g.drawText("Waveform unavailable", bounds.toNearestInt().reduced(9, 2),
                           juce::Justification::centred, true);
            }
            if (clip.envelope.length>0 && bounds.getWidth()>1 && (!preview || preview->duration==clip.duration)) {
                const auto& env=clip.envelope;
                auto point=[&](double frame) {
                    const auto t=std::clamp(frame,0.0,clip.duration.value);
                    return juce::Point<float>{bounds.getX()+bounds.getWidth()*static_cast<float>(t/clip.duration.value),
                        bounds.getBottom()-std::min(env.at(t),1.0F)*(bounds.getHeight()-4)-2};
                };
                juce::Path line;
                line.startNewSubPath(point(0));
                const auto edge=[&](double start, double end) {
                    const int steps=env.startGain==env.endGain ? 1 : 16;
                    for (int i=1;i<=steps;++i) line.lineTo(point(start+(end-start)*i/steps-env.offset));
                };
                edge(0,env.fadeIn);
                line.lineTo(point(env.length-env.fadeOut-env.offset));
                edge(env.length-env.fadeOut,env.length);
                line.lineTo(point(clip.duration.value));
                g.setColour(juce::Colour{0xffffe283});
                g.strokePath(line,juce::PathStrokeType(1.7F));
            }
            g.setColour(juce::Colours::black.withAlpha(0.25F));
            g.fillRect(bounds.withWidth(std::min(7.0F, bounds.getWidth())));
            g.fillRect(bounds.withLeft(std::max(bounds.getX(), bounds.getRight() - 7.0F)));
            if (bounds.getWidth() > 26.0F) {
                const auto labelBounds = bounds.toNearestInt().reduced(9, 2)
                    .withHeight(17);
                g.setColour(juce::Colours::black.withAlpha(0.52F));
                g.fillRect(labelBounds.expanded(2, 0));
                g.setColour(juce::Colours::white);
                g.drawFittedText(clip.label, labelBounds,
                                 juce::Justification::centredLeft, 1);
            }
        }
    }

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
        g.drawVerticalLine(anchor, float(toolbarHeight + 16), float(viewport.getBottom()));
        g.setColour(juce::Colour{0xffffbf64});
        g.fillRect(anchor, toolbarHeight + 16, 3, 12);
        if (anchor < previousLabelEnd) continue;
        const int width = std::min(104, viewport.getRight() - anchor - 5);
        if (width < 18) continue;
        g.drawText(juce::String(m.name), anchor + 5, toolbarHeight + 15,
                   width, 13, juce::Justification::centredLeft, true);
        previousLabelEnd = anchor + width + 8;
    }

    const auto playheadX = static_cast<float>(headerWidth +
        transform_.projectFrameToX(transport_.position));
    if (playheadX >= headerWidth && playheadX <= viewport.getRight()) {
        g.setColour(juce::Colour{0xffff554d});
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
    auto toolbar = getLocalBounds().removeFromTop(toolbarHeight).reduced(4, 3);
    markers_.setBounds(toolbar.removeFromLeft(110).reduced(1, 0));
    markerName_.setBounds(4, toolbarHeight + 1, headerWidth - 35, rulerHeight - 2);
    addMarker_.setBounds(headerWidth - 30, toolbarHeight + 1, 28, rulerHeight - 2);
    zoomOut_.setBounds(toolbar.removeFromLeft(30));
    zoomIn_.setBounds(toolbar.removeFromLeft(30));
    shorter_.setBounds(toolbar.removeFromLeft(36));
    taller_.setBounds(toolbar.removeFromLeft(36));
    toolbar.removeFromLeft(6);
    split_.setBounds(toolbar.removeFromLeft(130));
    duplicate_.setBounds(toolbar.removeFromLeft(95));
    delete_.setBounds(toolbar.removeFromLeft(75));
    snap_.setBounds(toolbar.removeFromLeft(105));
    setLoopFromSelection_.setBounds(toolbar.removeFromLeft(190));
    rulerMode_.setBounds(toolbar.removeFromLeft(119));
    gain_.setBounds(toolbar.removeFromLeft(111));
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

void TimelineComponent::updateSelectionActions() noexcept {
    setLoopFromSelection_.setEnabled(
        transport_.playback == transport::PlaybackState::stopped &&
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
    repaint();
    if (commandCompleted) commandCompleted(result);
}

void TimelineComponent::mouseDown(const juce::MouseEvent& event) {
    grabKeyboardFocus();
    if (transport_.playback == transport::PlaybackState::playing) return;
    if (event.position.y >= toolbarHeight &&
        event.position.y < toolbarHeight + rulerHeight &&
        event.position.x >= headerWidth &&
        event.position.x <= viewportBounds().getRight()) {
        interaction_.beginTimeSelection(
            supportedFrameAtX(event.position.x), snapshot_,
            application_.musicalTime(), snapToleranceFrames());
        return;
    }
    const auto hit = timelineHitTest(event.position);
    if (!hit.clip) {
        const auto track = ui::timeline::TimelineInteraction::trackAtVerticalPosition(
            snapshot_, event.position.y, toolbarHeight + rulerHeight,
            laneHeight, verticalOffset_);
        if (track && event.position.x < headerWidth)
            interaction_.selectTrack(track);
        else {
            interaction_.selectTrack({});
            interaction_.clearTimeSelection();
            updateSelectionActions();
        }
        repaint();
        return;
    }
    if (event.mods.isCommandDown() || event.mods.isCtrlDown()) {
        interaction_.toggleClip(hit.track->id, hit.clip->id);
        repaint();
        return;
    }
    interaction_.selectClip(hit.track->id, hit.clip->id);
    if (hit.kind == GestureKind::move) {
        static_cast<void>(interaction_.beginMoveGesture(
            snapshot_, *hit.track, *hit.clip,
            event.position.x - headerWidth));
    } else if (interaction_.selections().size() == 1) {
        static_cast<void>(interaction_.beginGesture(
            hit.kind, snapshot_, *hit.track, *hit.clip,
            event.position.x - headerWidth));
    }
    repaint();
}
void TimelineComponent::mouseDrag(const juce::MouseEvent& event) {
    if (transport_.playback == transport::PlaybackState::playing) return;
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
                               snapshot_, target, application_.musicalTime(),
                               snapToleranceFrames());
    repaint();
}
void TimelineComponent::mouseUp(const juce::MouseEvent& event) {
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
    dispatch(interaction_.endGesture());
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
    if (key.getKeyCode() == juce::KeyPress::spaceKey) {
        dispatch(transport_.playback == transport::PlaybackState::playing
                     ? std::optional<commands::Command>{commands::Pause{}}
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
        dispatch(key.getModifiers().isShiftDown() ? std::optional<commands::Command>{commands::Redo{}}
                                                  : std::optional<commands::Command>{commands::Undo{}});
        return true;
    }
    if (key.getModifiers().isCommandDown() && key.getKeyCode() == 'D') {
        dispatch(interaction_.duplicateCommand(snapshot_)); return true;
    }
    if (key.getKeyCode() == juce::KeyPress::deleteKey || key.getKeyCode() == juce::KeyPress::backspaceKey) {
        dispatch(interaction_.deleteCommand()); return true;
    }
    if (!key.getModifiers().isCommandDown() && (key.getTextCharacter() == 's' || key.getTextCharacter() == 'S')) {
        dispatch(interaction_.splitCommand(snapshot_, transport_.position)); return true;
    }
    return false;
}
void TimelineComponent::scrollBarMoved(juce::ScrollBar* bar, double start) {
    if (bar == &horizontal_) transform_.setVisibleStartSeconds(start);
    else if (bar == &vertical_) verticalOffset_ = std::max(0.0, start);
    repaint();
}
} // namespace vitadaw::platform::juce_adapter
