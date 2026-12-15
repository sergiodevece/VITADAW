#pragma once

#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include "vitadaw/ui/timeline/WaveformView.h"
#include "vitadaw/platform/juce/AutomationLane.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>

namespace vitadaw::platform::juce_adapter {

class TimelineComponent final : public juce::Component, public juce::SettableTooltipClient,
                                private juce::ScrollBar::Listener {
public:
    TimelineComponent(commands::ICommandDispatcher&,
                      const application::DawApplication&);
    std::function<void(const commands::CommandResult&)> commandCompleted;

    std::function<void()> selectionChanged;
    std::function<void(tracks::TrackId)> openMidiEditor;
    void selectTrack(tracks::TrackId);
    void selectAddedTrack(std::optional<tracks::TrackId> after);
    void fitSession();
    [[nodiscard]] const ui::timeline::ClipSnapshot* selectedRegion() const noexcept { return selectedClip(); }
    [[nodiscard]] std::optional<ui::timeline::TimeSelection> selectedTimeRange() const noexcept {
        return interaction_.timeSelection();
    }
    void mouseMove(const juce::MouseEvent&) override;
    void refreshModel(bool resetViewport = false);
    void setTransportState(const transport::TransportState&);
    void stopCommandCompleted(const transport::TransportState& before,
                              const commands::CommandResult&);
    void paint(juce::Graphics&) override;
    void resized() override;
    void mouseDown(const juce::MouseEvent&) override;
    void mouseDrag(const juce::MouseEvent&) override;
    void mouseUp(const juce::MouseEvent&) override;
    void mouseWheelMove(const juce::MouseEvent&,
                        const juce::MouseWheelDetails&) override;
    bool keyPressed(const juce::KeyPress&) override;
    [[nodiscard]] std::optional<tracks::TrackId> selectedTrackId() const noexcept {
        return interaction_.selectedTrack();
    }

private:
    struct Hit { const ui::timeline::TrackSnapshot* track{};
                 const ui::timeline::ClipSnapshot* clip{};
                 ui::timeline::GestureKind kind{ui::timeline::GestureKind::none}; };
    static constexpr int headerWidth = 214;
    static constexpr int toolbarHeight = 34;
    static constexpr int rulerHeight = 36;
    int laneHeight{98};
    static constexpr int scrollBarThickness = 13;

    [[nodiscard]] juce::Rectangle<int> viewportBounds() const noexcept;
    [[nodiscard]] Hit timelineHitTest(juce::Point<float>) const noexcept;
    [[nodiscard]] juce::Rectangle<float> clipBounds(
        std::size_t trackIndex, const ui::timeline::ClipSnapshot&) const noexcept;
    [[nodiscard]] const ui::timeline::ClipSnapshot* selectedClip() const noexcept;
    void headerMenu(tracks::TrackId);
    void regionMenu();
    void beginRename(tracks::TrackId);
    void endRename(bool commit);
    void focusSelectedRegion();
    void notifySelection();
    void copyRegions();
    void pasteRegions();
    void paintHeader(juce::Graphics&, std::size_t, int, const mixer::MeterSnapshot&);
    // Presentation only. Never copy plugin state or prepare an instrument to draw notes.
    struct MidiLane {
        struct Note { double start, end; int key, velocity; };
        std::vector<Note> notes;
        std::vector<double> controls;
        double start{}, end{};
        int low{127}, high{};
        [[nodiscard]] bool empty() const noexcept { return notes.empty() && controls.empty(); }
    };
    [[nodiscard]] const MidiLane& midiLane(std::size_t, const midi::Region&);
    [[nodiscard]] juce::Rectangle<float> midiBounds(std::size_t, const MidiLane&) const noexcept;
    [[nodiscard]] std::optional<tracks::TrackId> midiAt(juce::Point<int>);
    void paintMidi(juce::Graphics&, std::size_t, const tracks::AudioTrack&);
    void editMidi(tracks::TrackId);
    [[nodiscard]] int trackIndexAt(int y) const noexcept;
    enum class HeaderAction { mute, solo, primary, secondary, monitor, polarity, options,
                              name, volumeCurve, panCurve, none };
    [[nodiscard]] juce::Rectangle<int> headerButton(HeaderAction, int y, bool stereo = false) const noexcept;
    [[nodiscard]] HeaderAction headerActionAt(juce::Point<int>) const noexcept;
    void togglePolarity(tracks::TrackId);
    void toggleCurve(tracks::TrackId, bool pan);
    void updateCurveBounds();
    [[nodiscard]] bool canArm() const noexcept;
    [[nodiscard]] bool canArmSecond(tracks::TrackId) const noexcept;
    void showMarkers();
    void addMarker();
    void updateScrollBars();
    void setZoom(double, double anchorX);
    [[nodiscard]] bool editable(ui::timeline::TimelineEdit kind =
                                  ui::timeline::TimelineEdit::arrangement) const noexcept;
    void cancelEdit();
    void dispatchEdit(std::optional<commands::Command>,
                      ui::timeline::TimelineEdit kind = ui::timeline::TimelineEdit::arrangement);
    void dispatch(std::optional<commands::Command>);
    [[nodiscard]] std::int64_t snapToleranceFrames() const noexcept;
    [[nodiscard]] timeline::ProjectFramePosition supportedFrameAtX(
        float componentX) const noexcept;
    void updateSelectionActions() noexcept;
    void scrollBarMoved(juce::ScrollBar*, double) override;

    commands::ICommandDispatcher& dispatcher_;
    const application::DawApplication& application_;
    ui::timeline::TimelineSnapshot snapshot_;
    std::vector<std::optional<MidiLane>> midiLanes_;
    ui::timeline::TimelineInteraction interaction_;
    ui::timeline::CoordinateTransform transform_;
    transport::TransportState transport_;
    // Crop a partially scrolled lane without rescaling its vertical axis.
    juce::Component curveViewport_;
    AutomationLane curve_{dispatcher_,application_,AutomationLane::Placement::arrange};
    std::optional<tracks::TrackId> curveTrack_;
    bool curvePan_{};
    double verticalOffset_{};
    std::uint64_t waveformRevision_{};
    juce::ScrollBar horizontal_{false};
    juce::ScrollBar vertical_{true};
    juce::TextEditor rename_;
    std::optional<tracks::TrackId> renaming_;
    std::uint64_t renameRevision_{};
    std::optional<tracks::TrackId> reordering_;
    int reorderTarget_{-1};
    std::optional<juce::Rectangle<int>> marquee_;
    struct CopiedRegion {
        tracks::TrackId track;
        ui::timeline::ClipSnapshot region;
    };
    std::vector<CopiedRegion> clipboard_;
    struct Fade {
        clips::ClipId id;
        bool in;
        juce::Rectangle<float> bounds;
        double frames{};
    };
    std::optional<Fade> fade_;
    bool dragCopy_{};
    juce::TextButton fit_{"Fit"};
    juce::TextButton markers_{"Markers"}, addMarker_{"+"};
    juce::TextEditor markerName_;
    juce::TextButton gain_{"Fades"};
    juce::TextButton shorter_{"H-"}, taller_{"H+"};
    juce::TextButton zoomOut_{"-"}, zoomIn_{"+"};
    juce::TextButton split_{"Split"}, duplicate_{"Duplicate"}, delete_{"Delete"};
    juce::ToggleButton snap_{"Snap"};
    juce::TextButton setLoopFromSelection_{"Set cycle"};
    juce::ComboBox rulerMode_;
};

} // namespace vitadaw::platform::juce_adapter
