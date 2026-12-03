#include "../src/sfs/FrameParamBinding.h"
#include <iostream>
#include <stdexcept>
#include <vector>
using namespace argent::sfs;
void check(bool condition, const char* name) { if (!condition) throw std::runtime_error(name); }
// Mirrors how bindSets() calls this: persistent per-set buffers reused across
// calls, looked up by index, plus one persistent augmented buffer.
struct Sets {
    std::vector<std::vector<uint32_t>> sets;
    explicit Sets(uint32_t count) : sets(count) {}
    std::vector<uint32_t>& operator[](uint32_t j) { return sets[j]; }
};
int main() { try {
    std::vector<uint32_t> augmented;
    // One set, the game has no dynamic bindings of its own: our slot offset
    // is the only entry.
    {
        const uint32_t totals[]{1};
        Sets sets(1);
        spliceFrameSlotOffset(totals, 1, nullptr, 0, 512, [&](uint32_t j) -> std::vector<uint32_t>& { return sets[j]; }, augmented);
        check(augmented.size() == 1 && augmented[0] == 512, "bare slot offset missing");
        check(sets[0].size() == 1 && sets[0][0] == 512, "cached per-set offsets wrong");
    }
    // One set, the game has two dynamic bindings of its own: ours must come
    // after both, not before or between them.
    {
        const uint32_t totals[]{3};
        const uint32_t dynamic[]{10, 20};
        Sets sets(1);
        spliceFrameSlotOffset(totals, 1, dynamic, 2, 512, [&](uint32_t j) -> std::vector<uint32_t>& { return sets[j]; }, augmented);
        check((augmented == std::vector<uint32_t>{10, 20, 512}), "game offsets or ordering corrupted");
        check((sets[0] == std::vector<uint32_t>{10, 20, 512}), "cached per-set offsets wrong");
    }
    // Three sets with mixed counts (0, 1, 2 of the game's own), bound in one
    // call: each set's own offsets plus our slot offset must stay grouped
    // with the right set, in order, not flattened incorrectly.
    {
        const uint32_t totals[]{1, 2, 3};
        const uint32_t dynamic[]{7, 8, 9};
        Sets sets(3);
        spliceFrameSlotOffset(totals, 3, dynamic, 3, 99, [&](uint32_t j) -> std::vector<uint32_t>& { return sets[j]; }, augmented);
        check((augmented == std::vector<uint32_t>{99, 7, 99, 8, 9, 99}), "multi-set splice order wrong");
        check((sets[0] == std::vector<uint32_t>{99}), "set 0 cache wrong");
        check((sets[1] == std::vector<uint32_t>{7, 99}), "set 1 cache wrong");
        check((sets[2] == std::vector<uint32_t>{8, 9, 99}), "set 2 cache wrong");
    }
    // Reused buffers (same Sets, same augmented) across repeated calls must
    // not leak stale entries from a previous, larger call into a smaller one -
    // this is exactly the steady-state hot path bindSets() relies on.
    {
        Sets sets(2);
        const uint32_t firstTotals[]{3, 2};
        const uint32_t firstDynamic[]{1, 2, 3};
        spliceFrameSlotOffset(firstTotals, 2, firstDynamic, 3, 7, [&](uint32_t j) -> std::vector<uint32_t>& { return sets[j]; }, augmented);
        check((augmented == std::vector<uint32_t>{1, 2, 7, 3, 7}), "first reused-buffer call wrong");
        const uint32_t secondTotals[]{1, 1};
        spliceFrameSlotOffset(secondTotals, 2, nullptr, 0, 8, [&](uint32_t j) -> std::vector<uint32_t>& { return sets[j]; }, augmented);
        check((augmented == std::vector<uint32_t>{8, 8}), "stale entries leaked into a smaller reused call");
        check((sets[0] == std::vector<uint32_t>{8}) && (sets[1] == std::vector<uint32_t>{8}), "stale per-set entries leaked on reuse");
    }
    // The caller supplied fewer offsets than the tracked layout says it
    // should have: a corrupted/mismatched layout, must be rejected rather
    // than silently reading past the end of the caller's array.
    {
        bool threw = false;
        const uint32_t totals[]{3};
        const uint32_t dynamic[]{1};
        Sets sets(1);
        try { spliceFrameSlotOffset(totals, 1, dynamic, 1, 0, [&](uint32_t j) -> std::vector<uint32_t>& { return sets[j]; }, augmented); }
        catch (const std::exception&) { threw = true; }
        check(threw, "short dynamic array was not rejected");
    }
    // The caller supplied more offsets than the tracked layout says it
    // should have: leftover offsets must be rejected, not silently dropped.
    {
        bool threw = false;
        const uint32_t totals[]{1};
        const uint32_t dynamic[]{1, 2};
        Sets sets(1);
        try { spliceFrameSlotOffset(totals, 1, dynamic, 2, 0, [&](uint32_t j) -> std::vector<uint32_t>& { return sets[j]; }, augmented); }
        catch (const std::exception&) { threw = true; }
        check(threw, "leftover dynamic offsets were not rejected");
    }
    std::cout << "Frame param binding tests passed\n";
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; } }
