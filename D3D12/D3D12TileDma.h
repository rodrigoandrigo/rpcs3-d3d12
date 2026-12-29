#pragma once
#include <algorithm>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace d3d12
{
    // Physical offsets address concatenated tile snapshots, not guest virtual addresses.
    struct tile_dma_run
    {
        uint32_t physical = 0, packed = 0, length = 0;
    };

    struct tile_dma_layout
    {
        uint32_t physical_bytes = 0, packed_bytes = 0;
        std::vector<tile_dma_run> runs;
    };

    inline void validate_tile_dma(const tile_dma_layout& layout)
    {
        constexpr uint64_t limit = 512ull * 1024 * 1024;
        if (!layout.physical_bytes || !layout.packed_bytes || layout.physical_bytes > limit ||
            layout.packed_bytes > limit || layout.runs.empty() || layout.runs.size() > 1024 * 1024)
            throw std::invalid_argument("Invalid GPU tile DMA dimensions");
        auto sorted = layout.runs;
        for (const auto& run : sorted)
            if (!run.length || uint64_t(run.physical) + run.length > layout.physical_bytes ||
                uint64_t(run.packed) + run.length > layout.packed_bytes)
                throw std::invalid_argument("GPU tile DMA run outside buffer");
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b){return a.physical < b.physical;});
        uint64_t end = 0;
        for (const auto& run : sorted)
        {
            if (run.physical < end) throw std::invalid_argument("Overlapping physical GPU tile DMA runs");
            end = uint64_t(run.physical) + run.length;
        }
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b){return a.packed < b.packed;});
        end = 0;
        for (const auto& run : sorted)
        {
            if (run.packed != end) throw std::invalid_argument("Incomplete or overlapping packed GPU tile DMA runs");
            end += run.length;
        }
        if (end != layout.packed_bytes) throw std::invalid_argument("Incomplete GPU tile DMA payload");
    }
}
