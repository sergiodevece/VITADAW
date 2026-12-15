#pragma once
#include "vitadaw/project/ProjectState.h"
#include <variant>

namespace vitadaw::history {

// Only the changed chain, or the routing model, is retained. Media, audio
// buffers and runtime processors are never referenced by these snapshots.
struct InsertEdit {
    processors::InsertTarget target;
    processors::InsertChain before, after;
};
struct RoutingEdit {
    routing::RoutingState::DocumentData before, after;
};
using InsertHistory = std::shared_ptr<const InsertEdit>;
using RoutingHistory = std::shared_ptr<const RoutingEdit>;

// Only values and strong IDs cross history. The gesture and command key have
// process-local meaning and are not serialized into the session.
template <class Target, class State>
struct MixDelta {
    Target target;
    State before, after;
};
struct ParameterTarget {
    processors::ProcessorInstanceId processor;
    processors::ParameterId parameter;
    bool operator==(const ParameterTarget&) const = default;
};
struct MixEdit {
    std::uint64_t gesture;
    std::size_t control;
    std::variant<MixDelta<tracks::TrackId, mixer::TrackMixState>,
                 MixDelta<routing::BusId, mixer::BusMixState>,
                 MixDelta<routing::SendId, mixer::SendMixState>,
                 MixDelta<processors::MasterTarget, mixer::MasterMixState>,
                 MixDelta<processors::ProcessorInstanceId, bool>,
                 MixDelta<ParameterTarget, float>> delta;

    [[nodiscard]] bool apply(project::ProjectState&, bool forward) const noexcept;
    [[nodiscard]] bool unchanged() const noexcept;
    // Update the starting value in a disposable/staged edit only.
    [[nodiscard]] bool extendFrom(const MixEdit& prior) noexcept;
};

} // namespace vitadaw::history
