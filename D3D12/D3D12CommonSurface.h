// D3D12 surface traits under migration. The legacy allocator remains active;
// this adapter uses the common RSX descriptor for supported linear metadata.
#pragma once

#include "D3D12RenderTargetSets.h"
#include "D3D12GuestSurfaceGrid.h"
#include "D3D12SurfaceRestore.h"
#include "D3D12SurfaceDma.h"
#include "D3D12TileTransfer.h"
#include "Emu/RSX/Common/surface_store.h"
#include "Emu/RSX/Core/RSXFrameBuffer.h"
#include "Emu/RSX/Core/RSXReservationLock.hpp"
#include <variant>
#include <type_traits>
#include <optional>

namespace d3d12
{
	class common_surface;

	// A barrier can allocate a guest restore or open a DMA copy on the
	// same queue. Pass the frame storage, not a stale raw command list.
	struct common_surface_batch
	{
		resource_storage& storage;
		ID3D12Device* device;
		sample_pipeline_cache* cache;
		bool (*guest_is_current)(void*, const common_surface&) = nullptr;
		void* guest_tracking = nullptr;
		ID3D12CommandQueue* queue = nullptr;
		d3d12_data_heap* readback = nullptr;

		bool current(const common_surface& surface) const
		{
			return guest_is_current && guest_is_current(guest_tracking, surface);
		}
	};

	class common_surface final : public rsx::render_target_descriptor<common_surface*>
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> m_image;
		bool m_depth = false;
		bool m_initialized = false;
		bool m_guest_needs_writeback = false;
		bool m_tiled_guest_storage = false;
		// A composite need not have a single guest write order over
		// its entire grid, even though it has a native materialization tag.
		bool m_composite_inheritance = false;
		attachment_use m_use;
		guest_extent m_host{};
		std::weak_ptr<const void> m_recorded_use;
		bool m_managed_by_store = false;
		bool m_store_reference = false;
		bool m_recycle_approved = false;
		std::optional<sample_pattern> m_depth_content_pattern;

	public:
		common_surface(ID3D12Resource* image, bool depth)
			: m_image(image), m_depth(depth), m_use(depth ? attachment_use::depth_write : attachment_use::color_write)
		{
			if (image)
			{
				const auto desc = image->GetDesc();
				m_host = {static_cast<UINT>(desc.Width), desc.Height};
			}
		}

		template <typename Format>
		static bool accepts_guest_geometry(u32 address, Format format, usz width, usz height, usz pitch,
			rsx::surface_antialiasing aa)
		{
			if (!address || !pitch || pitch > UINT32_MAX || !width || !height || width > UINT16_MAX || height > UINT16_MAX)
				return false;
			const auto samples = rsx::d3d12_sample_count(aa);
			const u64 row_bytes = u64(width) * rsx::get_format_block_size_in_bytes(format) * (samples > 1 ? 2 : 1);
			const u64 rows = u64(height) * (samples > 1 ? samples / 2 : 1);
			const u64 guest_bytes = rows * pitch;
			return row_bytes >= sizeof(u64) && row_bytes <= UINT16_MAX && rows <= UINT16_MAX && row_bytes <= pitch &&
				guest_bytes <= UINT32_MAX && guest_bytes <= (1ull << 32) - address;
		}

		template <typename Format>
		bool configure(rsx::context* owner, u32 address, Format format, u32 pitch,
			rsx::surface_antialiasing aa, const rsx::surface_scaling_config_t& scale)
		{
			if (!m_image)
				return false;
			const auto guest = guest_size(m_image.Get());
			const auto sample_count = rsx::d3d12_sample_count(aa);
			if (!accepts_guest_geometry(address, format, guest.width, guest.height, pitch, aa) ||
				m_image->GetDesc().SampleDesc.Count != sample_count)
				return false;
			const u64 row_bytes = u64(guest.width) * rsx::get_format_block_size_in_bytes(format) * (sample_count > 1 ? 2 : 1);

			ctx = owner;
			set_aa_mode(aa);
			set_format(format);
			set_resolution_scaling_config(scale);
			rsx_pitch = pitch;
			native_pitch = static_cast<u32>(row_bytes);
			surface_width = static_cast<u16>(guest.width);
			surface_height = static_cast<u16>(guest.height);
			sample_layout = get_spp() > 1 ? rsx::surface_sample_layout::ps3 : rsx::surface_sample_layout::null;
			memory_usage_flags = rsx::surface_usage_flags::attachment;
			state_flags = rsx::surface_state_flags::erase_bkgnd;
			queue_tag(address);
			m_initialized = true;
			return true;
		}

		bool is_depth_surface() const override { return m_depth; }
		common_surface* get_surface(rsx::surface_access access) override
		{
			// The descriptor must not advertise an unimplemented resolve
			// or an image whose guest geometry was rejected.
			if (!m_initialized || (get_spp() > 1 && access.is_transfer_or_read()))
				return nullptr;
			return this;
		}

		// False leaves pending predecessor references and native state intact.
		bool try_prepare_content(common_surface_batch batch);
		void memory_barrier(common_surface_batch batch, rsx::surface_access access);

		ID3D12Resource* image() const { return m_image.Get(); }
		guest_extent host_extent() const { return m_host; }
		u32 width() const { return m_host.width; }
		u32 height() const { return m_host.height; }
		u8 samples() const { return get_spp(); }
		auto format_class() const
		{
			return m_depth ? rsx::classify_format(get_surface_depth_format())
				: rsx::classify_format(rsx::get_compatible_gcm_format(get_surface_color_format()).first);
		}
		bool metadata_valid() const { return m_initialized; }
		attachment_use use() const { return m_use; }
		// No queue flush is required to query retirement. A new use
		// extends the same token across every slot that records it.
		void hold_recorded_use(resource_storage& storage, ID3D12Device* device)
		{
			auto token = m_recorded_use.lock();
			if (!token)
				token = std::make_shared<u8>(0);
			storage.recorded_objects.hold(device, image());
			storage.recorded_objects.hold_retirement_token(token);
			m_recorded_use = token;
		}
		bool recorded_uses_retired() const { return m_recorded_use.expired(); }

		void add_initial_store_reference()
		{
			ensure(!m_managed_by_store);
			m_managed_by_store = m_store_reference = true;
			add_ref();
		}

		void release_store_reference()
		{
			ensure(m_managed_by_store && m_store_reference);
			m_store_reference = false;
			m_recycle_approved = false;
			release();
		}

		// Called by the owner only after unpublishing texture/CPU aliases
		// and committing or preserving all guest-visible contents. Descriptor
		// invalidation by itself does not imply that either is true.
		void approve_recycling_after_guest_commit()
		{
			ensure(m_managed_by_store && !m_store_reference);
			m_recycle_approved = true;
		}

		bool can_recycle() const
		{
			return !m_tiled_guest_storage && m_managed_by_store && !m_store_reference && m_recycle_approved &&
				!has_refs() && old_contents.empty() && recorded_uses_retired();
		}

		void reacquire_store_reference()
		{
			ensure(can_recycle());
			m_recycle_approved = false;
			m_store_reference = true;
			add_ref();
		}

		void reset_content_metadata()
		{
			ensure(old_contents.empty());
			last_use_tag = 0;
			m_guest_needs_writeback = false;
			m_composite_inheritance = false;
			m_depth_content_pattern.reset();
			msaa_flags = rsx::surface_state_flags::ready;
			stencil_init_flags = 0;
			memory_usage_flags = rsx::surface_usage_flags::attachment;
			state_flags = rsx::surface_state_flags::erase_bkgnd;
			reset();
		}

		u32 guest_rows() const { return get_surface_height<rsx::surface_metrics::samples>(); }
		u64 guest_pitched_bytes() const { return u64(get_rsx_pitch()) * guest_rows(); }

		sample_pattern requested_sample_pattern() const
		{
			switch (get_aa_mode())
			{
			case rsx::surface_antialiasing::diagonal_centered_2_samples: return sample_pattern::diagonal;
			case rsx::surface_antialiasing::square_centered_4_samples: return sample_pattern::square;
			case rsx::surface_antialiasing::square_rotated_4_samples: return sample_pattern::rotated;
			default: return sample_pattern::center;
			}
		}

		bool depth_pattern_matches(sample_pattern pattern) const
		{
			return !is_depth_surface() || get_spp() == 1 || m_depth_content_pattern == pattern;
		}

		void note_full_depth_initialization(sample_pattern pattern)
		{
			if (is_depth_surface() && get_spp() > 1)
				m_depth_content_pattern = pattern;
		}

		void note_possible_partial_depth_write(sample_pattern pattern)
		{
			if (!depth_pattern_matches(pattern))
				m_depth_content_pattern.reset();
		}

		// Coherence of guest bytes is not the descriptor's dirty()
		// predicate (which asks whether the native image needs initialization).
		bool guest_needs_writeback() const { return m_guest_needs_writeback; }
		void record_gpu_use()
		{
			m_guest_needs_writeback = true;
			if (const u64 tag = rsx::get_shared_tag(); tag)
				on_write_fast(tag);
		}
		// Only for a trait-owned resource, not an observational descriptor
		// whose native state the legacy path changes independently.
		void transition(ID3D12GraphicsCommandList* commands, attachment_use next)
		{
			transition_attachment(commands, m_image.Get(), m_use, next);
			m_use = next;
		}
		void transition_recorded(common_surface_batch batch, attachment_use next)
		{
			hold_recorded_use(batch.storage, batch.device);
			if (m_use != next)
			{
				transition(batch.storage.command_list.Get(), next);
				batch.storage.pending_gpu_work = true;
			}
		}

		void record_full_gpu_content()
		{
			record_gpu_use();
			state_flags = rsx::surface_state_flags::ready;
			if (!old_contents.empty())
				clear_rw_barrier();
		}
		bool has_composite_inheritance() const { return m_composite_inheritance; }
		void record_composed_gpu_content()
		{
			record_full_gpu_content();
			m_composite_inheritance = true;
		}
		void record_full_inherited_content(const common_surface& source)
		{
			record_full_gpu_content();
			m_composite_inheritance = source.has_composite_inheritance();
		}
		bool uses_tiled_guest_storage() const { return m_tiled_guest_storage; }

		bool test() const
		{
			// Common linear tags describe pitched addresses, not tiled
			// physical runs. Do not sample them through the sudo mapping.
			return !m_tiled_guest_storage && rsx::render_target_descriptor<common_surface*>::test();
		}

		void record_tiled_guest_visibility()
		{
			ensure(old_contents.empty() && (!m_depth ||
				((get_surface_depth_format() == rsx::surface_depth_format2::z16_uint ||
				  get_surface_depth_format() == rsx::surface_depth_format2::z24s8_uint) &&
				 (get_spp() == 1 || depth_pattern_matches(requested_sample_pattern())))));
			m_tiled_guest_storage = true;
			m_guest_needs_writeback = false;
			state_flags = rsx::surface_state_flags::ready;
		}

		void record_guest_visibility()
		{
			ensure(!m_tiled_guest_storage);
			// Only when guest bytes are known current: after a queue
			// readback+commit, or when those bytes seeded a new image.
			sync_tag();
			m_guest_needs_writeback = false;
			state_flags = rsx::surface_state_flags::ready;
		}
	};

	struct common_surface_traits
	{
		using surface_storage_type = std::shared_ptr<common_surface>;
		using surface_type = common_surface*;
		using command_list_type = common_surface_batch;
		// A different pitch can change both the interval index and the
		// old guest pixel interpretation; retire instead of editing in place.
		static constexpr bool allow_in_place_pitch_change = false;
		using buffer_object_storage_type = surface_dma_buffer_traits::buffer_object_storage_type;
		using buffer_object_type = surface_dma_buffer_traits::buffer_object_type;
		static buffer_object_type get(const buffer_object_storage_type& buffer) { return buffer.get(); }

		template <int BlockSize>
		static buffer_object_storage_type make_merged_buffer(command_list_type batch,
			const std::vector<buffer_object_type>& blocks)
		{
			return surface_dma_buffer_traits::make_merged_buffer<BlockSize>({batch.storage, batch.device}, blocks);
		}
		static surface_type get(const surface_storage_type& holder) { return holder.get(); }

		static void try_collapse_for_cleanup(command_list_type batch, surface_type surface,
			rsx::surface_access access, rsx::problem_severity severity)
		{
			// Normal materialization may allocate an upload or a format
			// bridge. Do not start it under fatal memory pressure.
			if (!surface || !surface->metadata_valid() || severity >= rsx::problem_severity::fatal ||
				(surface->get_spp() > 1 && access.is_transfer_or_read()))
				return;

			// Cleanup is not a GPU reader. It only tries to release the
			// old-content edges and does not transition for a future read.
			surface->try_prepare_content(batch);
		}

		static bool surface_is_pitch_compatible(const surface_storage_type& surface, usz pitch)
		{
			return surface && surface->get_rsx_pitch() == pitch;
		}

		static void prepare_surface_for_sampling(command_list_type batch, surface_type surface)
		{
			surface->transition_recorded(batch, attachment_use::sampling);
		}

		static void prepare_surface_for_drawing(command_list_type batch, surface_type surface)
		{
			surface->transition_recorded(batch, surface->is_depth_surface() ? attachment_use::depth_write : attachment_use::color_write);
		}

		static void prepare_surface_for_drawing(ID3D12GraphicsCommandList* commands, surface_type surface)
		{
			surface->transition(commands, surface->is_depth_surface() ? attachment_use::depth_write : attachment_use::color_write);
		}

		template <typename Format>
		static bool matches_guest_properties(const common_surface& surface, Format format, usz width, usz height,
			rsx::surface_antialiasing aa)
		{
			if (!surface.metadata_valid() || surface.get_aa_mode() != aa ||
				surface.get_surface_width() != width || surface.get_surface_height() != height)
				return false;
			if constexpr (std::is_same_v<Format, rsx::surface_depth_format2>)
				return surface.is_depth_surface() && surface.get_surface_depth_format() == format;
			else
				return !surface.is_depth_surface() && surface.get_surface_color_format() == format;
		}

		template <typename Format>
		static bool surface_matches_properties(const surface_storage_type& surface, Format format, usz width, usz height,
			rsx::surface_antialiasing aa, const rsx::surface_scaling_config_t& scale, bool reusing_retired = false)
		{
			// Reuse requires both fence completion and the previous
			// owner's explicit release of its guest-coherence duty.
			return surface && (!reusing_retired || surface->can_recycle()) &&
				surface->get_resolution_scaling_config() == scale &&
				matches_guest_properties(*surface, format, width, height, aa);
		}

		static bool same_guest_format(const common_surface& a, const common_surface& b)
		{
			return a.is_depth_surface() == b.is_depth_surface() &&
				(a.is_depth_surface() ? a.get_surface_depth_format() == b.get_surface_depth_format()
					: a.get_surface_color_format() == b.get_surface_color_format());
		}

		static bool is_compatible_surface(const common_surface* surface, const common_surface* reference,
			u16 width, u16 height, u8 samples)
		{
			return surface && reference && surface->metadata_valid() && reference->metadata_valid() &&
				same_guest_format(*surface, *reference) && surface->get_spp() == samples &&
				surface->get_aa_mode() == reference->get_aa_mode() &&
				surface->get_surface_width() == width && surface->get_surface_height() == height;
		}

		static bool is_reusable_surface(const common_surface* surface, const common_surface* reference)
		{
			if (!surface || !reference || !reference->metadata_valid() || !surface->can_recycle() ||
				!same_guest_format(*surface, *reference) || surface->get_aa_mode() != reference->get_aa_mode())
				return false;

			const auto allocation = surface->image()->GetDesc();
			const auto layout = reference->image()->GetDesc();
			return allocation.Format == layout.Format && allocation.Flags == layout.Flags &&
				allocation.SampleDesc.Count == layout.SampleDesc.Count &&
				allocation.SampleDesc.Quality == layout.SampleDesc.Quality;
		}

		static void notify_surface_persist(const surface_storage_type&) {}

		static void notify_surface_invalidated(const surface_storage_type& surface)
		{
			surface->release_store_reference();
		}

		static void notify_surface_reused(const surface_storage_type& surface)
		{
			surface->reacquire_store_reference();
			surface->reset_content_metadata();
		}

		template <typename Format>
		static void invalidate_surface_contents(command_list_type, common_surface* surface,
			Format format, u32 address, usz pitch)
		{
			// The owning store must snapshot live contents before using
			// this for a pitch conversion. Never clear deferred owners here.
			ensure(surface && surface->old_contents.empty());
			ensure(surface->configure(surface->ctx, address, format, ::narrow<u32>(pitch),
				surface->get_aa_mode(), surface->get_resolution_scaling_config()));
			set_guest_attachment_key(surface->image(), {::narrow<UINT>(pitch), UINT(surface->get_aa_mode()), UINT(format)});
			surface->reset_content_metadata();
		}

		// Prove same-family full inheritance before recording anything.
		// Partial/aliased regions remain a separate stage.
		static bool inherit_full_compatible(resource_storage& storage, ID3D12Device* device,
			common_surface& source, common_surface& destination)
		{
			if (source.uses_tiled_guest_storage() || destination.uses_tiled_guest_storage() || !source.metadata_valid() || !destination.metadata_valid() ||
				source.dirty() || source.image() == destination.image() ||
				!same_guest_format(source, destination) ||
				source.get_aa_mode() != destination.get_aa_mode() ||
				source.get_surface_width() != destination.get_surface_width() ||
				source.get_surface_height() != destination.get_surface_height() ||
				source.get_rsx_pitch() != destination.get_rsx_pitch())
				return false;

			const auto src = source.image()->GetDesc();
			const auto dst = destination.image()->GetDesc();
			if (src.Dimension != dst.Dimension || src.Format != dst.Format ||
				src.Width != dst.Width || src.Height != dst.Height ||
				src.DepthOrArraySize != dst.DepthOrArraySize || src.MipLevels != dst.MipLevels ||
				src.SampleDesc.Count != dst.SampleDesc.Count || src.SampleDesc.Quality != dst.SampleDesc.Quality)
				return false;
			const auto pattern = destination.requested_sample_pattern();
			if (!source.depth_pattern_matches(pattern))
				return false;
			const auto from = source.use(), to = destination.use();
			auto* commands = storage.command_list.Get();
			source.hold_recorded_use(storage, device);
			destination.hold_recorded_use(storage, device);
			if (source.is_depth_surface() && source.get_spp() > 1)
				set_sample_positions(device, commands, pattern);
			source.transition(commands, attachment_use::copy_source);
			destination.transition(commands, attachment_use::copy_destination);
			commands->CopyResource(destination.image(), source.image());
			source.transition(commands, from);
			destination.transition(commands, to);
			destination.note_full_depth_initialization(pattern);
			destination.record_full_inherited_content(source);
			storage.pending_gpu_work = true;
			return true;
		}

		// Record a partial, unscaled single-sample color inheritance.
		// The caller initializes background once, preflights all regions,
		// and resolves old_contents only after all regions have been copied.
		static bool accepts_color_region(const common_surface& source, const common_surface& destination,
			const rsx::deferred_clipped_region<common_surface*>& region)
		{
			if (source.uses_tiled_guest_storage() || destination.uses_tiled_guest_storage() ||
				!source.metadata_valid() || !destination.metadata_valid() || source.dirty() ||
				source.image() == destination.image() || source.is_depth_surface() || destination.is_depth_surface() ||
				source.get_spp() != 1 || destination.get_spp() != 1 || !region.width || !region.height ||
				region.source != &source || (region.target && region.target != &destination) ||
				region.transfer_scale_x != 1.f || region.transfer_scale_y != 1.f ||
				!color_inheritance_formats_compatible(source.get_surface_color_format(), destination.get_surface_color_format()) ||
				source.width() != source.get_surface_width() || source.height() != source.get_surface_height() ||
				destination.width() != destination.get_surface_width() || destination.height() != destination.get_surface_height())
				return false;
			const auto src = source.image()->GetDesc();
			const auto dst = destination.image()->GetDesc();
			const bool reinterpret = color_alias_can_copy_through_buffer(source.get_surface_color_format(),
				destination.get_surface_color_format());
			if (!reinterpret && src.Format != dst.Format)
				return false;
			if (reinterpret &&
				(src.Format == dst.Format || src.Format != get_color_surface_format(source.get_surface_color_format()) ||
				dst.Format != get_color_surface_format(destination.get_surface_color_format()) ||
				((u64(region.width) * 4 + 255) & ~255ull) * region.height > 32ull * 1024 * 1024))
				return false;
			// Require identical guest byte addresses for raw viewport
			// reinterpretation, even if both textures have the same pitch.
			const bool pitch_changes = source.get_rsx_pitch() != destination.get_rsx_pitch();
			if (pitch_changes || reinterpret)
			{
				const auto pixel = rsx::get_format_block_size_in_bytes(source.get_surface_color_format());
				const u64 src_byte = u64(source.base_addr) + u64(region.src_y) * source.get_rsx_pitch() + u64(region.src_x) * pixel;
				const u64 dst_byte = u64(destination.base_addr) + u64(region.dst_y) * destination.get_rsx_pitch() + u64(region.dst_x) * pixel;
				if ((pitch_changes && region.height != 1) || src_byte != dst_byte)
					return false;
			}
			return src.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && src.Dimension == dst.Dimension &&
				src.SampleDesc.Count == 1 && dst.SampleDesc.Count == 1 &&
				src.DepthOrArraySize == 1 && dst.DepthOrArraySize == 1 &&
				src.MipLevels == 1 && dst.MipLevels == 1 &&
				u32(region.src_x) + region.width <= source.width() && u32(region.src_y) + region.height <= source.height() &&
				u32(region.dst_x) + region.width <= destination.width() && u32(region.dst_y) + region.height <= destination.height();
		}

		struct color_region_copy_plan
		{
			D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[2]{};
			u64 bridge_bytes = 0;
		};

		static color_region_copy_plan prepare_color_region_copy(ID3D12Device* device,
			const common_surface& source, const common_surface& destination,
			const rsx::deferred_clipped_region<common_surface*>& region)
		{
			ensure(accepts_color_region(source, destination, region));
			color_region_copy_plan plan{};
			const DXGI_FORMAT formats[]{source.image()->GetDesc().Format, destination.image()->GetDesc().Format};
			if (formats[0] == formats[1])
				return plan;
			UINT64 padded[2]{};
			for (u32 i = 0; i < 2; ++i)
			{
				const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(formats[i], region.width, region.height, 1, 1);
				UINT rows = 0;
				UINT64 row_bytes = 0, total = 0;
				auto& footprint = plan.footprints[i];
				device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &row_bytes, &total);
				const auto& f = footprint.Footprint;
				ensure(!footprint.Offset && f.Format == formats[i] && f.Width == region.width &&
					f.Height == region.height && f.Depth == 1 && rows == region.height &&
					row_bytes == u64(region.width) * 4 &&
					format_contract::checked_footprint(footprint, rows, row_bytes, total, padded[i]));
			}
			ensure(plan.footprints[0].Footprint.RowPitch == plan.footprints[1].Footprint.RowPitch &&
				padded[0] == padded[1] && padded[0] <= 32ull * 1024 * 1024);
			plan.bridge_bytes = padded[0];
			return plan;
		}

		// One buffer for one uninterrupted copy sequence. Allocate and
		// validate every typed footprint before any RAM complement commit.
		static Microsoft::WRL::ComPtr<ID3D12Resource> reserve_color_copy_bridge(ID3D12Device* device, u64 bytes)
		{
			Microsoft::WRL::ComPtr<ID3D12Resource> bridge;
			if (bytes)
			{
				ensure(bytes <= 32ull * 1024 * 1024);
				const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
				const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
				CHECK_HRESULT(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
					&desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(bridge.GetAddressOf())));
			}
			return bridge;
		}

		static void copy_color_region(resource_storage& storage, ID3D12Device* device,
			common_surface& source, common_surface& destination,
			const rsx::deferred_clipped_region<common_surface*>& region, const color_region_copy_plan& plan,
			ID3D12Resource* bridge)
		{
			ensure(accepts_color_region(source, destination, region));
			const auto sf = source.image()->GetDesc().Format;
			const auto df = destination.image()->GetDesc().Format;
			ensure((sf != df) == (plan.bridge_bytes != 0));
			if (plan.bridge_bytes)
			{
				ensure(bridge && bridge->GetDesc().Width >= plan.bridge_bytes &&
					plan.footprints[0].Footprint.Format == sf && plan.footprints[1].Footprint.Format == df &&
					plan.footprints[0].Footprint.Width == region.width &&
					plan.footprints[0].Footprint.Height == region.height);
				// Pin at recording time: earlier readbacks can rotate the
				// resource storage even though the stack still owns this buffer.
				storage.recorded_objects.hold(device, bridge);
			}
			auto* commands = storage.command_list.Get();
			source.hold_recorded_use(storage, device);
			destination.hold_recorded_use(storage, device);
			const auto from = source.use(), to = destination.use();
			source.transition(commands, attachment_use::copy_source);
			destination.transition(commands, attachment_use::copy_destination);
			D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
			src.pResource = source.image();
			src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dst.pResource = destination.image();
			dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			const D3D12_BOX box{region.src_x, region.src_y, 0,
				u32(region.src_x) + region.width, u32(region.src_y) + region.height, 1};
			if (plan.bridge_bytes)
			{
				// Each leg matches its own typed texture footprint. The
				// buffer is untyped storage, so this is a raw guest-word
				// copy, not a cross-family texture copy or shader swizzle.
				D3D12_TEXTURE_COPY_LOCATION placed{};
				placed.pResource = bridge;
				placed.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				placed.PlacedFootprint = plan.footprints[0];
				commands->CopyTextureRegion(&placed, 0, 0, 0, &src, &box);
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(bridge,
					D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
				d3d12::barriers::record(commands, 1, &barrier);
				placed.PlacedFootprint = plan.footprints[1];
				commands->CopyTextureRegion(&dst, region.dst_x, region.dst_y, 0, &placed, nullptr);
				const auto recycle = CD3DX12_RESOURCE_BARRIER::Transition(bridge,
					D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
				d3d12::barriers::record(commands, 1, &recycle);
			}
			else
				commands->CopyTextureRegion(&dst, region.dst_x, region.dst_y, 0, &src, &box);
			source.transition(commands, from);
			destination.transition(commands, to);
			storage.pending_gpu_work = true;
		}

		// Clearing a bound resource does not need to take over its layout
		// tracker. The legacy backend and the store use the same recording
		// logic; the latter adds its own metadata transition.
		static void record_bound_clear(resource_storage& storage, ID3D12Device* device, ID3D12Resource* image,
			D3D12_CPU_DESCRIPTOR_HANDLE handle, const std::array<float, 4>& color, float depth, u8 stencil,
			D3D12_CLEAR_FLAGS depth_flags, const D3D12_RECT* rect = nullptr)
		{
			ensure(image && handle.ptr);
			storage.recorded_objects.hold(device, image);
			const auto count = rect ? 1u : 0u;
			if (depth_flags)
				storage.command_list->ClearDepthStencilView(handle, depth_flags, depth, stencil, count, rect);
			else
				storage.command_list->ClearRenderTargetView(handle, color.data(), count, rect);
			storage.pending_gpu_work = true;
		}

		static void clear_full(resource_storage& storage, ID3D12Device* device, common_surface& surface,
			D3D12_CPU_DESCRIPTOR_HANDLE handle, const std::array<float,4>& color, float depth, u8 stencil)
		{
			ensure(surface.metadata_valid() && handle.ptr);
			surface.hold_recorded_use(storage, device);
			if (surface.is_depth_surface() && surface.get_spp() > 1)
				set_sample_positions(device, storage.command_list.Get(), surface.requested_sample_pattern());
			prepare_surface_for_drawing(storage.command_list.Get(), &surface);
			auto flags = static_cast<D3D12_CLEAR_FLAGS>(0);
			if (surface.is_depth_surface())
			{
				flags = rsx::is_depth_stencil_format(surface.get_surface_depth_format())
					? static_cast<D3D12_CLEAR_FLAGS>(D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL)
					: D3D12_CLEAR_FLAG_DEPTH;
			}
			record_bound_clear(storage, device, surface.image(), handle, color, depth, stencil, flags);
			surface.note_full_depth_initialization(surface.requested_sample_pattern());
			surface.record_full_gpu_content();
		}

		// Used by the legacy path for a freshly bound image and by the
		// common store after its own transition. Does not change ownership
		// or the native state tracked by the caller.
		static std::shared_ptr<restored_surface> record_bound_guest_load(resource_storage& storage,
			ID3D12Device* device, ID3D12Resource* image, u32 address, u32 pitch,
			rsx::surface_color_format color, rsx::surface_depth_format2 zeta, bool depth,
			sample_pipeline_cache* cache, guest_color_overlay overlay = {},
			std::span<const guest_color_overlay> ordered_overlays = {}, zeta_restore_planes planes = zeta_restore_planes::all,
			bool require_native_integer_depth = false, ID3D12Resource* reserved_zeta_upload = nullptr)
		{
			const auto desc = image->GetDesc();
			const auto extent = guest_size(image);
			const bool integer_depth = zeta == rsx::surface_depth_format2::z24s8_uint || zeta == rsx::surface_depth_format2::z16_uint;
			const auto raw = depth && (integer_depth || zeta == rsx::surface_depth_format2::z16_float ||
				zeta == rsx::surface_depth_format2::z24s8_float) &&
				desc.Width == extent.width && desc.Height == extent.height
				? plan_raw_zeta_restore(device, desc) : raw_zeta_restore_plan{};
			// The shared E4M12 decoder already produces the full
			// finite [0, 1) D32 payload; integers need native words.
			ensure(!require_native_integer_depth || (depth && integer_depth && raw.bytes &&
				desc.Format == get_depth_stencil_typeless_surface_format(zeta) &&
				(zeta == rsx::surface_depth_format2::z16_uint
					? raw.depth_word == 2 && raw.plane_count == 1
					: raw.depth_word == 4 && raw.plane_count == 2)));
			const u8 raw_integer_word = integer_depth ? raw.depth_word : 0;
			const bool selective = planes != zeta_restore_planes::all;
			ensure(!selective || (raw.bytes && raw.plane_count == 2 && !overlay && ordered_overlays.empty()));
			const bool float_z24 = zeta == rsx::surface_depth_format2::z24s8_float;
			const bool stencil_only = planes == zeta_restore_planes::stencil_only;
            auto bytes=snapshot_guest_grid(image,address,pitch,color,zeta,depth,overlay,ordered_overlays,raw_integer_word,
                selective?(stencil_only?2:1):0);
            const bool use_raw=raw.bytes&&(stencil_only||!float_z24||guest_z24_float_in_unit_range(bytes));
            if(selective&&!use_raw)bytes=snapshot_guest_grid(image,address,pitch,color,zeta,depth,overlay,ordered_overlays,raw_integer_word);
            ensure(!reserved_zeta_upload||use_raw);
            auto source=describe_guest_source(image,bytes,color,zeta,depth,use_raw&&integer_depth);
            storage.recorded_objects.hold(device,image);
            if(reserved_zeta_upload)storage.recorded_objects.hold(device,reserved_zeta_upload);
            auto restored=use_raw?restore_raw_zeta(device,storage.command_list.Get(),image,raw,{},{},planes,reserved_zeta_upload,&source):
                restore_surface(device,storage.command_list.Get(),image,depth?get_depth_stencil_surface_format(zeta):get_color_surface_format(color),{},{},cache,&source);
			storage.temporary_passes.push_back(restored);
			storage.pending_gpu_work = true;
			return restored;
		}

		static auto inherited_color_region(common_surface& source, common_surface& destination, guest_color_overlap overlap)
		{
			return rsx::deferred_clipped_region<common_surface*>{
				::narrow<u16>(overlap.source.x), ::narrow<u16>(overlap.source.y),
				::narrow<u16>(overlap.destination.x), ::narrow<u16>(overlap.destination.y),
				::narrow<u16>(overlap.source.width), ::narrow<u16>(overlap.source.height), 1.f, 1.f, &destination, &source};
		}

		static bool accepts_color_inheritance(common_surface& source, common_surface& destination, guest_color_overlap overlap)
		{
			if (!overlap || !source.metadata_valid() || !destination.metadata_valid() ||
				source.is_depth_surface() || destination.is_depth_surface() ||
				source.use() != attachment_use::sampling || destination.use() != attachment_use::color_write ||
				std::max({overlap.source.x, overlap.source.y, overlap.destination.x, overlap.destination.y,
					overlap.source.width, overlap.source.height}) > UINT16_MAX)
				return false;
			const auto src = guest_surface_rows(source.get_surface_width(), source.get_surface_height(), source.get_spp(),
				source.get_rsx_pitch(), source.get_surface_color_format(), rsx::surface_depth_format2::z16_uint, false);
			const auto dst = guest_surface_rows(destination.get_surface_width(), destination.get_surface_height(), destination.get_spp(),
				destination.get_rsx_pitch(), destination.get_surface_color_format(), rsx::surface_depth_format2::z16_uint, false);
			return rectangular_color_overlap(destination.base_addr, dst, source.base_addr, src,
					destination.get_surface_color_format()) == overlap &&
				accepts_color_region(source, destination, inherited_color_region(source, destination, overlap));
		}

		static bool accepts_color_run_plan(common_surface& source, common_surface& destination, const exact_color_run_plan& plan,
			bool keep_complement = false)
		{
			if (!plan.count || !source.metadata_valid() || !destination.metadata_valid() ||
				source.is_depth_surface() || destination.is_depth_surface() ||
				source.get_spp() != 1 || destination.get_spp() != 1 ||
				source.use() != attachment_use::sampling || destination.use() != attachment_use::color_write)
				return false;
			const auto src = guest_surface_rows(source.get_surface_width(), source.get_surface_height(), source.get_spp(),
				source.get_rsx_pitch(), source.get_surface_color_format(), rsx::surface_depth_format2::z16_uint, false);
			const auto dst = guest_surface_rows(destination.get_surface_width(), destination.get_surface_height(), destination.get_spp(),
				destination.get_rsx_pitch(), destination.get_surface_color_format(), rsx::surface_depth_format2::z16_uint, false);
			const auto exact = exact_color_overlap(destination.base_addr, dst, source.base_addr, src,
				destination.get_surface_color_format());
			if (exact.covered_bytes != plan.covered_bytes || (!keep_complement && !exact.covers_source(src)) ||
				!std::equal(exact.regions().begin(), exact.regions().end(), plan.regions().begin(), plan.regions().end()))
				return false;
			return std::all_of(plan.regions().begin(), plan.regions().end(), [&](auto overlap)
			{
				return std::max({overlap.source.x, overlap.source.y, overlap.destination.x, overlap.destination.y,
					overlap.source.width, overlap.source.height}) <= UINT16_MAX &&
					accepts_color_region(source, destination, inherited_color_region(source, destination, overlap));
			});
		}

		static void inherit_color_runs(resource_storage& storage, ID3D12Device* device, common_surface& source,
			common_surface& destination, sample_pipeline_cache* cache, const exact_color_run_plan& plan)
		{
			ensure(accepts_color_run_plan(source, destination, plan));
			std::array<guest_color_overlay, exact_color_run_plan::max_regions> overlays{};
			auto view = std::span(overlays).first(plan.count);
			std::transform(plan.regions().begin(), plan.regions().end(), view.begin(), [](auto overlap) { return overlap.destination; });
			std::sort(view.begin(), view.end(), [](auto first, auto second) { return first.x < second.x; });
			std::array<color_region_copy_plan, exact_color_run_plan::max_regions> copies{};
			u64 bridge_bytes = 0;
			for (usz i = 0; i < plan.count; ++i)
			{
				const auto region = inherited_color_region(source, destination, plan.pieces[i]);
				copies[i] = prepare_color_region_copy(device, source, destination, region);
				bridge_bytes = std::max(bridge_bytes, copies[i].bridge_bytes);
			}
			const auto bridge = reserve_color_copy_bridge(device, bridge_bytes);
			record_bound_guest_load(storage, device, destination.image(), destination.base_addr,
				destination.get_rsx_pitch(), destination.get_surface_color_format(), rsx::surface_depth_format2::z16_uint,
				false, cache, {}, view);
			for (usz i = 0; i < plan.count; ++i)
				copy_color_region(storage, device, source, destination,
					inherited_color_region(source, destination, plan.pieces[i]), copies[i], bridge.Get());
			destination.record_composed_gpu_content();
		}

		// Caller must commit source-only runs before transferring authority.
		static void inherit_color_overlap(resource_storage& storage, ID3D12Device* device,
			common_surface& source, common_surface& destination, sample_pipeline_cache* cache, guest_color_overlap overlap,
			const color_region_copy_plan& plan, ID3D12Resource* bridge)
		{
			ensure(accepts_color_inheritance(source, destination, overlap));
			record_bound_guest_load(storage, device, destination.image(), destination.base_addr,
				destination.get_rsx_pitch(), destination.get_surface_color_format(),
				rsx::surface_depth_format2::z16_uint, false, cache, overlap.destination);
			copy_color_region(storage, device, source, destination, inherited_color_region(source, destination, overlap), plan, bridge);
			destination.record_composed_gpu_content();
		}

		// This sets the whole image but does not commit descriptor state:
		// partial inheritance keeps deferred references until all overlays land.
		static void set_guest_background(resource_storage& storage, ID3D12Device* device,
			common_surface& destination, sample_pipeline_cache* cache)
		{
			ensure(destination.metadata_valid() && !destination.uses_tiled_guest_storage());
			const bool depth = destination.is_depth_surface();
			const auto color = depth ? rsx::surface_color_format::a8r8g8b8 : destination.get_surface_color_format();
			const auto zeta = depth ? destination.get_surface_depth_format() : rsx::surface_depth_format2::z16_uint;
			destination.hold_recorded_use(storage, device);
			if (depth && destination.get_spp() > 1)
				set_sample_positions(device, storage.command_list.Get(), destination.requested_sample_pattern());
			prepare_surface_for_drawing(storage.command_list.Get(), &destination);
			record_bound_guest_load(storage, device, destination.image(), destination.base_addr,
				destination.get_rsx_pitch(), color, zeta, depth, cache);
			destination.note_full_depth_initialization(destination.requested_sample_pattern());
		}

		// For new attachments whose guest memory has already been resolved
		// by the owning context. No caller may use this to bypass dirty GPU data.
		static void restore_guest_content(resource_storage& storage, ID3D12Device* device,
			common_surface& destination, sample_pipeline_cache* cache)
		{
			set_guest_background(storage, device, destination, cache);
			destination.record_full_gpu_content();
			destination.record_guest_visibility();
		}

		enum class guest_background { not_proven_current, current };

		struct resolved_color_source
		{
			common_surface* image = nullptr;
			u16 x = 0, y = 0;
		};

		// Follow a requested rectangle through virgin single-parent views.
		// The row pitches and first guest byte match on every link, so
		// the exact same bytes are borrowed on all subsequent rows.
		static resolved_color_source resolve_color_chain_region(common_surface& first,
			u32 x, u32 y, u32 width, u32 height, usz min_links, const ID3D12Resource* excluded = nullptr)
		{
			const auto native_grid = [](const common_surface& view)
			{
				return view.metadata_valid() && !view.is_depth_surface() && view.get_spp() == 1 &&
					view.width() == view.get_surface_width() && view.height() == view.get_surface_height() &&
					view.guest_pitched_bytes() <= (1ull << 32) - view.base_addr;
			};
			const auto fits = [](const common_surface& view, u32 left, u32 top, u32 w, u32 h)
			{
				return w && h && u64(left) + w <= view.width() && u64(top) + h <= view.height();
			};
			if (!native_grid(first) || first.image() == excluded || !fits(first, x, y, width, height))
				return {};
			const auto word = rsx::get_format_block_size_in_bytes(first.get_surface_color_format());
			const auto guest_byte = [word](const common_surface& view, u32 left, u32 top)
			{
				return u64(view.base_addr) + u64(top) * view.get_rsx_pitch() + u64(left) * word;
			};
			std::array<common_surface*, 8> visited{};
			usz count = 0;
			auto* node = &first;
			while (node->dirty())
			{
				if (count == visited.size() || node->old_contents.size() != 1 ||
					node->last_use_tag || node->guest_needs_writeback())
					return {};
				visited[count++] = node;
				auto region = node->old_contents.front();
				auto* source = region.source;
				if (!source || !native_grid(*source) || source->image() == excluded ||
					std::any_of(visited.begin(), visited.begin() + count, [source](const auto* prior)
						{ return prior->image() == source->image(); }) ||
					!same_guest_format(*source, first) || source->get_aa_mode() != first.get_aa_mode() ||
					source->ctx != first.ctx || source->get_rsx_pitch() != first.get_rsx_pitch() ||
					source->image()->GetDesc().Format != first.image()->GetDesc().Format ||
					(region.target && region.target != node))
					return {};
				if (!region.width)
					region.init_transfer(node);
				if (region.transfer_scale_x != 1.f || region.transfer_scale_y != 1.f ||
					!fits(*node, region.dst_x, region.dst_y, region.width, region.height) ||
					!fits(*source, region.src_x, region.src_y, region.width, region.height) ||
					x < region.dst_x || y < region.dst_y ||
					u64(x) + width > u64(region.dst_x) + region.width ||
					u64(y) + height > u64(region.dst_y) + region.height)
					return {};
				const u32 sx = u32(region.src_x) + (x - region.dst_x);
				const u32 sy = u32(region.src_y) + (y - region.dst_y);
				if (guest_byte(*node, x, y) != guest_byte(*source, sx, sy))
					return {};
				x = sx;
				y = sy;
				node = source;
			}
			if (count < min_links || !node->last_use_tag || x > UINT16_MAX || y > UINT16_MAX)
				return {};
			return {node, static_cast<u16>(x), static_cast<u16>(y)};
		}

		// Resolve a requested rectangle through virgin intermediate views.
		// Every node must supply a complete disjoint partition; the caller
		// sees no leaves until the entire traversal has been proven.
		static bool append_color_branch_regions(const rsx::deferred_clipped_region<common_surface*>& request,
			common_surface& destination, std::vector<rsx::deferred_clipped_region<common_surface*>>& result,
			usz& remaining_visits)
		{
			using region_type = rsx::deferred_clipped_region<common_surface*>;
			const auto native_grid = [](const common_surface& view)
			{
				return view.metadata_valid() && !view.is_depth_surface() && view.get_spp() == 1 &&
					view.width() == view.get_surface_width() && view.height() == view.get_surface_height() &&
					view.guest_pitched_bytes() <= (1ull << 32) - view.base_addr;
			};
			const auto fits = [](const common_surface& view, u32 x, u32 y, u32 w, u32 h)
			{
				return w && h && u64(x) + w <= view.width() && u64(y) + h <= view.height();
			};
			const auto& first = *request.source;
			if (!native_grid(first) || !native_grid(destination) || (request.target && request.target != &destination) ||
				first.ctx != destination.ctx || first.get_rsx_pitch() != destination.get_rsx_pitch() ||
				request.transfer_scale_x != 1.f || request.transfer_scale_y != 1.f ||
				!fits(destination, request.dst_x, request.dst_y, request.width, request.height))
				return false;
			const auto word = rsx::get_format_block_size_in_bytes(first.get_surface_color_format());
			const auto guest_byte = [word](const common_surface& view, u32 x, u32 y)
			{
				return u64(view.base_addr) + u64(y) * view.get_rsx_pitch() + u64(x) * word;
			};
			if (word != rsx::get_format_block_size_in_bytes(destination.get_surface_color_format()))
				return false;

			constexpr usz max_parents = 16, max_links = 8, max_expanded_regions = 64;
			std::array<const ID3D12Resource*, max_links> path{};
			std::vector<region_type> leaves;
			const auto visit = [&](const auto& self, common_surface& view, u32 x, u32 y, u32 dx, u32 dy,
				u32 w, u32 h, usz depth) -> bool
			{
				if (!remaining_visits || !native_grid(view) || view.image() == destination.image() ||
					std::find(path.begin(), path.begin() + depth, view.image()) != path.begin() + depth ||
					!same_guest_format(view, first) || view.get_aa_mode() != first.get_aa_mode() ||
					view.ctx != first.ctx || view.get_rsx_pitch() != first.get_rsx_pitch() ||
					view.image()->GetDesc().Format != first.image()->GetDesc().Format ||
					!fits(view, x, y, w, h) || !fits(destination, dx, dy, w, h) ||
					guest_byte(view, x, y) != guest_byte(destination, dx, dy))
					return false;
				--remaining_visits;
				if (!view.dirty())
				{
					if (!view.last_use_tag || result.size() + leaves.size() >= max_expanded_regions)
						return false;
					leaves.push_back({static_cast<u16>(x), static_cast<u16>(y),
						static_cast<u16>(dx), static_cast<u16>(dy), static_cast<u16>(w), static_cast<u16>(h),
						1.f, 1.f, &destination, &view});
					return true;
				}
				if (depth == max_links || view.last_use_tag || view.guest_needs_writeback() ||
					view.old_contents.empty() || view.old_contents.size() > max_parents)
					return false;

				path[depth] = view.image();
				struct piece
				{
					common_surface* source;
					u32 sx, sy, dx, dy, width, height;
				};
				std::array<piece, max_parents> partition{};
				usz count = 0;
				u64 area = 0;
				for (auto parent : view.old_contents)
				{
					if (parent.target && parent.target != &view)
						return false;
					if (!parent.width)
					{
						// Common implicit geometry refers to the first
						// predecessor and is not defined for several parents.
						if (view.old_contents.size() != 1 || !parent.source ||
							!native_grid(*parent.source) || !same_guest_format(*parent.source, view))
							return false;
						parent.init_transfer(&view);
					}
					if (parent.transfer_scale_x != 1.f || parent.transfer_scale_y != 1.f ||
						!fits(view, parent.dst_x, parent.dst_y, parent.width, parent.height))
						return false;
					const u32 left = std::max<u32>(x, parent.dst_x);
					const u32 top = std::max<u32>(y, parent.dst_y);
					const u32 right = std::min<u32>(x + w, u32(parent.dst_x) + parent.width);
					const u32 bottom = std::min<u32>(y + h, u32(parent.dst_y) + parent.height);
					if (left >= right || top >= bottom)
						continue;
					if (!parent.source)
						return false;
					const piece next{parent.source, u32(parent.src_x) + left - parent.dst_x,
						u32(parent.src_y) + top - parent.dst_y, dx + left - x, dy + top - y,
						right - left, bottom - top};
					const guest_color_overlay rect{next.dx, next.dy, next.width, next.height};
					for (usz i = 0; i < count; ++i)
					{
						const auto& prior = partition[i];
						if (rect.intersects({prior.dx, prior.dy, prior.width, prior.height}))
							return false;
					}
					partition[count++] = next;
					area += u64(next.width) * next.height;
				}
				if (area != u64(w) * h)
					return false;
				for (usz i = 0; i < count; ++i)
				{
					const auto& p = partition[i];
					if (!self(self, *p.source, p.sx, p.sy, p.dx, p.dy, p.width, p.height, depth + 1))
						return false;
				}
				return true;
			};
			if (!visit(visit, *request.source, request.src_x, request.src_y,
					request.dst_x, request.dst_y, request.width, request.height, 0))
				return false;
			result.insert(result.end(), leaves.begin(), leaves.end());
			return true;
		}

		// Materialize deferred common RSX regions without claiming unsupported
		// formats/scaling or dropping source ownership on a fallback. A false
		// return issues no GPU commands and leaves the old regions unchanged.
		static bool materialize_inheritance(resource_storage& storage, ID3D12Device* device,
			common_surface& destination, sample_pipeline_cache* cache, guest_background background)
		{
			if (!destination.metadata_valid() || destination.old_contents.empty())
				return false;

			if (!destination.is_depth_surface() && destination.get_spp() == 1 &&
				destination.width() == destination.get_surface_width() &&
				destination.height() == destination.get_surface_height())
			{
				const auto resolved = resolve_color_chain_region(destination, 0, 0, destination.width(), destination.height(), 2);
				if (auto* leaf = resolved.image; leaf && !resolved.x && !resolved.y)
				{
					const auto producer_tag = leaf->last_use_tag;
					if (inherit_full_compatible(storage, device, *leaf, destination))
					{
						// This materializes an existing value; writing the
						// copy must not manufacture a newer guest producer.
						destination.last_use_tag = producer_tag;
						return true;
					}
				}
			}

			const auto& pending = destination.old_contents;
			std::vector<rsx::deferred_clipped_region<common_surface*>> transfers;
			transfers.reserve(pending.size());
			bool has_indirect_source = false;
			usz remaining_branch_visits = 64;
			for (auto region : pending)
			{
				if (!region.source || !region.source->metadata_valid() || region.source == &destination)
					return false;
				if (!region.width)
				{
					// Common implicit overlap is defined relative to
					// old_contents[0]. Multiple implicit regions need a
					// different intersection, not reuse of that first one.
					if (!transfers.empty() ||
						region.source->get_bpp() != destination.get_bpp() ||
						region.source->get_spp() != destination.get_spp())
						return false;
					region.init_transfer(&destination);
				}
				if (!region.width || !region.height)
					return false;
				if (region.source->dirty())
				{
					// The borrowed rectangle must fit every ancestor.
					// Keep the destination coordinates and replace only
					// the source and its composed offset.
					if (destination.is_depth_surface())
						return false;
					const auto resolved = resolve_color_chain_region(*region.source,
						region.src_x, region.src_y, region.width, region.height, 1, destination.image());
					has_indirect_source = true;
					if (!resolved.image)
					{
						if (!append_color_branch_regions(region, destination, transfers, remaining_branch_visits))
							return false;
						continue;
					}
					region.source = resolved.image;
					region.src_x = resolved.x;
					region.src_y = resolved.y;
				}
				transfers.push_back(region);
			}
			if (has_indirect_source && transfers.size() > 64)
				return false;
			if (transfers.size() == 1 && !has_indirect_source)
			{
				const auto& region = transfers.front();
				if (!region.src_x && !region.src_y && !region.dst_x && !region.dst_y &&
					region.transfer_scale_x == 1.f && region.transfer_scale_y == 1.f &&
					region.width == destination.width() && region.height == destination.height() &&
					region.width == region.source->width() && region.height == region.source->height() &&
					inherit_full_compatible(storage, device, *region.source, destination))
					return true;
			}

			// Skip the guest background only for a virgin destination whose
			// complete active image comes from proven guest bytes.
			// This is not authority over the pitch padding.
			bool exact_cover = transfers.size() <= 64 && destination.ctx &&
				!destination.last_use_tag && !destination.guest_needs_writeback() &&
				!(destination.state_flags & rsx::surface_state_flags::force_data_load);
			u64 covered_texels = 0;
			for (const auto& region : transfers)
			{
				const auto& source = *region.source;
				if (!accepts_color_region(source, destination, region))
					return false;
				if (!exact_cover)
					continue;
				const auto word = rsx::get_format_block_size_in_bytes(destination.get_surface_color_format());
				const auto byte_at = [word](const common_surface& view, u16 x, u16 y)
				{
					return u64(view.base_addr) + u64(y) * view.get_rsx_pitch() + u64(x) * word;
				};
				exact_cover = word && source.last_use_tag && source.ctx == destination.ctx &&
					word == rsx::get_format_block_size_in_bytes(source.get_surface_color_format()) &&
					u64(source.width()) * word <= source.get_rsx_pitch() &&
					u64(destination.width()) * word <= destination.get_rsx_pitch() &&
					source.guest_pitched_bytes() <= (1ull << 32) - source.base_addr &&
					destination.guest_pitched_bytes() <= (1ull << 32) - destination.base_addr &&
					(source.get_rsx_pitch() == destination.get_rsx_pitch() || region.height == 1) &&
					byte_at(source, region.src_x, region.src_y) == byte_at(destination, region.dst_x, region.dst_y);
				covered_texels += u64(region.width) * region.height;
			}
			exact_cover &= covered_texels >= u64(destination.width()) * destination.height();
			bool redundant_overlap = false;

			// Separate tags order RSX inheritance. The same tag may be
			// shared by several MRTs from a single draw; vector order
			// cannot decide which of their overlapping texels is newer.
			for (usz i = 0; i < transfers.size(); ++i)
				for (usz j = 0; j < i; ++j)
				{
					const auto& a = transfers[j];
					const auto& b = transfers[i];
					if (!guest_color_overlay{a.dst_x, a.dst_y, a.width, a.height}.intersects(
							{b.dst_x, b.dst_y, b.width, b.height}))
						continue;
					if (a.source == b.source && s32(a.src_x) - a.dst_x == s32(b.src_x) - b.dst_x &&
						s32(a.src_y) - a.dst_y == s32(b.src_y) - b.dst_y)
					{
						redundant_overlap = true; // both read the same source texels
						continue;
					}
					exact_cover = false;
					// Keep the existing tag rule for direct sources only.
					// If a plan contains indirection, require disjoint
					// output or precisely the same source texels.
					if (!has_indirect_source && !a.source->has_composite_inheritance() &&
						!b.source->has_composite_inheritance() && a.source->last_use_tag != b.source->last_use_tag)
						continue;
					return false;
				}
			if (exact_cover && redundant_overlap)
			{
				// Area alone double-counts redundant transfers. Sweep the
				// union over active texels, never over guest pitch padding.
				std::array<rsx::surface_grid_rect, 64> regions{};
				for (usz i = 0; i < transfers.size(); ++i)
				{
					const auto& region = transfers[i];
					regions[i] = {region.dst_x, region.dst_y, region.width, region.height};
				}
				exact_cover = rsx::surface_grid_fully_covered(destination.width(), destination.height(),
					std::span<const rsx::surface_grid_rect>{regions.data(), transfers.size()});
			}
			if (!exact_cover && background != guest_background::current)
				return false;

			std::stable_sort(transfers.begin(), transfers.end(), [](const auto& a, const auto& b)
			{
				return a.source->last_use_tag < b.source->last_use_tag;
			});
			std::vector<color_region_copy_plan> copies;
			copies.reserve(transfers.size());
			u64 bridge_bytes = 0;
			for (const auto& region : transfers)
			{
				copies.push_back(prepare_color_region_copy(device, *region.source, destination, region));
				bridge_bytes = std::max(bridge_bytes, copies.back().bridge_bytes);
			}
			const auto bridge = reserve_color_copy_bridge(device, bridge_bytes);
			if (exact_cover)
			{
				destination.hold_recorded_use(storage, device);
				prepare_surface_for_drawing(storage.command_list.Get(), &destination);
			}
			else
			{
				set_guest_background(storage, device, destination, cache);
			}
			for (usz i = 0; i < transfers.size(); ++i)
				copy_color_region(storage, device, *transfers[i].source, destination, transfers[i], copies[i], bridge.Get());
			destination.record_composed_gpu_content();
			return true;
		}

		// Packing is shared by active watched surfaces and the staged
		// DMA writer, including the separate stencil plane of native DSVs.
		static std::vector<std::byte> pack_bound_guest_grid(resource_storage& storage, ID3D12Device* device,
			ID3D12CommandQueue* queue, d3d12_data_heap& readback, ID3D12Resource* image,
			D3D12_RESOURCE_STATES state, sample_pattern pattern, sample_pipeline_cache* cache,
			rsx::surface_color_format color, rsx::surface_depth_format2 depth, bool is_depth, bool preserve_d32_bits = false)
		{
			const auto desc = image->GetDesc();
			const auto extent = guest_size(image);
			const auto grid = guest_surface_rows(extent.width, extent.height, desc.SampleDesc.Count,
				UINT32_MAX, color, depth, is_depth);
			ensure(grid.valid());
			const u64 expected = grid.packed_bytes();
			if (!is_depth)
			{
				auto packed = rsx::download_color_surface(image, color, device, queue, readback, storage, state, pattern, cache);
				ensure(packed.size() == expected);
				return packed;
			}

			auto planes = rsx::download_depth_surface(image, depth, device, queue, readback, storage, state, pattern, cache, true, preserve_d32_bits);
			ensure(planes[0].size() == expected);
			if (rsx::is_depth_stencil_format(depth))
			{
				// Depth/stencil travel as separate native planes. Guest
				// z24s8 words merge them only after both planes are present.
				ensure(planes[1].size() == expected / 4);
				for (usz i = 0; i < planes[1].size(); ++i)
					planes[0][4 * i + 3] = planes[1][i];
			}
			else
				ensure(planes[1].empty());
			return std::move(planes[0]);
		}

		static constexpr u32 tiled_color_word(rsx::surface_color_format format)
		{
			switch (format)
			{
			case rsx::surface_color_format::a8r8g8b8:
			case rsx::surface_color_format::a8b8g8r8: return 4;
			case rsx::surface_color_format::r5g6b5:
			case rsx::surface_color_format::g8b8: return 2;
			default: return 0;
			}
		}

		struct tiled_owner_seed
		{
			tile_transfer_plan plan;
			rsx::fw_device_state::tile_write_mapping_lease mapping_lease;
			tile_transfer_backing_stamp backing;
			std::vector<guest_pages::range> physical_pages;
		};

		// Geometry alone cannot prove backing identity. This is an early
		// rejection; arming still independently claims the physical pages
		// and revalidates both backing stamps.
		static bool disjoint_tiled_attachment_plans(const tile_transfer_plan& a, const tile_transfer_plan& b)
		{
			const u64 a_end = u64(a.tile.base_address) + a.tile.descriptor.size;
			const u64 b_end = u64(b.tile.base_address) + b.tile.descriptor.size;
			return a.word && b.word && a.tile.slot != b.tile.slot &&
				(a_end <= b.tile.base_address || b_end <= a.tile.base_address) &&
				!a.logical_range.overlaps(b.logical_range) &&
				a.rows == b.rows && a.row_bytes / a.word == b.row_bytes / b.word;
		}

		struct tiled_color_owner_seed : tiled_owner_seed
		{
			rsx::surface_color_format color;
		};

		static bool only_replaceable_surface_hits(guest_pages& pages, u32 address, u32 length, u64 replaceable_key)
		{
			const auto hits = pages.surface_hits(address, length);
			return std::all_of(hits.begin(), hits.end(), [&](u64 hit) { return replaceable_key && hit == replaceable_key; });
		}

		// Prepare one owner's exact geometry without reading
		// payload bytes, allocating a GPU image or installing watches. The
		// renderer must already exclude mediated CPU access and competing
		// write owners. Revalidate the VM stamp when arming the watches.
		static std::optional<tiled_owner_seed> prepare_tiled_owner(
			rsx::fw_device_state& fw, const rsx::framebuffer_memory_source& source,
			u32 address, rsx::surface_row_span rows, u32 word, guest_pages& pages, u64 replaceable_key = 0)
		{
			if (!word || !source.is_main_for(address))
				return {};
			auto plan = plan_tile_transfer(fw, source.offset, address, rows, word);
			if (!plan)
				return {};

			const auto pin_range = tile_transfer_pin_range(*plan);
			if (!pin_range || !only_replaceable_surface_hits(pages, plan->tile.base_address, plan->tile.descriptor.size, replaceable_key))
				return {};
			auto physical = tile_transfer_watch_ranges(*plan);
			const auto envelope = utils::address_range32::start_length(pin_range->address, static_cast<u32>(pin_range->size));
			auto lease = fw.acquire_tile_write_mapping(plan->tile, plan->logical_range, plan->io_offset, envelope);
			if (!lease)
				return {};

			std::optional<tile_transfer_backing_stamp> backing;
			{
				const vm::mapped_range_pin pin(pin_range->address, static_cast<u32>(pin_range->size), true);
				if (!pin)
					return {};
				const auto mapping = fw.read_tile_mapping();
				backing = stamp_tile_transfer_backing(pin, mapping, *plan);
				if (!backing)
					return {};
			}

			return tiled_owner_seed{std::move(*plan), std::move(*lease), *backing, std::move(physical)};
		}

		static std::optional<tiled_color_owner_seed> prepare_tiled_color_owner(
			rsx::fw_device_state& fw, const rsx::framebuffer_memory_source& source,
			u32 address, rsx::surface_row_span rows, rsx::surface_color_format color, guest_pages& pages, u64 replaceable_key = 0)
		{
			auto seed = prepare_tiled_owner(fw, source, address, rows, tiled_color_word(color), pages, replaceable_key);
			if (!seed)
				return {};
			return tiled_color_owner_seed{std::move(*seed), color};
		}

		static std::optional<std::vector<std::byte>> gather_tiled_owner_snapshot(const rsx::fw_device_state& fw,
			const tiled_owner_seed& seed, guest_pages& pages, u64 key)
		{
			const auto& plan = seed.plan;
			const auto range = tile_transfer_pin_range(plan);
			if (!range || !seed.mapping_lease.covers(fw, plan.tile, plan.logical_range, plan.io_offset) ||
				!pages.has_exclusive_surface_ranges(key, seed.physical_pages))
				return {};

			// A prepare-time VM stamp is not a payload snapshot.
			std::vector<std::byte> dense(plan.packed_bytes);
			std::optional<rsx::exact_main_reservation> reservation;
			if (g_cfg.core.rsx_accurate_res_access)
			{
				const auto spans = rsx::plan_main_reservation_spans(
					utils::address_range32::start_length(range->address, static_cast<u32>(range->size)), {}, 33u << 20);
				if (!spans)
					return {};
				reservation.emplace(*spans);
			}
			const vm::mapped_range_pin pin(range->address, static_cast<u32>(range->size), false);
			if (!pin)
				return {};
			const auto mapping = fw.read_tile_mapping();
			if (!tile_transfer_backing_matches(pin, plan, seed.backing) || !gather_tile_transfer(pin, mapping, plan, dense))
				return {};
			return dense;
		}

		using linear_owner_lease = std::variant<rsx::fw_device_state::local_write_mapping_lease,
			rsx::fw_device_state::main_linear_write_lease>;
		struct local_linear_owner_seed
		{
			local_linear_transfer_plan plan;
			linear_owner_lease lease;
			std::vector<u64> revisions;
			std::vector<guest_pages::range> physical_pages;

			bool is_main() const { return std::holds_alternative<rsx::fw_device_state::main_linear_write_lease>(lease); }
			std::optional<rsx::tile_io_invalidations> vm_losses(
				const rsx::fw_device_state::tile_mapping_read_guard& mapping) const
			{
				if (const auto* main = std::get_if<rsx::fw_device_state::main_linear_write_lease>(&lease))
					return mapping.main_linear_vm_losses(*main, plan.offset, plan.range);
				return mapping.local_vm_losses(std::get<rsx::fw_device_state::local_write_mapping_lease>(lease),
					plan.offset, plan.range);
			}
		};

		struct local_depth_owner_seed : local_linear_owner_seed
		{
			rsx::surface_depth_format2 depth;
		};

		static bool linear_owner_backing_matches(const vm::mapped_range_pin& pin,
			const local_linear_owner_seed& seed, u32 address, u32 size)
		{
			return linear_backing_revisions_match(pin, seed.plan.range, seed.revisions, seed.is_main(), address, size);
		}

		static bool linear_owner_backing_current(const rsx::fw_device_state::tile_mapping_read_guard& mapping,
			const vm::mapped_range_pin& pin, const local_linear_owner_seed& seed)
		{
			const auto& range = seed.plan.range;
			const auto losses = seed.vm_losses(mapping);
			return losses && !losses->all && !losses->count &&
				linear_owner_backing_matches(pin, seed, range.start, range.length());
		}

		static std::optional<local_linear_owner_seed> prepare_local_linear_owner(rsx::fw_device_state& fw,
			const rsx::framebuffer_memory_source& source, u32 address, rsx::surface_row_span grid,
			u32 word, guest_pages& pages, bool transparent_tile, bool allow_main = false, u64 replaceable_key = 0)
		{
			const bool main = source.is_main_for(address);
			if (main ? (!allow_main || transparent_tile) : !source.is_local_for(address))
				return {};
			auto plan = plan_local_linear_transfer(source.offset, address, grid, word);
			if (!plan)
				return {};
			const auto range = plan->range;
			if (!only_replaceable_surface_hits(pages, range.start, range.length(), replaceable_key))
				return {};
			std::optional<linear_owner_lease> lease;
			if (main)
			{
				if (auto acquired = fw.acquire_main_linear_write(source.offset, range))
					lease.emplace(std::move(*acquired));
			}
			else if (auto acquired = fw.acquire_local_write_mapping(source.offset, range,
				transparent_tile ? grid.pitch : 0, transparent_tile ? grid.row_bytes : 0))
				lease.emplace(std::move(*acquired));
			if (!lease)
				return {};
			auto physical = transfer_run_watch_ranges(plan->runs);
			const u32 count = main ? vm::mapped_range_pin::backing_revision_count(range.start, range.length())
				: vm::mapped_range_pin::video_backing_revision_count(range.start, range.length());
			if (!count)
				return {};
			local_linear_owner_seed seed{std::move(*plan), std::move(*lease), std::vector<u64>(count), std::move(physical)};
			// Destroy guards before releasing the lease, including on failure.
			const vm::mapped_range_pin pin(range.start, range.length(), true);
			if (!pin)
				return {};
			const auto mapping = fw.read_tile_mapping();
			const auto losses = seed.vm_losses(mapping);
			if (!losses || losses->all || losses->count)
				return {};
			const bool backed = main ? pin.read_private_backing_revisions(range.start, range.length(), seed.revisions)
				: pin.read_private_video_backing_revisions(range.start, range.length(), seed.revisions);
			if (!backed)
				return {};
			return seed;
		}

		static std::optional<local_depth_owner_seed> prepare_local_depth_owner(rsx::fw_device_state& fw,
			const rsx::framebuffer_memory_source& source, u32 address, rsx::surface_row_span grid,
			rsx::surface_depth_format2 depth, guest_pages& pages, bool transparent_tile = false,
			bool allow_main = false, u64 replaceable_key = 0)
		{
			auto seed = prepare_local_linear_owner(fw, source, address, grid,
				tiled_integer_depth_word(depth), pages, transparent_tile, allow_main, replaceable_key);
			if (!seed)
				return {};
			return local_depth_owner_seed{std::move(*seed), depth};
		}

		static std::optional<std::vector<std::byte>> gather_local_owner_snapshot(const rsx::fw_device_state& fw,
			const local_linear_owner_seed& seed, guest_pages& pages, u64 key)
		{
			if (!pages.has_exclusive_surface_ranges(key, seed.physical_pages))
				return {};
			const auto& plan = seed.plan;
			const auto& range = plan.range;
			std::vector<std::byte> dense(plan.grid.packed_bytes());
			std::optional<rsx::exact_main_reservation> reservation;
			if (seed.is_main())
			{
				const auto spans = rsx::plan_main_reservation_spans(range, {}, 33u << 20);
				if (!spans)
					return {};
				reservation.emplace(*spans);
			}
			const vm::mapped_range_pin pin(range.start, range.length(), false);
			if (!pin)
				return {};
			const auto mapping = fw.read_tile_mapping();
			if (!linear_owner_backing_current(mapping, pin, seed))
				return {};
			for (const auto& run : plan.runs)
				std::memcpy(dense.data() + run.packed, vm::get_super_ptr<const std::byte>(run.address), run.length);
			return dense;
		}

		static u64 expanded_integer_zeta_upload_bytes(rsx::surface_row_span grid, u32 word)
		{
			const u64 columns = grid.row_bytes / word;
			const u64 depth_bytes = ((columns * sizeof(float) + 255) & ~255ull) * grid.rows;
			return word == 4
				? ((depth_bytes + 511) & ~511ull) + ((columns + 255) & ~255ull) * grid.rows
				: depth_bytes;
		}

		// At MSAA, D24S8 is admitted only with guest depth unused.
		// Restore stencil samples; scratch depth is neither tested nor published.
		static void restore_expanded_integer_zeta(common_surface_batch batch, common_surface& destination,
			std::span<const std::byte> dense, u32 word)
		{
            auto source=describe_guest_source(destination.image(),dense,destination.get_surface_color_format(),
                word==4?rsx::surface_depth_format2::z24s8_uint:rsx::surface_depth_format2::z16_uint,true);
            if(word==4)source.codec=transfer_codec::zero; // This route admits unused guest depth only.
            record_tiled_sample_restore(batch,destination,word==4?DXGI_FORMAT_D24_UNORM_S8_UINT:DXGI_FORMAT_D16_UNORM,{},{},&source);
		}

		// Only the owner may call this, after installing its physical-page
		// claim. Upload records no GPU work while the guest guards are held.
		static bool record_local_depth_restore(common_surface_batch batch, const rsx::fw_device_state& fw,
			common_surface& destination, const local_depth_owner_seed& seed, guest_pages& pages, u64 key, UINT64& budget)
		{
			const auto& plan = seed.plan;
			const auto depth = seed.depth;
			const u32 word = plan.word;
			if (!batch.device || !destination.metadata_valid() || !destination.is_depth_surface() ||
				destination.use() != attachment_use::depth_write || destination.get_surface_depth_format() != depth ||
				destination.guest_needs_writeback() || destination.has_composite_inheritance() ||
				!destination.old_contents.empty() || destination.base_addr != plan.range.start ||
				destination.get_rsx_pitch() != plan.grid.pitch)
				return false;
			auto* image = destination.image();
			const auto desc = image->GetDesc();
			const auto guest = guest_size(image);
			const auto samples = desc.SampleDesc.Count;
			const auto grid = guest_surface_rows(guest.width, guest.height, samples, plan.grid.pitch,
				rsx::surface_color_format::a8r8g8b8, depth, true);
			if (desc.Format != get_depth_stencil_typeless_surface_format(depth) ||
				(samples != 1 && samples != 2 && samples != 4) || destination.get_spp() != samples ||
				desc.Width != guest.width || desc.Height != guest.height ||
				!grid.valid() || grid.row_bytes != plan.grid.row_bytes || grid.rows != plan.grid.rows)
				return false;
			if (samples > 1)
			{
				const u64 padded = expanded_integer_zeta_upload_bytes(grid, word);
				if (!padded || padded > budget)
					return false;
				const auto dense = gather_local_owner_snapshot(fw, seed, pages, key);
				if (!dense)
					return false;
				restore_expanded_integer_zeta(batch, destination, *dense, word);
				budget -= padded;
				return true;
			}
			const auto raw = plan_raw_zeta_restore(batch.device, desc);
			if (!raw.bytes || raw.bytes > budget || raw.depth_word != word || raw.plane_count != (word == 2 ? 1u : 2u))
				return false;
			auto dense = gather_local_owner_snapshot(fw, seed, pages, key);
			if (!dense)
				return false;
			auto encoded=describe_guest_source(image,*dense,destination.get_surface_color_format(),destination.get_surface_depth_format(),true,true);
			destination.hold_recorded_use(batch.storage, batch.device);
			auto restored = restore_raw_zeta(batch.device, batch.storage.command_list.Get(), image, raw, {},{},zeta_restore_planes::all,nullptr,&encoded);
			batch.storage.temporary_passes.push_back(std::move(restored));
			batch.storage.pending_gpu_work = true;
			budget -= raw.bytes;
			return true;
		}

		static void record_tiled_sample_restore(common_surface_batch batch, common_surface& destination,
			DXGI_FORMAT typed, std::span<const std::byte> pixels, std::span<const std::byte> stencil = {}, const guest_surface_source* encoded=nullptr)
		{
			const auto pattern = destination.requested_sample_pattern();
			set_sample_positions(batch.device, batch.storage.command_list.Get(), pattern);
			auto& retained = batch.storage.temporary_passes.emplace_back();
			try
			{
				retained = restore_surface(batch.device, batch.storage.command_list.Get(), destination.image(),
					typed, pixels, stencil, batch.cache,encoded);
			}
			catch (...)
			{
				batch.storage.temporary_passes.pop_back();
				throw;
			}
			batch.storage.pending_gpu_work = true;
			destination.note_full_depth_initialization(pattern);
		}

		// The owner must be visible to fault handling and protected by
		// an exclusive watch before the final capture. The caller keeps
		// CPU leases excluded until the upload has been recorded.
		static bool restore_tiled_color_owner(common_surface_batch batch, const rsx::fw_device_state& fw,
			common_surface& destination, const tiled_owner_seed& seed, guest_pages& pages, u64 key, UINT64& budget)
		{
			const auto color = destination.get_surface_color_format();
			const u32 word = tiled_color_word(color);
			const auto& plan = seed.plan;
			if (!word || !batch.device || !destination.metadata_valid() || destination.is_depth_surface() ||
				destination.guest_needs_writeback() || destination.has_composite_inheritance() ||
				destination.base_addr != plan.logical_range.start || destination.get_rsx_pitch() != plan.tile.descriptor.pitch ||
				!seed.mapping_lease.covers(fw, plan.tile, plan.logical_range, plan.io_offset) ||
				!pages.has_exclusive_surface_ranges(key, seed.physical_pages))
				return false;

			auto* image = destination.image();
			const auto native = image->GetDesc();
			const auto guest = guest_size(image);
			const auto samples = native.SampleDesc.Count;
			if (samples != destination.get_spp())
				return false;
			if (samples > 1)
			{
				const auto grid = guest_surface_rows(guest.width, guest.height, samples, plan.tile.descriptor.pitch,
					color, rsx::surface_depth_format2::z16_uint, false);
				const u64 upload_size = ((u64(grid.row_bytes) + 255) & ~255ull) * grid.rows;
				if ((samples != 2 && samples != 4) || color != rsx::surface_color_format::a8r8g8b8 ||
					native.Format != get_color_surface_format(color) || native.Width != guest.width ||
					native.Height != guest.height || !grid.valid() || grid.row_bytes != plan.row_bytes ||
					grid.rows != plan.rows || grid.packed_bytes() != plan.packed_bytes || plan.word != word ||
					!upload_size || upload_size > budget)
					return false;

				auto dense = gather_tiled_owner_snapshot(fw, seed, pages, key);
				if (!dense)
					return false;
				auto encoded=describe_guest_source(image,*dense,color,rsx::surface_depth_format2::z16_uint,false);
				destination.transition_recorded(batch, attachment_use::color_write);
				record_tiled_sample_restore(batch, destination, native.Format, {},{},&encoded);
				budget -= upload_size;
				destination.record_full_gpu_content();
				destination.record_tiled_guest_visibility();
				return true;
			}

			const bool exact_abgr8 = color == rsx::surface_color_format::a8b8g8r8;
			const auto raw = plan_raw_color_restore(batch.device, native, exact_abgr8);
			if (!raw.padded_bytes || raw.padded_bytes > budget || native.Format != get_color_surface_format(color) ||
				native.Width != guest.width || native.Height != guest.height ||
				raw.row_bytes != plan.row_bytes || raw.rows != plan.rows ||
				u64(raw.row_bytes) * raw.rows != plan.packed_bytes || plan.word != word)
				return false;
			auto dense = gather_tiled_owner_snapshot(fw, seed, pages, key);
			if (!dense)
				return false;


			const auto upload = reserve_color_reload(batch.device, image, budget, exact_abgr8);
			if (!upload.upload)
				return false;
            auto encoded=describe_guest_source(image,*dense,color,rsx::surface_depth_format2::z16_uint,false);
            auto converted=prepare_gpu_upload(batch.device,encoded,encoded.codec,UINT(native.Width),native.Height,
                UINT(upload.plan.row_bytes/native.Width),upload.plan.placed.Footprint.RowPitch,upload.upload.Get());
            auto retained=std::make_shared<restored_surface>();retained->converted[0]=converted;batch.storage.temporary_passes.push_back(retained);
			destination.transition_recorded(batch, attachment_use::color_write);
			batch.storage.recorded_objects.hold(batch.device, upload.upload.Get());
			record_gpu_transfer(batch.storage.command_list.Get(),*converted);
            record_raw_color_copy(batch.storage.command_list.Get(), image, converted->output.Get(), upload.plan.placed);
			batch.storage.pending_gpu_work = true;
			destination.record_full_gpu_content();
			destination.record_tiled_guest_visibility();
			return true;
		}

		struct local_color_owner_seed : local_linear_owner_seed
		{
			rsx::surface_color_format color;
		};

		static std::optional<local_color_owner_seed> prepare_local_color_owner(rsx::fw_device_state& fw,
			const rsx::framebuffer_memory_source& source, u32 address, rsx::surface_row_span grid,
			rsx::surface_color_format color, guest_pages& pages, bool transparent_tile, bool allow_main = false,
			u64 replaceable_key = 0)
		{
			const u32 word = tiled_color_word(color);
			if (!word)
				return {};
			auto seed = prepare_local_linear_owner(fw, source, address, grid, word, pages, transparent_tile, allow_main, replaceable_key);
			if (!seed)
				return {};
			return local_color_owner_seed{std::move(*seed), color};
		}

		static bool record_local_color_owner_restore(common_surface_batch batch, const rsx::fw_device_state& fw,
			common_surface& destination, const local_color_owner_seed& seed, guest_pages& pages, u64 key, UINT64& budget)
		{
			const auto& plan = seed.plan;
			const auto color = seed.color;
			if (!batch.device || !destination.metadata_valid() || destination.is_depth_surface() ||
				destination.get_surface_color_format() != color || destination.guest_needs_writeback() ||
				destination.has_composite_inheritance() || !destination.old_contents.empty() ||
				destination.base_addr != plan.range.start || destination.get_rsx_pitch() != plan.grid.pitch ||
				!tiled_color_word(color) || plan.word != tiled_color_word(color))
				return false;

			auto* image = destination.image();
			const auto native = image->GetDesc();
			const auto guest = guest_size(image);
			const auto samples = native.SampleDesc.Count;
			if (samples != destination.get_spp() || native.Format != get_color_surface_format(color) ||
				native.Width != guest.width || native.Height != guest.height)
				return false;
			if (samples > 1)
			{
				const auto grid = guest_surface_rows(guest.width, guest.height, samples, plan.grid.pitch,
					color, rsx::surface_depth_format2::z16_uint, false);
				const u64 upload_size = ((u64(grid.row_bytes) + 255) & ~255ull) * grid.rows;
				if ((samples != 2 && samples != 4) || color != rsx::surface_color_format::a8r8g8b8 ||
					!grid.valid() || grid.row_bytes != plan.grid.row_bytes || grid.rows != plan.grid.rows ||
					!upload_size || upload_size > budget)
					return false;
				auto dense = gather_local_owner_snapshot(fw, seed, pages, key);
				if (!dense)
					return false;
				auto encoded=describe_guest_source(image,*dense,color,rsx::surface_depth_format2::z16_uint,false);
				destination.transition_recorded(batch, attachment_use::color_write);
				record_tiled_sample_restore(batch, destination, native.Format, {},{},&encoded);
				budget -= upload_size;
				destination.record_full_gpu_content();
				destination.record_tiled_guest_visibility();
				return true;
			}
			if (samples != 1)
				return false;
			const bool exact_abgr8 = color == rsx::surface_color_format::a8b8g8r8;
			const auto raw = plan_raw_color_restore(batch.device, native, exact_abgr8);
			if (!raw.padded_bytes || raw.padded_bytes > budget || raw.row_bytes != plan.grid.row_bytes ||
				raw.rows != plan.grid.rows)
				return false;
			auto dense = gather_local_owner_snapshot(fw, seed, pages, key);
			if (!dense)
				return false;


			const auto upload = reserve_color_reload(batch.device, image, budget, exact_abgr8);
			if (!upload.upload)
				return false;
            auto encoded=describe_guest_source(image,*dense,color,rsx::surface_depth_format2::z16_uint,false);
            auto converted=prepare_gpu_upload(batch.device,encoded,encoded.codec,UINT(native.Width),native.Height,
                UINT(upload.plan.row_bytes/native.Width),upload.plan.placed.Footprint.RowPitch,upload.upload.Get());
            auto retained=std::make_shared<restored_surface>();retained->converted[0]=converted;batch.storage.temporary_passes.push_back(retained);
			destination.transition_recorded(batch, attachment_use::color_write);
			batch.storage.recorded_objects.hold(batch.device, upload.upload.Get());
			record_gpu_transfer(batch.storage.command_list.Get(),*converted);
            record_raw_color_copy(batch.storage.command_list.Get(), image, converted->output.Get(), upload.plan.placed);
			batch.storage.pending_gpu_work = true;
			destination.record_full_gpu_content();
			destination.record_tiled_guest_visibility();
			return true;
		}

		static constexpr u32 tiled_integer_depth_word(rsx::surface_depth_format2 format)
		{
			switch (format)
			{
			case rsx::surface_depth_format2::z16_uint: return 2;
			case rsx::surface_depth_format2::z24s8_uint: return 4;
			default: return 0;
			}
		}

		// Single-sample integer restore or a sample-frequency D16 upload.
		// The caller owns the exclusive watch and marks visibility on success.
		static bool record_tiled_integer_depth_restore(common_surface_batch batch, const rsx::fw_device_state& fw,
			common_surface& destination, const tiled_owner_seed& seed, guest_pages& pages, u64 key, UINT64& budget)
		{
			const auto& plan = seed.plan;
			const auto depth = destination.get_surface_depth_format();
			const u32 word = tiled_integer_depth_word(depth);
			if (!word || !batch.device || !destination.metadata_valid() || !destination.is_depth_surface() ||
				destination.use() != attachment_use::depth_write ||
				destination.guest_needs_writeback() || destination.has_composite_inheritance() ||
				destination.base_addr != plan.logical_range.start ||
				destination.get_rsx_pitch() != plan.tile.descriptor.pitch || plan.word != word)
				return false;
			auto* image = destination.image();
			const auto native = image->GetDesc();
			const auto guest = guest_size(image);
			const auto samples = native.SampleDesc.Count;
			const auto grid = guest_surface_rows(guest.width, guest.height, samples, plan.tile.descriptor.pitch,
				rsx::surface_color_format::a8r8g8b8, depth, true);
			if (native.Format != get_depth_stencil_typeless_surface_format(depth) ||
				native.Width != guest.width || native.Height != guest.height ||
				samples != destination.get_spp() || !grid.valid() || grid.row_bytes != plan.row_bytes ||
				grid.rows != plan.rows || grid.packed_bytes() != plan.packed_bytes)
				return false;
			if (samples != 1)
			{
				const u64 padded = expanded_integer_zeta_upload_bytes(grid, word);
				if ((samples != 2 && samples != 4) || !padded || padded > budget)
					return false;
				const auto dense = gather_tiled_owner_snapshot(fw, seed, pages, key);
				if (!dense)
					return false;
				restore_expanded_integer_zeta(batch, destination, *dense, word);
				budget -= padded;
				return true;
			}

			const auto raw = plan_raw_zeta_restore(batch.device, native);
			if (!raw.bytes || raw.bytes > budget || raw.depth_word != word || raw.plane_count != (word == 2 ? 1u : 2u))
				return false;

			auto dense = gather_tiled_owner_snapshot(fw, seed, pages, key);
			if (!dense)
				return false;
			auto encoded=describe_guest_source(image,*dense,destination.get_surface_color_format(),destination.get_surface_depth_format(),true,true);
			destination.hold_recorded_use(batch.storage, batch.device);
			auto restored = restore_raw_zeta(batch.device, batch.storage.command_list.Get(), image, raw, {},{},zeta_restore_planes::all,nullptr,&encoded);
			batch.storage.temporary_passes.push_back(std::move(restored));
			batch.storage.pending_gpu_work = true;
			budget -= raw.bytes;
			return true;
		}

		struct tiled_publication
		{
			u64 readback_bytes;
			u64 committed_bytes;
			u64 destroyed_payload_bytes = 0;
		};

		// Publish only the authorized native integer ZETA aspects in the clip.
		// Do not treat a changed VM bucket as discarded LOCAL memory:
		// smaller video allocations may share its revision counter.
		struct local_publication_plan
		{
			std::vector<tile_transfer_run> copies;
			rsx::tile_io_invalidations losses;
			std::vector<guest_pages::range> watch_pages;
			linear_vm_survivor_spans survivors;
			u64 selected_bytes = 0;
			u64 surviving_bytes = 0;
		};

		template <typename PayloadBytes>
		static std::optional<local_publication_plan> prepare_local_publication(const rsx::fw_device_state& fw,
			const local_linear_owner_seed& seed, std::vector<tile_transfer_run> copies, bool after_vm_unmap,
			PayloadBytes&& payload_bytes)
		{
			const auto& plan = seed.plan;
			const auto& range = plan.range;
			const auto losses = seed.vm_losses(fw.read_tile_mapping());
			if (!losses || losses->all || (!after_vm_unmap && losses->count))
				return {};
			// Validate even if all selected writes were destroyed and
			// we can finish without pinning guest memory or reading GPU.
			const auto survivors = plan_linear_vm_survivor_spans(range, *losses, seed.is_main());
			if (!survivors)
				return {};
			local_publication_plan result{std::move(copies), *losses, {}, *survivors};
			for (const auto& copy : result.copies)
				result.selected_bytes += payload_bytes(copy);
			u64 removed_span_bytes = 0;
			if (!filter_local_vm_survivors(result.copies, *losses, removed_span_bytes))
				return {};
			if (result.copies.empty())
				return result;
			if (result.survivors.pin_capacity_exceeded || (seed.is_main() && result.survivors.count > 4))
			{
				const auto selected = plan_linear_publication_write_spans(range, result.copies, seed.is_main());
				if (!selected)
					return {};
				result.survivors = *selected;
			}
			result.surviving_bytes = result.selected_bytes;
			if (removed_span_bytes)
			{
				result.surviving_bytes = 0;
				for (const auto& copy : result.copies)
					result.surviving_bytes += payload_bytes(copy);
			}
			if (losses->count)
			{
				auto watched = plan.runs;
				u64 unused{};
				if (!filter_local_vm_survivors(watched, *losses, unused))
					return {};
				result.watch_pages = transfer_run_watch_ranges(watched);
			}
			else
				result.watch_pages = seed.physical_pages;

			return result;
		}

		// Call first without a payload, then again after GPU readback.
		// The write callback performs only memory stores on checked
		// runs. Do not acquire any additional locks or call the GPU.
		template <typename WriteRun>
		static bool check_local_publication(const rsx::fw_device_state& fw,
			const local_linear_owner_seed& seed, guest_pages& pages, u64 key,
			const local_publication_plan& publication, std::span<const std::byte> bytes, WriteRun&& write)
		{
			if (!pages.has_exclusive_surface_ranges(key, publication.watch_pages))
				return false;
			std::optional<rsx::exact_main_reservation> reservation;
			if (seed.is_main())
			{
				rsx::main_reservation_spans ranges{};
				if (publication.survivors.count > ranges.size())
					return false;
				std::copy_n(publication.survivors.ranges.begin(), publication.survivors.count, ranges.begin());
				const auto spans = rsx::plan_main_reservation_spans(ranges, 33u << 20);
				if (!spans)
					return false;
				reservation.emplace(*spans);
			}
			std::array<std::optional<vm::mapped_range_pin>, 8> pins{};
			for (usz i = 0; i < publication.survivors.count; ++i)
			{
				const auto& span = publication.survivors.ranges[i];
				auto& pin = pins[i].emplace(span.start, span.length(), true);
				if (!pin || !linear_owner_backing_matches(pin, seed, span.start, span.length()))
					return false;
			}
			const auto mapping = fw.read_tile_mapping();
			const auto current = seed.vm_losses(mapping);
			if (!current || !same_local_vm_losses(publication.losses, *current))
				return false;
			if (bytes.empty())
				return true;
			usz i = 0;
			for (const auto& copy : publication.copies)
			{
				while (i < publication.survivors.count && publication.survivors.ranges[i].end < copy.address)
					++i;
				if (i == publication.survivors.count || !pins[i]->prepare_host_write(copy.address, copy.length))
					return false;
			}
			for (const auto& copy : publication.copies)
				write(copy, bytes);
			return true;
		}

		static std::optional<tiled_publication> publish_exact_local_depth(common_surface_batch batch,
			const rsx::fw_device_state& fw, common_surface& source, const local_depth_owner_seed& seed,
			guest_pages& pages, u64 key, guest_z24s8_writes writes, rsx::surface_grid_rect rect,
			bool after_vm_unmap, std::optional<tiled_sample_writes> sample_writes)
		{
			const auto& plan = seed.plan;
			const auto& range = plan.range;
			const auto depth = seed.depth;
			const u32 word = plan.word;
			if ((!writes.depth && !writes.stencil_mask) || (word == 2 && writes.stencil_mask) || !batch.device || !batch.queue || !batch.readback ||
				!source.metadata_valid() || !source.is_depth_surface() || source.get_surface_depth_format() != depth ||
				source.use() != attachment_use::depth_write || !source.guest_needs_writeback() || source.dirty() ||
				source.has_composite_inheritance() || !source.old_contents.empty() ||
				source.base_addr != range.start || source.get_rsx_pitch() != plan.grid.pitch)
				return {};

			auto* image = source.image();
			const auto desc = image->GetDesc();
			const auto guest = guest_size(image);
			const auto samples = desc.SampleDesc.Count;
			const bool stencil_only_msaa = word == 4 && samples > 1;
			const bool d16_msaa = word == 2 && samples > 1;
			const auto grid = guest_surface_rows(guest.width, guest.height, samples, plan.grid.pitch,
				rsx::surface_color_format::a8r8g8b8, depth, true);
			if (desc.Format != get_depth_stencil_typeless_surface_format(depth) ||
				(samples != 1 && samples != 2 && samples != 4) || source.get_spp() != samples ||
				(stencil_only_msaa && (writes.depth || !writes.stencil_mask)) ||
				desc.Width != guest.width || desc.Height != guest.height ||
				!grid.valid() || grid.row_bytes != plan.grid.row_bytes || grid.rows != plan.grid.rows ||
				(samples > 1 && !source.depth_pattern_matches(source.requested_sample_pattern())) ||
				!rect.width || !rect.height || u64(rect.x) + rect.width > grid.row_bytes / word ||
				u64(rect.y) + rect.height > grid.rows)
				return {};

			if (sample_writes && sample_writes->count != samples)
				return {};
			auto copies = local_linear_write_runs(plan, rect, sample_writes);
			if (!copies)
				return {};
			const auto payload_bytes = [&](const tile_transfer_run& run) -> u64
			{
				const u32 span_bytes = local_linear_run_sample_bytes(run, grid.row_bytes, word, sample_writes);
				if (word == 2)
					return span_bytes;
				return (span_bytes / 4) * ((writes.depth ? 3u : 0u) + (writes.stencil_mask ? 1u : 0u));
			};
			const auto publication = prepare_local_publication(fw, seed, std::move(*copies), after_vm_unmap, payload_bytes);
			if (!publication)
				return {};
			if (publication->copies.empty())
				return tiled_publication{0, 0, publication->selected_bytes};
			const auto write = [&](const tile_transfer_run& copy, std::span<const std::byte> bytes) noexcept
			{
				auto* dst = vm::get_super_ptr<std::byte>(copy.address);
				const u32 row = copy.packed / grid.row_bytes;
				const u32 column = (copy.packed % grid.row_bytes) / word;
				const u64 sample_offset = (stencil_only_msaa || d16_msaa) ?
					u64(row - rect.y) * rect.width + (column - rect.x) : 0;
				const auto* src = bytes.data() + (stencil_only_msaa ? sample_offset :
					d16_msaa ? sample_offset * 2 : copy.packed);
				if (word == 4)
				{
					const auto mask = std::byte(writes.stencil_mask);
					for (u32 i = 0; i < copy.length; i += 4)
					{
						if (sample_writes && !(sample_writes->mask &
							(1u << expanded_sample_index(column + i / 4, row, sample_writes->count))))
							continue;
						if (writes.depth)
							std::memcpy(dst + i, src + i, 3);
						if (writes.stencil_mask)
						{
							const auto value = src[stencil_only_msaa ? i / 4 : i + 3];
							dst[i + 3] = mask == std::byte{0xff} ? value :
								(dst[i + 3] & ~mask) | (value & mask);
						}
					}
					return;
				}
				if (!sample_writes)
				{
					std::memcpy(dst, src, copy.length);
					return;
				}
				for (u32 i = 0; i < copy.length; i += 2)
					if (sample_writes->mask & (1u << expanded_sample_index(column + i / 2, row, sample_writes->count)))
						std::memcpy(dst + i, src + i, 2);
			};
			if (!check_local_publication(fw, seed, pages, key, *publication, {}, write))
				return {};
			const auto producer = source.last_use_tag;
			source.hold_recorded_use(batch.storage, batch.device);
			const D3D12_BOX box{rect.x, rect.y, 0, rect.x + rect.width, rect.y + rect.height, 1};
			const auto bytes = stencil_only_msaa
				? rsx::download_expanded_stencil_rectangle(image, batch.device, batch.queue, *batch.readback,
					batch.storage, D3D12_RESOURCE_STATE_DEPTH_WRITE, source.requested_sample_pattern(), batch.cache, box)
				: d16_msaa
				? rsx::download_expanded_d16_rectangle(image, batch.device, batch.queue, *batch.readback,
					batch.storage, D3D12_RESOURCE_STATE_DEPTH_WRITE, source.requested_sample_pattern(), batch.cache, box)
				: pack_bound_guest_grid(batch.storage, batch.device, batch.queue, *batch.readback,
					image, D3D12_RESOURCE_STATE_DEPTH_WRITE, source.requested_sample_pattern(), batch.cache,
					rsx::surface_color_format::a8r8g8b8, depth, true);
			const u64 expected_bytes = (stencil_only_msaa || d16_msaa) ?
				u64(rect.width) * rect.height * (d16_msaa ? 2 : 1) : plan.grid.packed_bytes();
			if (bytes.size() != expected_bytes || source.image() != image ||
				source.last_use_tag != producer || !source.guest_needs_writeback() || !check_local_publication(fw, seed, pages, key, *publication, bytes, write))
				return {};
			const u64 downloaded = d16_msaa ? expected_bytes * 2 : bytes.size();
			return tiled_publication{downloaded, publication->surviving_bytes, publication->selected_bytes - publication->surviving_bytes};
		}

		static std::optional<tiled_publication> publish_exact_local_color(common_surface_batch batch,
			const rsx::fw_device_state& fw, common_surface& source, const local_color_owner_seed& seed,
			guest_pages& pages, u64 key, u8 color_mask, rsx::surface_grid_rect rect, bool after_vm_unmap,
			std::optional<tiled_sample_writes> sample_writes)
		{
			const auto& plan = seed.plan;
			const auto color = seed.color;
			if (!batch.device || !batch.queue || !batch.readback || !source.uses_tiled_guest_storage() ||
				!source.metadata_valid() || source.is_depth_surface() || source.get_surface_color_format() != color ||
				!source.guest_needs_writeback() || source.dirty() || source.has_composite_inheritance() ||
				!source.old_contents.empty() || source.base_addr != plan.range.start ||
				source.get_rsx_pitch() != plan.grid.pitch || !tiled_color_word(color) || plan.word != tiled_color_word(color))
				return {};

			auto* image = source.image();
			const auto desc = image->GetDesc();
			const auto guest = guest_size(image);
			const auto state = attachment_state(source.use());
			const auto samples = desc.SampleDesc.Count;
			const auto grid = guest_surface_rows(guest.width, guest.height, samples, plan.grid.pitch,
				color, rsx::surface_depth_format2::z16_uint, false);
			if ((samples != 1 && samples != 2 && samples != 4) || source.get_spp() != samples ||
				(samples != 1 && color != rsx::surface_color_format::a8r8g8b8) ||
				(sample_writes && (samples == 1 || sample_writes->count != samples)) ||
				desc.Format != get_color_surface_format(color) || desc.Width != guest.width || desc.Height != guest.height ||
				!grid.valid() || grid.row_bytes != plan.grid.row_bytes || grid.rows != plan.grid.rows ||
				(state != D3D12_RESOURCE_STATE_RENDER_TARGET && state != D3D12_RESOURCE_STATE_GENERIC_READ))
				return {};
			const auto authority = exact_guest_color_authority(color, image, color_mask);
			if (!authority || authority.word != plan.word)
				return {};
			auto copies = local_linear_write_runs(plan, rect, sample_writes);
			if (!copies)
				return {};
			const auto lanes = std::count_if(authority.bits.begin(), authority.bits.begin() + authority.word,
				[](u8 bits) { return bits != 0; });
			const auto publication = prepare_local_publication(fw, seed, std::move(*copies), after_vm_unmap,
				[&](const auto& copy) -> u64
				{
					return u64(local_linear_run_sample_bytes(copy, grid.row_bytes, plan.word, sample_writes) / plan.word) * lanes;
				});
			if (!publication)
				return {};
			if (publication->copies.empty())
				return tiled_publication{0, 0, publication->selected_bytes};
			const u32 clip_row_bytes = rect.width * plan.word;
			const u64 clip_bytes = u64(clip_row_bytes) * rect.height;
			// rect and packed runs both address the expanded guest sample grid.
			const bool partial = clip_bytes != plan.grid.packed_bytes();
			const u64 readback_bytes = partial ? clip_bytes : plan.grid.packed_bytes();
			const auto write = [&](const tile_transfer_run& copy, std::span<const std::byte> bytes) noexcept
			{
				auto* dst = vm::get_super_ptr<std::byte>(copy.address);
				const u32 row = copy.packed / plan.grid.row_bytes;
				const u32 column_bytes = copy.packed % plan.grid.row_bytes;
				const auto* src = bytes.data() + (partial ? u64(row - rect.y) * clip_row_bytes +
					(column_bytes - rect.x * plan.word) : copy.packed);
				if (authority.full() && !sample_writes)
				{
					std::memcpy(dst, src, copy.length);
					return;
				}
				for (u32 i = 0; i < copy.length; ++i)
				{
					if (sample_writes && !(sample_writes->mask & (1u << expanded_sample_index(
						(column_bytes + i) / plan.word, row, samples))))
						continue;
					const auto mask = std::byte{authority.at(i)};
					if (mask != std::byte{})
						dst[i] = mask == std::byte{0xff} ? src[i] : (dst[i] & ~mask) | (src[i] & mask);
				}
			};
			if (!check_local_publication(fw, seed, pages, key, *publication, {}, write))
				return {};
			const auto producer = source.last_use_tag;
			source.hold_recorded_use(batch.storage, batch.device);
			const D3D12_BOX box{rect.x, rect.y, 0, rect.x + rect.width, rect.y + rect.height, 1};
			const auto bytes = partial && samples > 1
				? rsx::download_expanded_argb8_rectangle(image, batch.device, batch.queue, *batch.readback,
					batch.storage, state, source.requested_sample_pattern(), batch.cache, box)
				: partial
				? rsx::download_blit_rectangle(image, color, batch.device, batch.queue, *batch.readback, batch.storage, state, box)
				: pack_bound_guest_grid(batch.storage, batch.device, batch.queue, *batch.readback,
					image, state, source.requested_sample_pattern(), batch.cache, color,
					rsx::surface_depth_format2::z16_uint, false);
			if (bytes.size() != readback_bytes || source.image() != image || source.last_use_tag != producer ||
				!source.guest_needs_writeback() || !check_local_publication(fw, seed, pages, key, *publication, bytes, write))
				return {};
			return tiled_publication{bytes.size(), publication->surviving_bytes,
				publication->selected_bytes - publication->surviving_bytes};
		}

		// Writeback bridge for an exclusive tiled owner. The caller
		// owns the renderer/CPU exclusion and watch, and must not call
		// under VM/FW locks. Only a successful return permits the caller
		// to clear GPU authority; this helper never changes ownership.
		template <typename ReadPayload>
		static std::optional<tiled_publication> read_and_publish_tiled_owner(common_surface_batch batch,
			const rsx::fw_device_state& fw, common_surface& source, const tiled_owner_seed& seed,
			guest_pages& pages, u64 key, const rsx::surface_byte_authority& authority,
			std::optional<rsx::surface_grid_rect> write_rect, ReadPayload&& read_payload, std::optional<tiled_sample_writes> samples = {})
		{
			const auto& plan = seed.plan;
			const auto& lease = seed.mapping_lease;
			const auto& stamp = seed.backing;
			const auto range = tile_transfer_pin_range(plan);
			const u64 expected = tile_write_payload_size(plan, write_rect);
			if (!batch.device || !batch.queue || !batch.readback || !range || !expected ||
				!authority.valid() || !authority || authority.word != plan.word ||
				!lease.covers(fw, plan.tile, plan.logical_range, plan.io_offset))
				return {};
			auto* image = source.image();
			const auto current = [&]
			{
				const vm::mapped_range_pin pin(range->address, static_cast<u32>(range->size), true);
				if (!pin)
					return false;
				const auto mapping = fw.read_tile_mapping();
				return validate_tile_transfer(pin, mapping, plan, true) && tile_transfer_backing_matches(pin, plan, stamp);
			};
			const auto initial_losses = fw.read_tile_mapping().vm_losses(lease, plan.tile, plan.logical_range, plan.io_offset);
			if (!initial_losses || (!initial_losses->destroyed &&
				(!pages.has_exclusive_surface_ranges(key, seed.physical_pages) || !current())))
				return {};

			// Release the preflight pin and FW guard before the readback
			// waits for GPU completion. The packed payload is guest-endian.
			const u64 producer = source.last_use_tag;
			source.hold_recorded_use(batch.storage, batch.device);
			const auto bytes = read_payload(image, expected);
			if (source.image() != image || source.last_use_tag != producer || !source.guest_needs_writeback() ||
				bytes.size() != expected)
				return {};

			const auto losses = fw.read_tile_mapping().vm_losses(lease, plan.tile, plan.logical_range, plan.io_offset);
			if (!losses)
				return {};
			if (losses->destroyed)
			{
				const auto survivors = scatter_tiled_vm_survivors(fw, lease, plan, stamp, pages, key,
					bytes, authority, write_rect, samples);
				if (!survivors)
					return {};
				return tiled_publication{bytes.size(), survivors->committed_bytes, survivors->destroyed_payload_bytes};
			}

			// Check the watch before the reservations, VM pin and FW guard.
			if (!pages.has_exclusive_surface_ranges(key, seed.physical_pages))
				return {};
			// Acquire reservations only for the CPU scatter, not during
			// the GPU wait. Revalidate the original backing and mapping
			// after acquiring the reservation and the VM pin.
			std::optional<rsx::exact_main_reservation> reservation;
			if (g_cfg.core.rsx_accurate_res_access)
			{
				const auto spans = rsx::plan_main_reservation_spans(
					utils::address_range32::start_length(range->address, static_cast<u32>(range->size)), {}, 33u << 20);
				if (!spans)
					return {};
				reservation.emplace(*spans);
			}
			const vm::mapped_range_pin pin(range->address, static_cast<u32>(range->size), true);
			if (!pin)
				return {};
			const auto mapping = fw.read_tile_mapping();
			const auto committed = scatter_tile_transfer(pin, mapping, plan, stamp, bytes, authority, write_rect, samples);
			if (!committed)
				return {};
			return tiled_publication{bytes.size(), *committed};
		}

		static std::optional<tiled_publication> publish_exact_tiled_color(common_surface_batch batch,
			const rsx::fw_device_state& fw, common_surface& source, const tiled_owner_seed& seed,
			guest_pages& pages, u64 key, rsx::surface_color_format color, u8 native_write_mask,
			std::optional<rsx::surface_grid_rect> write_rect,
			std::optional<tiled_sample_writes> sample_writes = {})
		{
			const auto& plan = seed.plan;
			const u32 word = tiled_color_word(color);
			if (!word ||
				!source.uses_tiled_guest_storage() || !source.metadata_valid() || source.dirty() || !source.guest_needs_writeback() || source.has_composite_inheritance() ||
				source.is_depth_surface() || source.get_surface_color_format() != color ||
				plan.word != word || source.base_addr != plan.logical_range.start ||
				source.get_rsx_pitch() != plan.tile.descriptor.pitch)
				return {};

			auto* image = source.image();
			const auto desc = image->GetDesc();
			const auto extent = guest_size(image);
			const auto samples = desc.SampleDesc.Count;
			const auto grid = guest_surface_rows(extent.width, extent.height, samples, plan.tile.descriptor.pitch,
				color, rsx::surface_depth_format2::z16_uint, false);
			if ((sample_writes && sample_writes->count != samples) ||
				samples != source.get_spp() || (samples != 1 && (samples != 2 && samples != 4)) ||
				(samples != 1 && color != rsx::surface_color_format::a8r8g8b8) ||
				desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 || desc.MipLevels != 1 ||
				!grid.valid() || grid.row_bytes != plan.row_bytes || grid.rows != plan.rows)
				return {};
			const auto authority = exact_guest_color_authority(color, image, native_write_mask);
			const auto state = attachment_state(source.use());
			if (authority.word != word ||
				(state != D3D12_RESOURCE_STATE_RENDER_TARGET && state != D3D12_RESOURCE_STATE_GENERIC_READ))
				return {};

			const bool crop_expanded = samples > 1 && desc.Width == extent.width && desc.Height == extent.height &&
				write_rect && tile_write_payload_size(plan, write_rect) != plan.packed_bytes;
			auto result = read_and_publish_tiled_owner(batch, fw, source, seed, pages, key, authority, write_rect,
				[&](ID3D12Resource* image, u64 expected)
			{
				if (crop_expanded)
				{
					const auto& r = *write_rect;
					const D3D12_BOX box{r.x, r.y, 0, r.x + r.width, r.y + r.height, 1};
					return rsx::download_expanded_argb8_rectangle(image, batch.device, batch.queue, *batch.readback,
						batch.storage, state, source.requested_sample_pattern(), batch.cache, box);
				}
				if (samples == 1 && write_rect && expected != plan.packed_bytes)
				{
					const auto& r = *write_rect;
					const D3D12_BOX box{r.x, r.y, 0, r.x + r.width, r.y + r.height, 1};
					return rsx::download_blit_rectangle(image, color, batch.device, batch.queue,
						*batch.readback, batch.storage, state, box);
				}
				auto bytes = pack_bound_guest_grid(batch.storage, batch.device, batch.queue, *batch.readback,
					image, state, source.requested_sample_pattern(), batch.cache, color,
					rsx::surface_depth_format2::z16_uint, false);
				if (bytes.size() != plan.packed_bytes)
					return std::vector<std::byte>{};
				if (write_rect && expected != plan.packed_bytes)
				{
					const auto& r = *write_rect; // Already in expanded sample coordinates.
					const usz row_bytes = usz(r.width) * word;
					for (u32 row = 0; row < r.height; ++row)
						std::memmove(bytes.data() + usz(row) * row_bytes,
							bytes.data() + usz(r.y + row) * grid.row_bytes + usz(r.x) * word, row_bytes);
					bytes.resize(static_cast<usz>(expected));
				}
				return bytes;
			}, sample_writes);
			if (result && samples != 1 && !crop_expanded)
				result->readback_bytes = plan.packed_bytes;
			return result;
		}

		// Download full native planes and publish only the authorized
		// bits. The renderer must keep its watch until success.
		static std::optional<tiled_publication> publish_exact_tiled_integer_depth(common_surface_batch batch,
			const rsx::fw_device_state& fw, common_surface& source, const tiled_owner_seed& seed,
			guest_pages& pages, u64 key, guest_z24s8_writes writes, std::optional<rsx::surface_grid_rect> write_rect,
			std::optional<tiled_sample_writes> sample_writes = {})
		{
			const auto& plan = seed.plan;
			const auto depth = source.get_surface_depth_format();
			const u32 word = tiled_integer_depth_word(depth);
			if (!word || (word == 2 && writes.stencil_mask) || !source.uses_tiled_guest_storage() || !source.metadata_valid() || source.dirty() ||
				!source.guest_needs_writeback() || source.has_composite_inheritance() ||
				!source.is_depth_surface() ||
				source.use() != attachment_use::depth_write || plan.word != word ||
				source.base_addr != plan.logical_range.start || source.get_rsx_pitch() != plan.tile.descriptor.pitch)
				return {};
			const auto desc = source.image()->GetDesc();
			const auto extent = guest_size(source.image());
			const auto samples = desc.SampleDesc.Count;
			const auto grid = guest_surface_rows(extent.width, extent.height, samples, plan.tile.descriptor.pitch,
				rsx::surface_color_format::a8r8g8b8, depth, true);
			if (desc.Format != get_depth_stencil_typeless_surface_format(depth) ||
				(sample_writes && sample_writes->count != samples) ||
				samples != source.get_spp() ||
				(samples != 1 && ((word != 2 && (writes.depth || !writes.stencil_mask)) ||
					(samples != 2 && samples != 4) || !source.depth_pattern_matches(source.requested_sample_pattern()))) ||
				desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 || desc.MipLevels != 1 ||
				desc.Width != extent.width || desc.Height != extent.height ||
				!grid.valid() || grid.row_bytes != plan.row_bytes || grid.rows != plan.rows)
				return {};

			auto result = read_and_publish_tiled_owner(batch, fw, source, seed, pages, key, guest_zeta_write_authority(writes, static_cast<u8>(word)), write_rect, [&](ID3D12Resource* image, u64 expected)
			{
				if (samples > 1)
				{
					// The tile plan uses physical sample-grid coordinates.
					// Crop the typed scratch, never the native DSV.
					const auto r = write_rect.value_or(rsx::surface_grid_rect{0, 0, plan.row_bytes / word, plan.rows});
					const D3D12_BOX box{r.x, r.y, 0, r.x + r.width, r.y + r.height, 1};
					if (word == 2)
						return rsx::download_expanded_d16_rectangle(image, batch.device, batch.queue,
							*batch.readback, batch.storage, D3D12_RESOURCE_STATE_DEPTH_WRITE,
							source.requested_sample_pattern(), batch.cache, box);

					const auto stencil = rsx::download_expanded_stencil_rectangle(image, batch.device, batch.queue,
						*batch.readback, batch.storage, D3D12_RESOURCE_STATE_DEPTH_WRITE,
						source.requested_sample_pattern(), batch.cache, box);
					if (stencil.size() != expected / word)
						return std::vector<std::byte>{};
					std::vector<std::byte> result(expected);
					for (usz i = 0; i < stencil.size(); ++i)
						result[i * word + 3] = stencil[i];
					return result;
				}
				auto bytes = pack_bound_guest_grid(batch.storage, batch.device, batch.queue, *batch.readback,
					image, D3D12_RESOURCE_STATE_DEPTH_WRITE, source.requested_sample_pattern(), batch.cache,
					rsx::surface_color_format::a8r8g8b8, depth, true);
				if (bytes.size() != plan.packed_bytes)
					return std::vector<std::byte>{};
				if (write_rect && expected != plan.packed_bytes)
				{
					const auto& r = *write_rect;
					const usz row_bytes = usz(r.width) * plan.word;
					const usz x = usz(r.x) * plan.word;
					// The dense output always precedes the corresponding
					// input row. Compact in place without losing unread rows.
					for (u32 row = 0; row < r.height; ++row)
						std::memmove(bytes.data() + usz(row) * row_bytes,
							bytes.data() + usz(r.y + row) * plan.row_bytes + x, row_bytes);
					bytes.resize(static_cast<usz>(expected));
				}
				return bytes;
			}, sample_writes);
			if (result)
			{
				if (samples == 1)
					result->readback_bytes = plan.packed_bytes;
				else if (word == 2)
					result->readback_bytes *= 2; // R32_FLOAT scratch packed as guest D16
				else
					result->readback_bytes /= word; // only R8_UINT stencil was downloaded
			}
			return result;
		}

		// Compatibility writer for the native DMA buffer. Unlike direct
		// CopyTextureRegion, guest packing handles depth/stencil, sample
		// expansion, scaling and byte order. This path is intentionally not
		// a writeback optimization: the packing can wait on the queue.
		static void pack_surface_to_dma(surface_dma_commands batch, ID3D12CommandQueue* queue,
			d3d12_data_heap& readback, sample_pattern pattern, sample_pipeline_cache* cache,
			surface_dma_buffer& destination, common_surface& source, u64 dst, u64 src, u64 length)
		{
			ensure(!source.uses_tiled_guest_storage() && source.metadata_valid() &&
				!source.dirty() && source.depth_pattern_matches(pattern));
			const rsx::surface_row_span layout{source.get_rsx_pitch(), source.native_pitch, source.guest_rows()};
			ensure(layout.valid() && src <= layout.occupied_bytes() && length <= layout.occupied_bytes() - src);
			ensure(dst <= destination.size() && length <= destination.size() - dst);
			if (!length)
				return;

			source.hold_recorded_use(batch.storage, batch.device);
			const bool is_depth = source.is_depth_surface();
			const auto color = is_depth ? rsx::surface_color_format::a8r8g8b8 : source.get_surface_color_format();
			const auto depth = is_depth ? source.get_surface_depth_format() : rsx::surface_depth_format2::z16_uint;
			const auto bytes = pack_bound_guest_grid(batch.storage, batch.device, queue, readback, source.image(),
				attachment_state(source.use()), pattern, cache, color, depth, is_depth);
			surface_dma_buffer_traits::upload_guest_rows(batch, destination, layout, bytes, dst, src, length);
		}

		static void write_render_target_to_memory(command_list_type batch, buffer_object_type destination,
			surface_type source, u64 dst, u64 src, u64 length)
		{
			ensure(destination && source && batch.queue && batch.readback);
			if (source->dirty())
			{
				// Materialize before the format-specific packing. The
				// barrier never makes guest RAM authoritative by itself.
				source->memory_barrier(batch, rsx::surface_access::memory_read);
			}
			auto pattern = sample_pattern::center;
			switch (source->get_aa_mode())
			{
			case rsx::surface_antialiasing::diagonal_centered_2_samples: pattern = sample_pattern::diagonal; break;
			case rsx::surface_antialiasing::square_centered_4_samples: pattern = sample_pattern::square; break;
			case rsx::surface_antialiasing::square_rotated_4_samples: pattern = sample_pattern::rotated; break;
			default: break;
			}
			pack_surface_to_dma({batch.storage, batch.device}, batch.queue, *batch.readback, pattern, batch.cache,
				*destination, *source, dst, src, length);
		}

		// Exact pitch changes need either GPU row conversion or a guest
		// commit first; this fallback applies only in the latter case.
		static surface_storage_type convert_pitch(command_list_type batch, const surface_storage_type& source, usz)
		{
			if (!source || !batch.current(*source))
				fmt::throw_exception("D3D12 pitch change needs a coherent guest copy");
			return {};
		}

		template <typename Format>
		static surface_storage_type describe_existing(ID3D12Resource* image, rsx::context* ctx, u32 address,
			Format format, u32 pitch, rsx::surface_antialiasing aa, const rsx::surface_scaling_config_t& scale)
		{
			constexpr bool depth = std::is_same_v<Format, rsx::surface_depth_format2>;
			auto descriptor = std::make_shared<common_surface>(image, depth);
			if (!descriptor->configure(ctx, address, format, pitch, aa, scale))
				return {};
			return descriptor;
		}

		template <typename Format>
		static surface_storage_type create_new_surface(command_list_type, u32 address, Format format,
			usz width, usz height, usz pitch, rsx::surface_antialiasing aa, const rsx::surface_scaling_config_t& scale,
			ID3D12Device* device, const std::array<float, 4>& clear, float depth, u8 stencil)
		{
			auto resource = rsx::render_target_traits::create_new_surface(
				address, format, width, height, pitch, aa, device, clear, depth, stencil);
			auto result = describe_existing(resource.Get(), nullptr, address, format, ::narrow<u32>(pitch), aa, scale);
			if (result)
				result->add_initial_store_reference();
			return result;
		}
		static void clone_surface(command_list_type batch, surface_storage_type& sink, common_surface* reference,
			u32 address, rsx::deferred_clipped_region<common_surface*>& region,
			const rsx::surface_scaling_config_t& scale)
		{
			// Only linear color splits can be composed by the current
			// inheritance path. Preflight must reject all other splits.
			ensure(reference && reference == region.source && !reference->is_depth_surface() &&
				reference->get_spp() == 1 && scale.scale_percent == 100 && region.width && region.height &&
				region.transfer_scale_x == 1.f && region.transfer_scale_y == 1.f);

			const auto format = reference->get_surface_color_format();
			const auto pitch = reference->get_rsx_pitch();
			const auto aa = reference->get_aa_mode();
			if (!sink)
			{
				sink = create_new_surface(batch, address, format, region.width, region.height, pitch, aa,
					scale, batch.device, {}, 1.f, 0);
				ensure(sink);
			}
			else
			{
				ensure(sink->old_contents.empty() && matches_guest_properties(*sink, format, region.width, region.height, aa));
				if (sink->can_recycle())
					notify_surface_reused(sink);
				invalidate_surface_contents(batch, sink.get(), format, address, pitch);
			}
			sink->memory_usage_flags = rsx::surface_usage_flags::storage;
			region.target = sink.get();
			sink->set_old_contents_region(region, false);
		}

	};

	// Exact-owner store for the opt-in migration. The existing frontend
	// still establishes native bindings and resolves conflicting guest aliases.
	class exact_surface_store final : public rsx::surface_store<common_surface_traits>
	{
		std::optional<u32> m_live_dma_block;

	public:
		surface_cache_dma_map& writeback_dma(u32 block)
		{
			if (m_live_dma_block && *m_live_dma_block != block)
				m_dma_block.reset_allocations();
			m_live_dma_block = block;
			return m_dma_block;
		}

		explicit exact_surface_store(rsx::context* owner) { set_context(owner); }

		template <typename Format>
		std::shared_ptr<common_surface> create(resource_storage& storage, u32 address, Format format,
			usz width, usz height, usz pitch, rsx::surface_antialiasing aa, const rsx::surface_scaling_config_t& scale,
			ID3D12Device* device, const std::array<float, 4>& clear, float depth, u8 stencil)
		{
			auto* created = create_exact_backend_surface({storage, device, nullptr}, address, format, aa,
				width, height, pitch, scale, device, clear, depth, stencil);
			auto owner = lookup(address, created->is_depth_surface());
			ensure(owner.get() == created);
			return owner;
		}

		std::shared_ptr<common_surface> lookup(u32 address, bool depth) const
		{
			const auto* found = find_exact_backend_surface(address, depth);
			return found ? *found : nullptr;
		}

		template <typename Format>
		bool matches(u32 address, ID3D12Resource* native, Format format, usz width, usz height,
			usz pitch, rsx::surface_antialiasing aa, const rsx::surface_scaling_config_t& scale) const
		{
			constexpr bool depth = std::is_same_v<Format, rsx::surface_depth_format2>;
			const auto descriptor = lookup(address, depth);
			return descriptor && descriptor->image() == native &&
				matches_exact_backend_surface(address, depth, descriptor.get(), format, width, height, pitch, aa, scale);
		}

		bool reserve_handoff(const std::shared_ptr<common_surface>& image)
		{
			return image && image->use() == attachment_use::sampling &&
				image->old_contents.empty() && import_exact_backend_surface(image, false);
		}

		void release_handoff(u32 address, bool depth, common_surface* image)
		{
			const auto released = withdraw_exact_backend_surface(address, depth, image, false);
			ensure(released);
		}

		void publish_handoff(exact_surface_store& previous, u32 address, bool depth, common_surface* image)
		{
			ensure(lookup(address, depth).get() == image && previous.lookup(address, depth).get() == image);
			previous.release_handoff(address, depth, image);
			image->ctx = m_ctx;
		}

		void detach(u32 address, bool depth, common_surface* image)
		{
			const auto detached = withdraw_exact_backend_surface(address, depth, image);
			ensure(detached);
		}
	};

	inline bool common_surface::try_prepare_content(common_surface_batch batch)
	{
		ensure(metadata_valid() && m_managed_by_store);
		if (m_tiled_guest_storage)
			return false; // the tiled owner must explicitly prepare this content
		if (!dirty())
			return true;
		const bool guest_current = batch.current(*this);
		if (!old_contents.empty())
		{
			const auto background = guest_current ? common_surface_traits::guest_background::current
				: common_surface_traits::guest_background::not_proven_current;
			return common_surface_traits::materialize_inheritance(batch.storage, batch.device, *this, batch.cache, background);
		}
		if (!guest_current)
			return false;
		common_surface_traits::restore_guest_content(batch.storage, batch.device, *this, batch.cache);
		return true;
	}

	// General RSX inheritance barriers remain distinct from the exact store.
	inline void common_surface::memory_barrier(common_surface_batch batch, rsx::surface_access access)
	{
		ensure(metadata_valid() && m_managed_by_store);
		if (access == rsx::surface_access::gpu_reference)
		{
			// Binding and lifetime tracking must not initialize or clear
			// the target prematurely. The operation doing IO calls again.
			hold_recorded_use(batch.storage, batch.device);
			return;
		}

		// These accesses need a resolved single-sample view. Don't mutate
		// metadata or record any work on an unsupported MSAA request.
		if (get_spp() > 1 && access.is_transfer_or_read())
			fmt::throw_exception("D3D12 common surface barrier needs an MSAA resolve");

		if (!try_prepare_content(batch))
		{
			if (!old_contents.empty())
				fmt::throw_exception("Unsupported D3D12 common-surface inheritance");
			fmt::throw_exception("D3D12 common surface requires guest coherence before loading");
		}

		if (access == rsx::surface_access::transfer_read)
			transition_recorded(batch, attachment_use::copy_source);
		else if (access == rsx::surface_access::transfer_write)
			transition_recorded(batch, attachment_use::copy_destination);
		else if (access.is_read())
			transition_recorded(batch, attachment_use::sampling);
		else if (access == rsx::surface_access::shader_write)
			common_surface_traits::prepare_surface_for_drawing(batch, this);
		else
			hold_recorded_use(batch.storage, batch.device);
	}

}
