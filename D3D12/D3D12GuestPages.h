#pragma once
#include <cstdint>
#include <algorithm>
#include <array>
#include <functional>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <span>
#include <unordered_map>
#include <vector>

namespace d3d12
{
enum class guest_protection : unsigned { writable, readonly, inaccessible };

// One arbiter for surface and texture protection. Removing a texture watch
// cannot make a dirty GPU surface readable/writable through an overlapping page.
class guest_pages
{
public:
    struct range { std::uint32_t address; std::uint64_t size; };
    struct exclusive_surface_claim
    {
        std::uint64_t key;
        std::span<const range> ranges;
    };
private:
    struct interval
    {
        std::uint64_t begin, end; // page-aligned, half-open
        bool operator==(const interval&) const = default;
    };
    struct watch
    {
        interval first;
        guest_protection protection;
        bool surface;
        std::vector<interval> additional;
        bool exclusive = false;
        bool operator==(const watch&) const = default;

        template <typename F>
        void visit(F&& fn) const
        {
            fn(first);
            for (const auto& page : additional)
                fn(page);
        }
    };
    static interval align(range input)
    {
        if (!input.size || input.size > (1ull << 32) - input.address)
            throw std::invalid_argument("Invalid guest protection range");
        return {input.address & ~4095u, (std::uint64_t(input.address) + input.size + 4095) & ~4095ull};
    }
    mutable std::mutex mutex;
    std::unordered_map<std::uint64_t, watch> watches;
    std::size_t exclusive_count = 0;
    struct indexed_surface {std::uint64_t begin,end,key,prefix_end;};
    mutable std::vector<indexed_surface> surface_index;
    mutable bool surface_index_dirty=true;
    void index_surfaces() const
    {
        if(!surface_index_dirty)return;
        std::vector<indexed_surface> next;
        for(const auto& [key,entry]:watches)
            if(entry.surface)entry.visit([&](interval p){next.push_back({p.begin,p.end,key,0});});
        std::sort(next.begin(),next.end(),[](const auto& a,const auto& b){return a.begin<b.begin;});
        std::uint64_t end=0;
        for(auto& entry:next){end=(std::max)(end,entry.end);entry.prefix_end=end;}
        surface_index=std::move(next);surface_index_dirty=false;
    }

    std::function<void(std::uint32_t, std::uint64_t, guest_protection)> apply;
    template <typename F>
    void visit_protection_runs(std::uint64_t begin, std::uint64_t end, F&& visit) const
    {
        // Sweep watch boundaries instead of testing every page against every
        // watch. All boundaries are page aligned; the strongest overlapping
        // protection remains authoritative, including writable gaps.
        struct event { std::uint64_t position; unsigned mode; int delta; };
        std::vector<event> events;
        events.reserve(watches.size() * 2 + 1);
        for (const auto& [key, entry] : watches)
        {
            if (entry.protection == guest_protection::writable)
                continue;
            entry.visit([&](interval page)
            {
                const auto first = (std::max)(begin, page.begin);
                const auto last = (std::min)(end, page.end);
                if (first < last)
                {
                    events.push_back({first, unsigned(entry.protection), 1});
                    events.push_back({last, unsigned(entry.protection), -1});
                }
            });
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
                if (position > run_begin) visit(static_cast<std::uint32_t>(run_begin), position - run_begin, run_protection);
                run_begin = position;
                run_protection = protection;
            }
        }
        if (end > run_begin) visit(static_cast<std::uint32_t>(run_begin), end - run_begin, run_protection);
    }

    void refresh(std::uint64_t begin, std::uint64_t end)
    {
        visit_protection_runs(begin, end, apply);
    }
    static bool intersects(const watch& a, const watch& b)
    {
        bool hit = false;
        a.visit([&](interval x)
        {
            if (!hit)
                b.visit([&](interval y) { hit |= x.begin < y.end && y.begin < x.end; });
        });
        return hit;
    }

    void replace_locked(std::uint64_t key, watch next)
    {
        const auto found = watches.find(key);
        if (found != watches.end() && found->second == next)
            return;

        // Protection-only changes do not change spatial ownership.
        if(found==watches.end() ? next.surface :
            (found->second.surface!=next.surface || ((next.surface || found->second.surface) &&
            (found->second.first!=next.first || found->second.additional!=next.additional))))
            surface_index_dirty=true;
        std::optional<watch> old;
        if (found != watches.end())
        {
            old = std::move(found->second);
            found->second = std::move(next);
        }
        else
            watches.emplace(key, std::move(next));
        const auto& installed = watches.at(key);
        // Apply the new footprint first, then recompute pages no
        // longer covered. The arbiter always sees the entire watch.
        installed.visit([&](interval page) { refresh(page.begin, page.end); });
        if (old)
            old->visit([&](interval page)
            {
                if (page == installed.first ||
                    std::find(installed.additional.begin(), installed.additional.end(), page) != installed.additional.end())
                    return;
                refresh(page.begin, page.end);
            });
    }
    void replace(std::uint64_t key, watch next)
    {
        std::lock_guard lock(mutex);
        if (const auto it = watches.find(key); it != watches.end() && it->second.exclusive)
            throw std::logic_error("Guest exclusive surface cannot be replaced as a shared watch");
        if (next.surface && exclusive_count)
            for (const auto& [other_key, entry] : watches)
                if (other_key != key && entry.exclusive && intersects(next, entry))
                    throw std::logic_error("Guest surface overlaps an exclusive surface watch");
        replace_locked(key, std::move(next));
    }

    static watch make_surface_watch(std::span<const range> ranges, guest_protection protection)
    {
        if (ranges.empty())
            throw std::invalid_argument("Empty guest surface protection");
        std::vector<interval> merged;
        merged.reserve(ranges.size());
        for (auto item : ranges)
            merged.push_back(align(item));
        std::sort(merged.begin(), merged.end(), [](auto a, auto b) { return a.begin < b.begin; });
        std::size_t written = 0;
        for (auto page : merged)
        {
            if (written && page.begin <= merged[written - 1].end)
                merged[written - 1].end = (std::max)(merged[written - 1].end, page.end);
            else
                merged[written++] = page;
        }
        merged.resize(written);
        const auto first = merged.front();
        merged.erase(merged.begin());
        return {first, protection, true, std::move(merged)};
    }
public:
    explicit guest_pages(std::function<void(std::uint32_t, std::uint64_t, guest_protection)> callback) : apply(std::move(callback)) {}
    void set(std::uint64_t key, std::uint32_t address, std::uint64_t size, guest_protection protection, bool surface)
    {
        replace(key, {align({address, size}), protection, surface, {}});
    }
    void set_surface_ranges(std::uint64_t key, std::span<const range> ranges, guest_protection protection)
    {
        replace(key, make_surface_watch(ranges, protection));
    }

    // Each page has at most one surface writer. Prepare every new watch
    // and store the prior protection changes before any page is changed.
    // Callers must publish matching renderer records before admission.
    bool try_claim_exclusive_surfaces(std::span<const exclusive_surface_claim> claims)
    {
        if (claims.empty() || claims.size() > 5)
            return false;
        decltype(watches) candidates;
        candidates.reserve(claims.size());
        for (const auto& claim : claims)
        {
            auto candidate = make_surface_watch(claim.ranges, guest_protection::readonly);
            candidate.exclusive = true;
            for (const auto& [_, earlier] : candidates)
                if (intersects(candidate, earlier))
                    return false;
            if (!candidates.emplace(claim.key, std::move(candidate)).second)
                return false;
        }

        std::lock_guard lock(mutex);
        std::vector<range> writable_runs;
        for (const auto& [key, candidate] : candidates)
        {
            if (watches.contains(key))
                return false;
            for (const auto& [_, entry] : watches)
                if (entry.surface && intersects(candidate, entry))
                    return false;
            candidate.visit([&](interval page)
            {
                visit_protection_runs(page.begin, page.end, [&](std::uint32_t address, std::uint64_t size,
                    guest_protection previous)
                {
                    // A readonly claim cannot lower a texture watch's
                    // current protection. Only writable runs change.
                    if (previous == guest_protection::writable)
                        writable_runs.push_back({address, size});
                });
            });
        }

        watches.reserve(watches.size() + candidates.size());
        watches.merge(candidates);
        surface_index_dirty=true;
        exclusive_count += claims.size();
        std::size_t attempted = 0;
        try
        {
            while (attempted < writable_runs.size())
            {
                const auto run = writable_runs[attempted++];
                apply(run.address, run.size, guest_protection::readonly);
            }
        }
        catch (...)
        {
            const auto failure = std::current_exception();
            for (const auto& claim : claims)
                watches.erase(claim.key);
            exclusive_count -= claims.size();
            // Protect may have changed part of the failing interval.
            // Try every prior interval even if another native call fails.
            while (attempted)
            {
                const auto run = writable_runs[--attempted];
                try { apply(run.address, run.size, guest_protection::writable); }
                catch (...) {} // Preserve the original native error.
            }
            std::rethrow_exception(failure);
        }
        return true;
    }

    bool try_claim_exclusive_surface(std::uint64_t key, std::span<const range> ranges)
    {
        const exclusive_surface_claim claim{key, ranges};
        return try_claim_exclusive_surfaces(std::span<const exclusive_surface_claim>(&claim, 1));
    }

    bool protect_exclusive_surface(std::uint64_t key, guest_protection mode)
    {
        if (mode == guest_protection::writable)
            return false;
        std::lock_guard lock(mutex);
        const auto it = watches.find(key);
        if (it == watches.end() || !it->second.exclusive)
            return false;
        if (it->second.protection != mode)
        {
            it->second.protection = mode;
            it->second.visit([&](interval page) { refresh(page.begin, page.end); });
        }
        return true;
    }

    bool has_exclusive_surface_ranges(std::uint64_t key, std::span<const range> ranges)
    {
        if (ranges.empty())
            return false;
        const auto expected = make_surface_watch(ranges, guest_protection::readonly);
        std::lock_guard lock(mutex);
        const auto it = watches.find(key);
        return it != watches.end() && it->second.exclusive &&
            it->second.protection != guest_protection::writable &&
            it->second.first == expected.first && it->second.additional == expected.additional;
    }

    // Called only after the VM revoked complete guest pages. Shrink
    // this exact watch without changing native protections on freed
    // pages or forgetting the surviving GPU-owned ranges.
    bool forget_exclusive_unmapped_range(std::uint64_t key, std::uint32_t address, std::uint64_t size)
    {
        if (!size || (address & 4095u) || (size & 4095u) || size > (1ull << 32) - address)
            return false;
        const auto end = std::uint64_t(address) + size;
        std::lock_guard lock(mutex);
        const auto it = watches.find(key);
        if (it == watches.end() || !it->second.exclusive)
            return false;

        std::vector<interval> surviving;
        surviving.reserve(it->second.additional.size() + 2);
        bool changed = false;
        it->second.visit([&](interval page)
        {
            if (page.end <= address || page.begin >= end)
            {
                surviving.push_back(page);
                return;
            }
            changed = true;
            if (page.begin < address) surviving.push_back({page.begin, address});
            if (end < page.end) surviving.push_back({end, page.end});
        });
        if (!changed)
            return false;
        surface_index_dirty=true;
        if (surviving.empty())
        {
            watches.erase(it);
            --exclusive_count;
        }
        else
        {
            it->second.first = surviving.front();
            surviving.erase(surviving.begin());
            it->second.additional = std::move(surviving);
        }
        return true;
    }

    void remove(std::uint64_t key)
    {
        std::lock_guard lock(mutex);
        const auto found = watches.find(key);
        if (found == watches.end()) return;
        if(found->second.surface)surface_index_dirty=true;
        auto watch = std::move(found->second);
        watches.erase(found);
        if (watch.exclusive) --exclusive_count;
        watch.visit([&](interval page) { refresh(page.begin, page.end); });
    }
    bool protects_surface_writes(std::uint64_t key, std::uint32_t address, std::uint64_t size)
    {
        std::lock_guard lock(mutex);
        const auto found = watches.find(key);
        if (!size || size > (1ull << 32) - address || found == watches.end() ||
            !found->second.surface || found->second.protection == guest_protection::writable)
            return false;
        bool covered = false;
        found->second.visit([&](interval page)
        {
            covered |= page.begin <= address && page.end >= std::uint64_t(address) + size;
        });
        return covered;
    }
    std::vector<std::uint64_t> surface_hits(std::uint32_t address, std::uint32_t size) const
    {
        std::lock_guard lock(mutex);
        std::vector<std::uint64_t> result;
        const auto end = std::uint64_t(address) + size;
        if (!size || end > (1ull << 32))
            return result;
        index_surfaces();
        // Exclude all intervals beginning after the request, then skip every
        // prefix whose maximum endpoint is at/before the requested start.
        const auto last=std::lower_bound(surface_index.begin(),surface_index.end(),end,
            [](const auto& entry,std::uint64_t point){return entry.begin<point;});
        const auto first=std::upper_bound(surface_index.begin(),last,std::uint64_t(address),
            [](std::uint64_t point,const auto& entry){return point<entry.prefix_end;});
        for(auto it=first;it!=last;++it)
            if(it->end>address)result.push_back(it->key);
        std::sort(result.begin(),result.end());
        result.erase(std::unique(result.begin(),result.end()),result.end());
        return result;
    }
    void clear()
    {
        std::lock_guard lock(mutex);
        surface_index.clear();surface_index_dirty=true;
        auto old = std::move(watches);
        watches.clear();
        exclusive_count = 0;
        for (const auto& [key, entry] : old) entry.visit([&](interval page) { refresh(page.begin, page.end); });
    }
};
}
