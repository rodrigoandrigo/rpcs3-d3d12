#pragma once
#include <cstdint>
#include <algorithm>
#include <array>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace d3d12
{
enum class guest_protection : unsigned { writable, readonly, inaccessible };

// One arbiter for surface and texture protection. Removing a texture watch
// cannot make a dirty GPU surface readable/writable through an overlapping page.
class guest_pages
{
    struct watch { std::uint64_t begin, end; guest_protection protection; bool surface; };
    std::mutex mutex;
    std::unordered_map<std::uint64_t, watch> watches;
    std::function<void(std::uint32_t, std::uint64_t, guest_protection)> apply;
    void refresh(std::uint64_t begin, std::uint64_t end)
    {
        // Sweep watch boundaries instead of testing every page against every
        // watch. All boundaries are page aligned; the strongest overlapping
        // protection remains authoritative, including writable gaps.
        struct event { std::uint64_t position; unsigned mode; int delta; };
        std::vector<event> events;
        events.reserve(watches.size() * 2 + 1);
        for (const auto& [key, entry] : watches)
        {
            const auto first = (std::max)(begin, entry.begin);
            const auto last = (std::min)(end, entry.end);
            if (first < last && entry.protection != guest_protection::writable)
            {
                events.push_back({first, unsigned(entry.protection), 1});
                events.push_back({last, unsigned(entry.protection), -1});
            }
        }
        events.push_back({end, 0, 0});
        std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.position < b.position; });
        std::array<int, 3> active{};
        auto run_begin = begin;
        auto run_protection = guest_protection::writable;
        for (std::size_t i = 0; i < events.size();)
        {
            const auto position = events[i].position;
            do { active[events[i].mode] += events[i].delta; ++i; }
            while (i < events.size() && events[i].position == position);
            if (position == end) break;
            const auto protection = active[2] ? guest_protection::inaccessible
                : active[1] ? guest_protection::readonly : guest_protection::writable;
            if (protection != run_protection)
            {
                if (position > run_begin) apply(static_cast<std::uint32_t>(run_begin), position - run_begin, run_protection);
                run_begin = position;
                run_protection = protection;
            }
        }
        if (end > run_begin) apply(static_cast<std::uint32_t>(run_begin), end - run_begin, run_protection);
    }
public:
    explicit guest_pages(std::function<void(std::uint32_t, std::uint64_t, guest_protection)> callback) : apply(std::move(callback)) {}
    void set(std::uint64_t key, std::uint32_t address, std::uint64_t size, guest_protection protection, bool surface)
    {
        if (!size || size > (1ull << 32) - address) throw std::invalid_argument("Invalid guest protection range");
        const auto begin = std::uint64_t(address & ~4095u);
        const auto end = (std::uint64_t(address) + size + 4095) & ~4095ull;
        std::lock_guard lock(mutex);
        auto old = watches.find(key);
        std::uint64_t old_begin = begin, old_end = end;
        if (old != watches.end())
        {
            if (old->second.begin == begin && old->second.end == end &&
                old->second.protection == protection && old->second.surface == surface) return;
            old_begin = old->second.begin; old_end = old->second.end;
        }
        watches[key] = {begin, end, protection, surface};
        refresh(old_begin, old_end);
        if (begin != old_begin || end != old_end) refresh(begin, end);
    }
    void remove(std::uint64_t key)
    {
        std::lock_guard lock(mutex);
        const auto found = watches.find(key);
        if (found == watches.end()) return;
        const auto range = found->second;
        watches.erase(found);
        refresh(range.begin, range.end);
    }
    std::vector<std::uint64_t> surface_hits(std::uint32_t address, std::uint32_t size)
    {
        std::lock_guard lock(mutex);
        std::vector<std::uint64_t> result;
        const auto end = std::uint64_t(address) + size;
        for (const auto& [key, entry] : watches)
            if (entry.surface && size && entry.begin < end && entry.end > address) result.push_back(key);
        return result;
    }
    void clear()
    {
        std::lock_guard lock(mutex);
        auto old = std::move(watches);
        watches.clear();
        for (const auto& [key, entry] : old) refresh(entry.begin, entry.end);
    }
};
}
