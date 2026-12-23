#pragma once

#include <util/types.hpp>
#include "Utilities/address_range.h"
#include <algorithm>
#include <array>
#include <tuple>
#include <utility>
#include <vector>

namespace rsx
{
	template <typename Traits, int BlockSize>
	class surface_cache_dma
	{
	protected:
		static inline u32 block_for(u32 address)
		{
			return address / BlockSize;
		}

		static inline u32 block_address(u32 block_id)
		{
			return block_id * BlockSize;
		}

		using buffer_object_storage_type = typename Traits::buffer_object_storage_type;
		using buffer_object_type = typename Traits::buffer_object_type;
		using command_list_type = typename Traits::command_list_type;

		struct memory_buffer_entry_t
		{
			u32 id;
			buffer_object_storage_type bo;
			u64 memory_tag = 0;
			u32 base_address = umax;

			inline buffer_object_type get() { return Traits::get(bo); }
			inline operator bool () const { return base_address != umax; }

			inline void release() { bo.release(); }
		};

		using buffer_block_array = typename std::array<memory_buffer_entry_t, 0x100000000ull / BlockSize>;
		buffer_block_array m_buffer_list;
		// Mutated only under the owning renderer's serialization.
		u64 m_generation = 0;

	public:
		surface_cache_dma()
		{
			for (u32 i = 0; i < ::size32(m_buffer_list); ++i)
			{
				m_buffer_list[i].id = i;
			}
		}

		surface_cache_dma& with_range(command_list_type cmd, const utils::address_range32& range)
		{
			ensure(range.valid());
			const auto& first = m_buffer_list[block_for(range.start)];
			const u32 base = first ? first.base_address : block_address(first.id);
			if (first)
			{
				const auto bo = m_buffer_list[block_for(base)].get();
				ensure(bo);
				if (u64(range.end) < u64(base) + ::size32(*bo))
					return *this;
			}

			// Precompute the complete cover before transferring handles. A
			// merged entry owns its buffer only at its first block.
			std::vector<buffer_object_type> bo_list;
			std::vector<u32> owners;
			u64 cursor = base;
			while (cursor <= range.end)
			{
				const u32 block = block_for(static_cast<u32>(cursor));
				auto& entry = m_buffer_list[block];
				if (auto bo = entry.get())
				{
					const u32 bytes = ::size32(*bo);
					ensure(entry.base_address == cursor && bytes && bytes % BlockSize == 0);
					owners.push_back(block);
					bo_list.push_back(bo);
					cursor += bytes;
				}
				else
				{
					ensure(!entry); // Interior blocks are skipped with their owner.
					bo_list.push_back(nullptr);
					cursor += BlockSize;
				}
			}
			ensure(cursor <= (1ull << 32) && cursor - base <= u32{umax});

			buffer_object_storage_type unified;
			if constexpr (requires { Traits::template make_merged_buffer<BlockSize>(cmd, bo_list); })
			{
				// New backends prepare while ownership is still in the
				// map. Any GPU copy must hold its own queue references
				// before the old objects are detached at commit.
				unified = Traits::template make_merged_buffer<BlockSize>(cmd, bo_list);
				ensure(Traits::get(unified));
				for (const u32 owner : owners)
					m_buffer_list[owner].bo.reset();
			}
			else
			{
				// Compatibility with legacy backends that consume raw
				// handles themselves when merging.
				for (const u32 owner : owners)
					m_buffer_list[owner].release();
				unified.reset(Traits::template merge_bo_list<BlockSize>(cmd, bo_list));
				ensure(Traits::get(unified));
			}
			for (u64 address = base; address < cursor; address += BlockSize)
			{
				auto& entry = m_buffer_list[block_for(static_cast<u32>(address))];
				entry.base_address = base;
				entry.memory_tag = 0; // New portions need a fresh copy.
			}
			m_buffer_list[block_for(base)].bo = std::move(unified);
			++m_generation;
			return *this;
		}

		utils::address_range32 to_block_range(const utils::address_range32& range)
		{
			ensure(range.valid());
			const u32 first = block_address(block_for(range.start));
			const u64 tail = u64(block_address(block_for(range.end))) + BlockSize - 1;
			return utils::address_range32::start_end(first, ::narrow<u32>(tail));
		}

		std::tuple<buffer_object_type, u32, u64> get(const utils::address_range32& range)
		{
			ensure(range.valid());
			const auto& block = m_buffer_list[block_for(range.start)];
			ensure(block);
			const auto bo = m_buffer_list[block_for(block.base_address)].get();
			ensure(bo && u64(range.end) < u64(block.base_address) + ::size32(*bo));
			u64 stamp = umax;
			for (usz i = block_for(range.start); i <= block_for(range.end); ++i)
				stamp = std::min(stamp, m_buffer_list[i].memory_tag);
			return {bo, range.start - block.base_address, stamp};
		}

		// A guest update invalidates the byte image, not the native
		// allocation. In-flight copies retain the buffer independently.
		void invalidate(const utils::address_range32& range)
		{
			if (!range.valid())
				return;
			++m_generation;
			for (usz i = block_for(range.start); i <= block_for(range.end); ++i)
				m_buffer_list[i].memory_tag = 0;
		}

		// Backends with explicit retained command references can bound
		// resident storage without confusing outstanding tickets with new ones.
		void reset_allocations()
		{
			++m_generation;
			for (auto& block : m_buffer_list)
			{
				block.bo.reset();
				block.memory_tag = 0;
				block.base_address = umax;
			}
		}

		void invalidate_all()
		{
			++m_generation;
			for (auto& block : m_buffer_list)
				block.memory_tag = 0;
		}

		struct ticket
		{
			const surface_cache_dma* owner;
			u64 generation;
			utils::address_range32 range;
		};

		ticket begin_write(const utils::address_range32& range)
		{
			return {this, ++m_generation, range};
		}

		// A fence orders allocation access, not guest content. A consumer
		// must also confirm the ticket under the owning renderer's lock or
		// thread before publishing, especially before writing guest RAM.
		bool is_current(const ticket& transfer) const
		{
			return transfer.owner == this && transfer.generation == m_generation;
		}

		bool stamp_ordered_write(const ticket& transfer)
		{
			if (!is_current(transfer))
				return false;
			const auto& range = transfer.range;
			const u64 stamp = rsx::get_shared_tag();
			for (usz i = block_for(range.start); i <= block_for(range.end); i++)
			{
				m_buffer_list[i].memory_tag = stamp;
			}
			return true;
		}
	};
}
