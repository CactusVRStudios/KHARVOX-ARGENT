#pragma once
#include <cstdint>
#include <stdexcept>
#include <vector>
namespace argent::sfs {
// Splices the current frame's uniform-slot offset into a vkCmdBindDescriptorSets
// call's dynamic offsets, as the LAST dynamic offset of each set.
//
// This only works because createLayout() always reserves the HIGHEST binding
// number in the layout for our injected slot binding, and the Vulkan spec
// orders pDynamicOffsets by ascending binding number within each set: no
// matter how many dynamic bindings the game's own layout already has, or what
// numbers they use, ours is always last. If createLayout ever picks a lower
// number instead, this ordering assumption breaks silently.
//
// bindSets() is the single most frequently called hook in the engine (one
// call per descriptor-set bind, which can run into the millions of calls in
// a busy scene), so this writes into caller-owned, reused buffers instead of
// allocating and returning fresh vectors: `setAt(j)` must return the SAME
// std::vector<uint32_t>& across calls for a given logical slot (e.g. a cached
// per-command-buffer, per-descriptor-set-index entry) so its capacity settles
// and stops reallocating; `augmented` must likewise be a buffer the caller
// keeps and reuses (e.g. thread_local) across calls, not a local created
// fresh each time. An earlier version of this returned fresh vectors by
// value and roughly quadrupled bindSets' per-call cost - measured directly,
// not theoretical - because every call paid for a handful of fresh heap
// allocations regardless of scene complexity.
template<class SetAt>
inline void spliceFrameSlotOffset(
    const uint32_t* totalDynamicCounts, uint32_t setCount,
    const uint32_t* dynamic, uint32_t dynamicCount, uint32_t frameSlotOffset,
    SetAt setAt, std::vector<uint32_t>& augmented) {
    augmented.clear();
    uint32_t cursor = 0;
    for (uint32_t j = 0; j < setCount; ++j) {
        const auto total = totalDynamicCounts[j];
        const auto own = total ? total - 1 : 0;
        if (own > dynamicCount - cursor) throw std::runtime_error("SFS dynamic descriptor offset mismatch");
        auto& set = setAt(j);
        set.clear();
        if (own) set.assign(dynamic + cursor, dynamic + cursor + own);
        set.push_back(frameSlotOffset);
        augmented.insert(augmented.end(), set.begin(), set.end());
        cursor += own;
    }
    if (cursor != dynamicCount) throw std::runtime_error("SFS unexpected dynamic descriptor offsets");
}
}
