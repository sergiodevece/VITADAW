#pragma once
#include "vitadaw/processors/InsertTarget.h"

#include <array>
#include <optional>
#include <span>

namespace vitadaw::platform::juce_adapter::console {

// Product policy for additions from a channel. Neither the file format nor
// the number of addressable legacy instances is tied to this threshold.
[[nodiscard]] constexpr bool canAddInsert(std::size_t count) noexcept { return count < 8; }

[[nodiscard]] inline std::optional<std::size_t> insertIndex(
        const processors::InsertChain& chain, processors::ProcessorInstanceId id) noexcept {
    if (id.isValid())
        for (std::size_t i=0; i<chain.processors.size(); ++i)
            if (chain.processors[i].id==id) return i;
    return {};
}

[[nodiscard]] inline std::optional<std::size_t> moveIndex(
        const processors::InsertChain& chain, processors::ProcessorInstanceId id, int step) noexcept {
    if (const auto i=insertIndex(chain,id)) {
        if (step==-1 && *i>0) return *i-1;
        if (step==1 && *i+1<chain.processors.size()) return *i+1;
    }
    return {};
}

struct SendBank {
    static constexpr std::size_t width = 4;
    std::array<routing::SendId,width> ids{};
    std::size_t page{}, count{};
    [[nodiscard]] std::size_t pages() const noexcept { return (count+width-1)/width; }
};

inline bool isSourceOf(const processors::InsertTarget& target, const routing::SendRoute& send) {
    return std::visit([&](auto id){return target==processors::InsertTarget{id};},send.source);
}

// No retained model pointers. A bank is a view into the ordered routing list.
// Clamp only when a route disappears (including undo of a newly added route).
[[nodiscard]] inline SendBank sendBank(std::span<const routing::SendRoute> sends,
                                       processors::InsertTarget target, std::size_t page) {
    SendBank result;
    result.page=page;
    for (const auto& send:sends) if(isSourceOf(target,send)) {
        if (result.count/SendBank::width==page)
            result.ids[result.count%SendBank::width]=send.id;
        ++result.count;
    }
    if (page>0 && page>=result.pages())
        return sendBank(sends,target,result.count==0 ? 0 : result.pages()-1);
    return result;
}

} // namespace vitadaw::platform::juce_adapter::console
