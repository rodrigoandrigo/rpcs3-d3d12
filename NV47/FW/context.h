#pragma once

#include <util/types.hpp>
#include <array>
#include <optional>
#include <vector>
#include "Emu/Cell/lv2/sys_rsx.h"
#include "Emu/RSX/GCM.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "RSXIOMap.hpp"

namespace rsx
{
	struct GCM_tile_reference
	{
		u32 base_address = 0;
		std::optional<GcmTileInfo> tile;

		operator bool() const
		{
			return !!tile;
		}

		utils::address_range32 tile_align(const utils::address_range32& range) const;
	};

	struct contiguous_tile_mapping
	{
		GcmTileInfo descriptor{};
		u32 base_address = 0;
		u32 slot = 0;
		u64 revision = 0;
	};

	struct tile_mapping_changes
	{
		// Engaged for a bound descriptor, even when no EA remains mapped.
		std::optional<std::vector<utils::address_range32>> old_ranges;
		std::optional<std::vector<utils::address_range32>> new_ranges;
		bool blocked = false; // no descriptor changed or notifications to send
	};

	// A bit proves loss of every claimed physical byte in one 1 MiB
	// bucket. At either edge the owner may cover only part of it.
	// An RSX IO unmap alone is not evidence of VM backing loss.
	struct tile_write_vm_losses
	{
		static constexpr u32 max_buckets = 33;
		u64 destroyed = 0;
		u32 first = 0, count = 0;
		u32 envelope_begin = 0, envelope_end = 0;
		bool operator==(const tile_write_vm_losses&) const = default;
	};

	struct tile_io_invalidations
	{
		std::array<utils::address_range32, 64> ranges{};
		usz count = 0;
		bool all = false;
	};

	// Firmware and low-level driver state: DMA control, IO mapping, tiling/zcull regions and device info.
	struct fw_device_state
	{
		RsxDmaControl* ctrl = nullptr;
		u32 dma_address{ 0 };
		rsx_iomap_table iomap_table;

		GcmZcullInfo zculls[limits::zculls_count];

		shared_mutex sys_rsx_mtx;
		u32 device_addr{ 0 };
		u32 local_mem_size{ 0 };

		GCM_tile_reference get_tiled_memory_region(const utils::address_range32& range) const;
		bool overlaps_main_memory_tile(const utils::address_range32& range) const;
		bool overlaps_main_io_tile(const utils::address_range32& offsets) const;
		std::array<GcmTileInfo, limits::tiles_count> snapshot_tiles() const;
		tile_mapping_changes replace_tile(u32 slot, GcmTileInfo descriptor, bool keep_binding = false);
		tile_mapping_changes set_tile_bound(u32 slot, bool bound);
		bool map_io_pages(u32 first_io, u32 first_ea, u32 count);
		bool unmap_io_pages(u32 first_io, u32 count);
		using guest_io_unmap_mask = std::array<u64, 512 / 64>;
		guest_io_unmap_mask unmap_whole_io_pages_for_guest(u32 first_ea, u32 count);
		u32 unmap_io_page_for_guest(u32 ea_page);
		bool record_local_vm_unmap(u32 address, u32 size);
		void record_partial_main_vm_unmap(u32 address, u32 size);

		// Consumed at a backend safe point, never via callbacks inside VM.
		std::optional<tile_io_invalidations> take_tile_io_invalidations();
		// VM backing losses are distinct from tile interpretation changes.
		// Overflow/reset require conservative cache invalidation, never
		// inference that a GPU owner's backing was destroyed.
		std::optional<tile_io_invalidations> take_local_vm_backing_invalidations();

		// Long-lived write-owner interlock, not a held mutex. It prevents
		// guest bind/rebind and IO syscalls from changing the owned tile
		// while GPU data is pending. Native VM eviction can still revoke
		// the allocation and must be handled separately by the renderer.
		class tile_write_mapping_lease
		{
			friend struct fw_device_state;
			fw_device_state* m_fw;
			u64 m_revision;
			u32 m_slot, m_io_offset;
			utils::address_range32 m_ea;

			tile_write_mapping_lease(fw_device_state& fw, u32 slot, u64 revision,
				const utils::address_range32& ea, u32 io_offset) noexcept
				: m_fw(&fw), m_revision(revision), m_slot(slot), m_io_offset(io_offset), m_ea(ea)
			{
			}

		public:
			tile_write_mapping_lease(const tile_write_mapping_lease&) = delete;
			tile_write_mapping_lease& operator=(const tile_write_mapping_lease&) = delete;
			tile_write_mapping_lease(tile_write_mapping_lease&& other) noexcept;
			tile_write_mapping_lease& operator=(tile_write_mapping_lease&& other) noexcept;
			~tile_write_mapping_lease();

			bool covers(const fw_device_state& fw, const contiguous_tile_mapping& mapping,
				const utils::address_range32& ea, u32 io_offset) const noexcept
			{
				return m_fw == &fw && m_slot == mapping.slot && m_revision == mapping.revision &&
					m_io_offset == io_offset && m_ea.start == ea.start && m_ea.end == ea.end;
			}
		};

		std::optional<tile_write_mapping_lease> acquire_tile_write_mapping(
			const contiguous_tile_mapping& plan, const utils::address_range32& ea, u32 io_offset,
			const utils::address_range32& physical_envelope);

		// Two disjoint CPU-linear LOCAL writers (plain or transparent tiles). This interlock protects
		// interpretation only; users must still claim guest pages and prove VM backing.
		class tile_mapping_read_guard;
		class local_write_mapping_lease
		{
			friend struct fw_device_state;
			friend class tile_mapping_read_guard;
			fw_device_state* m_fw;
			u64 m_revision;
			u32 m_slot, m_pitch, m_row_bytes;

			local_write_mapping_lease(fw_device_state& fw, u64 revision, u32 slot, u32 pitch, u32 row_bytes) noexcept
				: m_fw(&fw), m_revision(revision), m_slot(slot), m_pitch(pitch), m_row_bytes(row_bytes)
			{
			}

		public:
			local_write_mapping_lease(const local_write_mapping_lease&) = delete;
			local_write_mapping_lease& operator=(const local_write_mapping_lease&) = delete;
			local_write_mapping_lease(local_write_mapping_lease&& other) noexcept;
			~local_write_mapping_lease();
		};

		// A nonzero tile pitch opts into one CPU-transparent LOCAL tile.
		// The guest range, not the entire tile, is owned for writes.
		std::optional<local_write_mapping_lease> acquire_local_write_mapping(
			u32 local_offset, const utils::address_range32& range, u32 tile_pitch = 0, u32 row_bytes = 0);

		// One private linear MAIN writer. Pin VM backing and claim
		// guest pages separately before touching the guest payload.
		class main_linear_write_lease
		{
			friend struct fw_device_state;
			friend class tile_mapping_read_guard;
			fw_device_state* m_fw;
			u64 m_revision;

			main_linear_write_lease(fw_device_state& fw, u64 revision) noexcept : m_fw(&fw), m_revision(revision) {}
		public:
			main_linear_write_lease(const main_linear_write_lease&) = delete;
			main_linear_write_lease& operator=(const main_linear_write_lease&) = delete;
			main_linear_write_lease(main_linear_write_lease&& other) noexcept;
			~main_linear_write_lease();
		};

		std::optional<main_linear_write_lease> acquire_main_linear_write(u32 io_offset,
			const utils::address_range32& range);

		// Acquire only after any physical-page lease needed for I/O. While
		// held, do not acquire VM/reservation/engine/backend locks, dispatch
		// notifications or wait for the GPU. This guards translation, not VM.
		class tile_mapping_read_guard
		{
			friend struct fw_device_state;
			const fw_device_state& m_fw;
			reader_lock m_lock;

			explicit tile_mapping_read_guard(const fw_device_state& fw)
				: m_fw(fw), m_lock(fw.m_tile_mapping_mutex)
			{
			}

		public:
			// Runtime stamp for callers staging multiple read-only sources.
			// Not a lease: compare again after copying, without holding this
			// guard over VM operations or renderer callbacks.
			u64 translation_revision() const noexcept { return m_fw.m_tile_revision_clock; }
			std::optional<contiguous_tile_mapping> find_contiguous_main_tile(const utils::address_range32& range) const;
			std::optional<contiguous_tile_mapping> find_contiguous_main_tile_at_io_start(u32 io_offset) const;
			// Prove the complete IO window still maps to this contiguous
			// linear MAIN range, with no tiled interpretation of either.
			bool matches_linear_main_range(u32 io_offset, const utils::address_range32& range) const;
			bool matches_unaliased_linear_main_range(u32 io_offset, const utils::address_range32& range) const;
			bool matches_unowned_linear_main_range(u32 io_offset, const utils::address_range32& range) const;
			// Validate LOCAL provenance and the absence of a bound tile
			// under the same guard as the CPU transfer.
			bool matches_linear_local_range(u32 local_offset, const utils::address_range32& range) const;
			// LOCAL byte transfers are transparent to bound hardware tiles.
			// Still exclude MAIN aliases and pending exclusive LOCAL owners.
			bool matches_unowned_local_byte_range(u32 local_offset, const utils::address_range32& range) const;
			bool matches_unowned_linear_local_range(u32 local_offset, const utils::address_range32& range) const;
			std::optional<utils::address_range32> unowned_transparent_local_tile_envelope(u32 local_offset,
				const utils::address_range32& range, u32 pitch, u32 row_bytes) const;
			bool matches_unowned_transparent_local_tile(u32 local_offset,
				const utils::address_range32& range, u32 pitch, u32 row_bytes = 0) const;
			bool matches_unowned_adjacent_transparent_local_tiles(u32 local_offset,
				const utils::address_range32& range, u32 pitch, u32 row_bytes) const;
			std::optional<tile_io_invalidations> main_linear_vm_losses(const main_linear_write_lease& lease,
				u32 io_offset, const utils::address_range32& range) const;
			std::optional<tile_io_invalidations> local_vm_losses(const local_write_mapping_lease& lease,
				u32 local_offset, const utils::address_range32& range) const;
			std::optional<tile_write_vm_losses> vm_losses(const tile_write_mapping_lease& lease,
				const contiguous_tile_mapping& plan, const utils::address_range32& ea, u32 io_offset) const;
		};

		tile_mapping_read_guard read_tile_mapping() const
		{
			return tile_mapping_read_guard(*this);
		}

	protected:
		// Runtime-only state. Each slot records its last relevant revision;
		// savestate restore invalidates all slots without serializing it.
		mutable shared_mutex m_tile_mapping_mutex;
		GcmTileInfo tiles[limits::tiles_count]{};
		void reset_tile_translation_locked();

	private:
		u64 m_tile_revision_clock = 0;
		u32 m_active_tile_writers = 0;
		std::array<tile_write_vm_losses, limits::tiles_count> m_lost_tile_backing{};
		std::array<u64, limits::tiles_count> m_tile_revisions{};
		atomic_t<bool> m_tile_io_pending = false;
		tile_io_invalidations m_tile_io_invalidations;
		atomic_t<bool> m_local_vm_backing_pending = false;
		tile_io_invalidations m_local_vm_backing_invalidations;

		struct local_write_slot
		{
			std::optional<utils::address_range32> range;
			std::optional<utils::address_range32> tile_footprint;
			u64 revision = 0;
			tile_io_invalidations losses{};

			const std::optional<utils::address_range32>& protected_range() const noexcept
			{
				return tile_footprint ? tile_footprint : range;
			}
		};
		std::array<local_write_slot, 2> m_local_writers{};

		std::optional<utils::address_range32> m_main_linear_write_range;
		u32 m_main_linear_write_io = 0;
		u64 m_main_linear_write_revision = 0;
		tile_io_invalidations m_lost_main_linear_backing{};

		void record_main_vm_losses_locked(const utils::address_range32& removed);
		void release_main_linear_write();
		bool linear_write_overlaps_locked(const tile_io_invalidations& ranges) const;
		bool matches_linear_main_range_locked(u32 io_offset, const utils::address_range32& range) const;
		bool matches_unaliased_linear_main_range_locked(u32 io_offset, const utils::address_range32& range) const;
		void release_local_write_mapping(u32 slot);
		bool matches_linear_local_range_locked(u32 local_offset, const utils::address_range32& range) const;
		std::optional<utils::address_range32> transparent_local_tile_locked(u32 local_offset,
			const utils::address_range32& range, u32 pitch, u32 row_bytes) const;
		bool main_io_points_into_locked(const utils::address_range32& range,
			u32 first_proven_page = 1, u32 last_proven_page = 0) const;
		void release_tile_write_mapping(u32 slot);
		std::optional<tile_write_vm_losses> tile_vm_losses_locked(const tile_write_mapping_lease& lease,
			const contiguous_tile_mapping& plan, const utils::address_range32& ea, u32 io_offset) const;
		bool overlaps_main_memory_tile_locked(const utils::address_range32& range) const;
		bool overlaps_main_io_tile_locked(const utils::address_range32& offsets) const;
		std::optional<contiguous_tile_mapping> find_contiguous_main_tile_locked(const utils::address_range32& range) const;
		std::optional<contiguous_tile_mapping> find_contiguous_main_tile_at_io_start_locked(u32 io_offset) const;
		void advance_tile_revisions_locked(u32 affected);
		u32 tiles_overlapping_physical_ranges_locked(const tile_io_invalidations& ranges) const;
		void collect_tile_io_ranges_locked(u32 affected, tile_io_invalidations& ranges) const;
		void queue_tile_io_ranges_locked(const tile_io_invalidations& ranges);
		tile_mapping_changes replace_tile_locked(u32 slot, const GcmTileInfo& descriptor);
	};

	// Per-context lv2 driver state, set up by sys_rsx
	struct fw_context
	{
		u32 label_addr{ 0 };
		u32 main_mem_size{ 0 };
		u32 rsx_event_port{ 0 };
		u32 driver_info{ 0 };

		// Unsent event bits when aborting RSX/VBLANK thread (will be sent on savestate load)
		atomic_t<u64> unsent_gcm_events = 0;

		// GET/PUT update latch for lv2 update requests
		atomic_t<u64> new_get_put = u64{ umax };

		// sys_rsx_context_free requested this context be removed
		atomic_t<bool> free_requested{ false };
	};
}
