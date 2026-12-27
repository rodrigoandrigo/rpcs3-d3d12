#pragma once
#include "D3D12ResourceStates.h"
#include "D3D12AttachmentStates.h"

#include <utility>
#include <span>
#include <memory>
#include <d3d12.h>
#include "d3dx12.h"

#include "D3D12Formats.h"
#include "D3D12FormatContract.h"
#include "D3D12MemoryHelpers.h"
#include "Emu/RSX/Common/ranged_map.hpp"
#include "Emu/RSX/Common/surface_framebuffer_binding.hpp"
#include "Emu/RSX/Common/simple_array.hpp"
#include <type_traits>
#include "D3D12SamplePositions.h"
#include "D3D12ResolutionScale.h"
#include "../Utils/rsx_utils.h"

namespace d3d12 { struct sample_pipeline_cache; class common_surface; class exact_surface_store; rsx::surface_scaling_config_t resolution_policy(); }

namespace rsx
{
inline UINT d3d12_sample_count(surface_antialiasing mode)
{
	switch (mode)
	{
	case surface_antialiasing::center_1_sample: return 1;
	case surface_antialiasing::diagonal_centered_2_samples: return 2;
	case surface_antialiasing::square_centered_4_samples:
	case surface_antialiasing::square_rotated_4_samples: return 4;
	}
	fmt::throw_exception("Invalid D3D12 surface antialiasing mode");
}
std::vector<std::byte> download_color_surface(ID3D12Resource*, surface_color_format,
    ID3D12Device*, ID3D12CommandQueue*, d3d12_data_heap&, resource_storage&, D3D12_RESOURCE_STATES = D3D12_RESOURCE_STATE_RENDER_TARGET,
    d3d12::sample_pattern = d3d12::sample_pattern::center, d3d12::sample_pipeline_cache* = nullptr);
std::vector<std::byte> download_blit_rectangle(ID3D12Resource*, surface_color_format,
    ID3D12Device*, ID3D12CommandQueue*, d3d12_data_heap&, resource_storage&, D3D12_RESOURCE_STATES, const D3D12_BOX&);
// box is in the expanded physical sample grid, not framebuffer pixels.
std::vector<std::byte> download_expanded_argb8_rectangle(ID3D12Resource*, ID3D12Device*, ID3D12CommandQueue*,
    d3d12_data_heap&, resource_storage&, D3D12_RESOURCE_STATES, d3d12::sample_pattern,
    d3d12::sample_pipeline_cache*, const D3D12_BOX&);
std::array<std::vector<std::byte>, 2> download_depth_surface(ID3D12Resource*, surface_depth_format2,
    ID3D12Device*, ID3D12CommandQueue*, d3d12_data_heap&, resource_storage&, D3D12_RESOURCE_STATES = D3D12_RESOURCE_STATE_DEPTH_WRITE,
    d3d12::sample_pattern = d3d12::sample_pattern::center, d3d12::sample_pipeline_cache* = nullptr,
    bool include_stencil = true, bool preserve_d32_bits = false);
std::vector<std::byte> download_stencil_surface(ID3D12Resource*, ID3D12Device*, ID3D12CommandQueue*,
    d3d12_data_heap&, resource_storage&, D3D12_RESOURCE_STATES, d3d12::sample_pattern, d3d12::sample_pipeline_cache*);
std::vector<std::byte> download_expanded_stencil_rectangle(ID3D12Resource*, ID3D12Device*, ID3D12CommandQueue*,
    d3d12_data_heap&, resource_storage&, D3D12_RESOURCE_STATES, d3d12::sample_pattern,
    d3d12::sample_pipeline_cache*, const D3D12_BOX&);
std::vector<std::byte> download_expanded_d16_rectangle(ID3D12Resource*, ID3D12Device*, ID3D12CommandQueue*,
    d3d12_data_heap&, resource_storage&, D3D12_RESOURCE_STATES, d3d12::sample_pattern,
    d3d12::sample_pipeline_cache*, const D3D12_BOX&);
namespace utility
{
	rsx::simple_array<u8> get_rtt_indexes(surface_target color_target);
	size_t get_aligned_pitch(surface_color_format format, u32 width);
	size_t get_packed_pitch(surface_color_format format, u32 width);
}

struct render_target_traits
{
	using surface_storage_type = ComPtr<ID3D12Resource>;
	using surface_type = ID3D12Resource*;
	using command_list_type = ID3D12GraphicsCommandList*;

	static std::shared_ptr<d3d12::common_surface> describe_attachment(surface_type, context*, u32,
		surface_color_format, u32, surface_antialiasing, const surface_scaling_config_t&);
	static std::shared_ptr<d3d12::common_surface> describe_attachment(surface_type, context*, u32,
		surface_depth_format2, u32, surface_antialiasing, const surface_scaling_config_t&);
	static void transition_cached_attachment(command_list_type, surface_type, d3d12::common_surface*, bool depth, bool to_attachment);
	struct created_common_owner
	{
		surface_type image = nullptr;
		std::shared_ptr<d3d12::common_surface> descriptor;
	};

	static created_common_owner create_common_owner(std::shared_ptr<d3d12::exact_surface_store>&, resource_storage&,
		context*, u32, surface_color_format, usz, usz, usz, surface_antialiasing, const surface_scaling_config_t&,
		ID3D12Device*, const std::array<float, 4>&, float, u8);
	static created_common_owner create_common_owner(std::shared_ptr<d3d12::exact_surface_store>&, resource_storage&,
		context*, u32, surface_depth_format2, usz, usz, usz, surface_antialiasing, const surface_scaling_config_t&,
		ID3D12Device*, const std::array<float, 4>&, float, u8);
	static std::shared_ptr<d3d12::common_surface> lookup_common_owner(
		const std::shared_ptr<d3d12::exact_surface_store>&, u32 address, bool depth, surface_type expected);
	static bool matches_common_owner(const std::shared_ptr<d3d12::exact_surface_store>&, u32 address,
		surface_type expected, surface_color_format, usz width, usz height, usz pitch,
		surface_antialiasing, const surface_scaling_config_t&);
	static bool matches_common_owner(const std::shared_ptr<d3d12::exact_surface_store>&, u32 address,
		surface_type expected, surface_depth_format2, usz width, usz height, usz pitch,
		surface_antialiasing, const surface_scaling_config_t&);
	static bool reserve_common_handoff(std::shared_ptr<d3d12::exact_surface_store>& destination, context*,
		const std::shared_ptr<d3d12::exact_surface_store>& source, u32 address, bool depth, surface_type);
	static void cancel_common_handoff(const std::shared_ptr<d3d12::exact_surface_store>&, u32 address, bool depth, surface_type);
	static void publish_common_handoff(const std::shared_ptr<d3d12::exact_surface_store>& destination,
		const std::shared_ptr<d3d12::exact_surface_store>& source, u32 address, bool depth, surface_type);
	static void withdraw_common_owner(const std::shared_ptr<d3d12::exact_surface_store>&, u32 address,
		bool depth, d3d12::common_surface*);

	static
	ComPtr<ID3D12Resource> create_new_surface(
		u32 address,
		surface_color_format color_format, size_t width, size_t height, size_t pitch,
		surface_antialiasing antialias,
		ID3D12Device* device, const std::array<float, 4> &clear_color, float, u8)
	{
		DXGI_FORMAT dxgi_format = get_color_surface_format(color_format);
		const auto guest=d3d12::guest_extent{UINT(width),UINT(height)};
		const auto host=d3d12::host_size(UINT(width),UINT(height));width=host.width;height=host.height;
		ComPtr<ID3D12Resource> rtt;
		rsx_log.warning("Creating RTT");

		D3D12_CLEAR_VALUE clear_color_value = {};
		clear_color_value.Format = dxgi_format;
		clear_color_value.Color[0] = clear_color[0];
		clear_color_value.Color[1] = clear_color[1];
		clear_color_value.Color[2] = clear_color[2];
		clear_color_value.Color[3] = clear_color[3];

		const CD3DX12_HEAP_PROPERTIES heap_properties(D3D12_HEAP_TYPE_DEFAULT);
		const UINT samples = d3d12_sample_count(antialias);
		const auto support = d3d12::format_contract::query(device, dxgi_format);
		CHECK_HRESULT(support.status);
		if (!d3d12::format_contract::native_view(support, D3D12_RESOURCE_DIMENSION_TEXTURE2D, d3d12::format_contract::view_role::render_target))
			fmt::throw_exception("D3D12 color view format %u has no native attachment support", static_cast<u32>(dxgi_format));
		const auto quality = d3d12::format_contract::query_samples(device, dxgi_format, samples);
		CHECK_HRESULT(quality.status);
		if (!quality.quality_levels)
			fmt::throw_exception("D3D12 color view format %u has no native support for %u samples", static_cast<u32>(dxgi_format), samples);
		const auto resource_desc = CD3DX12_RESOURCE_DESC::Tex2D(dxgi_format, (UINT)width, (UINT)height, 1, 1, samples, 0, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		CHECK_HRESULT(device->CreateCommittedResource(
			&heap_properties,
			D3D12_HEAP_FLAG_NONE,
			&resource_desc,
			D3D12_RESOURCE_STATE_RENDER_TARGET,
			&clear_color_value,
			IID_PPV_ARGS(rtt.GetAddressOf())
			));

		std::wstring name = L"rtt_@" + std::to_wstring(address);
		rtt->SetName(name.c_str());
		d3d12::set_guest_size(rtt.Get(),guest.width,guest.height);
		d3d12::set_guest_attachment_key(rtt.Get(), {::narrow<UINT>(pitch), UINT(antialias), UINT(color_format)});

		return rtt;
	}

	static
	void prepare_rtt_for_drawing(
		ID3D12GraphicsCommandList* command_list,
		ID3D12Resource* rtt)
	{
		d3d12::transition_attachment(command_list, rtt, d3d12::attachment_use::sampling, d3d12::attachment_use::color_write);
	}

	static
	void prepare_rtt_for_sampling(
		ID3D12GraphicsCommandList* command_list,
		ID3D12Resource* rtt)
	{
		d3d12::transition_attachment(command_list, rtt, d3d12::attachment_use::color_write, d3d12::attachment_use::sampling);
	}

	static
	ComPtr<ID3D12Resource> create_new_surface(
		u32 address,
		surface_depth_format2 surfaceDepthFormat, size_t width, size_t height, size_t pitch,
		surface_antialiasing antialias,
		ID3D12Device* device, const std::array<float, 4>& , float clear_depth, u8 clear_stencil)
	{
		D3D12_CLEAR_VALUE clear_depth_value = {};
		const auto guest=d3d12::guest_extent{UINT(width),UINT(height)};
		const auto host=d3d12::host_size(UINT(width),UINT(height));width=host.width;height=host.height;
		clear_depth_value.DepthStencil.Depth = clear_depth;
		clear_depth_value.DepthStencil.Stencil = clear_stencil;

		DXGI_FORMAT dxgi_format = get_depth_stencil_typeless_surface_format(surfaceDepthFormat);
		clear_depth_value.Format = get_depth_stencil_surface_clear_format(surfaceDepthFormat);
		if (!d3d12::format_contract::compatible_attachment(dxgi_format, clear_depth_value.Format))
			fmt::throw_exception("D3D12 incompatible depth attachment family: allocation %u, view %u",
				static_cast<u32>(dxgi_format), static_cast<u32>(clear_depth_value.Format));

		ComPtr<ID3D12Resource> new_depth_stencil;
		const CD3DX12_HEAP_PROPERTIES heap_properties(D3D12_HEAP_TYPE_DEFAULT);
		const UINT samples = d3d12_sample_count(antialias);
		const auto support = d3d12::format_contract::query(device, clear_depth_value.Format);
		CHECK_HRESULT(support.status);
		if (!d3d12::format_contract::native_view(support, D3D12_RESOURCE_DIMENSION_TEXTURE2D, d3d12::format_contract::view_role::depth_stencil))
			fmt::throw_exception("D3D12 depth view format %u has no native attachment support", static_cast<u32>(clear_depth_value.Format));
		const auto quality = d3d12::format_contract::query_samples(device, clear_depth_value.Format, samples);
		CHECK_HRESULT(quality.status);
		if (!quality.quality_levels)
			fmt::throw_exception("D3D12 depth view format %u has no native support for %u samples", static_cast<u32>(clear_depth_value.Format), samples);
		const auto resource_desc = CD3DX12_RESOURCE_DESC::Tex2D(dxgi_format, (UINT)width, (UINT)height, 1, 1, samples, 0, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
		CHECK_HRESULT(device->CreateCommittedResource(
			&heap_properties,
			D3D12_HEAP_FLAG_NONE,
			&resource_desc,
			D3D12_RESOURCE_STATE_DEPTH_WRITE,
			&clear_depth_value,
			IID_PPV_ARGS(new_depth_stencil.GetAddressOf())
			));
		std::wstring name = L"ds_@" + std::to_wstring(address);
		new_depth_stencil->SetName(name.c_str());
		d3d12::set_guest_size(new_depth_stencil.Get(),guest.width,guest.height);
		d3d12::set_guest_attachment_key(new_depth_stencil.Get(), {::narrow<UINT>(pitch), UINT(antialias), UINT(surfaceDepthFormat)});

		return new_depth_stencil;
	}

	static
	void prepare_ds_for_drawing(
		ID3D12GraphicsCommandList* command_list,
		ID3D12Resource* ds)
	{
		// set the resource as depth write
		d3d12::transition_attachment(command_list, ds, d3d12::attachment_use::sampling, d3d12::attachment_use::depth_write);
	}

	static
	void prepare_ds_for_sampling(
		ID3D12GraphicsCommandList* command_list,
		ID3D12Resource* ds)
	{
		d3d12::transition_attachment(command_list, ds, d3d12::attachment_use::depth_write, d3d12::attachment_use::sampling);
	}

	static
	bool rtt_has_format_width_height(ID3D12Resource* rtt, surface_color_format surface_color_format, size_t width, size_t height, bool=false)
	{
		const auto guest=d3d12::guest_size(rtt);if(guest.width!=width||guest.height!=height)return false;
		DXGI_FORMAT dxgi_format = get_color_surface_format(surface_color_format);
		const auto host=d3d12::host_size(UINT(width),UINT(height));width=host.width;height=host.height;
		return rtt->GetDesc().Format == dxgi_format && rtt->GetDesc().Width == width && rtt->GetDesc().Height == height;
	}

	static
	bool ds_has_format_width_height(ID3D12Resource* rtt, surface_depth_format2 format, size_t width, size_t height, bool=false)
	{
		const auto guest=d3d12::guest_size(rtt);if(guest.width!=width||guest.height!=height)return false;
		const auto host=d3d12::host_size(UINT(width),UINT(height));width=host.width;height=host.height;
		return rtt->GetDesc().Format == get_depth_stencil_typeless_surface_format(format)
			&& rtt->GetDesc().Width == width && rtt->GetDesc().Height == height;
	}


	static ID3D12Resource* get(const ComPtr<ID3D12Resource> &in)
	{
		return in.Get();
	}
};

// Native RTV/DSV binding façade. Supported allocations are owned by
// rsx::surface_store; this index only keeps their native handle and span.
// Ineligible geometry uses a locally owned D3D12 fallback.
struct render_targets
{
private:
	using Traits = render_target_traits;

public:
	using surface_storage_type = Traits::surface_storage_type;
	using surface_type = Traits::surface_type;
	using command_list_type = Traits::command_list_type;

private:
	struct owned_surface
	{
		// The common store owns its allocation. The native exact index
		// borrows the handle for RTV/DSV binding and invalidation only.
		surface_storage_type fallback_image;
		u32 span;
		std::shared_ptr<d3d12::common_surface> fallback_descriptor;
		surface_type common_image = nullptr;

		surface_type image() const { return common_image ? common_image : Traits::get(fallback_image); }
		bool in_common_store() const { return common_image != nullptr; }
	};
	using owner_map = rsx::ranged_map<owned_surface, 0x400000>;
	owner_map m_render_targets_storage;
	owner_map m_depth_stencil_storage;
	std::shared_ptr<d3d12::exact_surface_store> m_common_owners;

	void sample_attachment(command_list_type commands, u32 address, surface_type image, bool depth)
	{
		const auto descriptor = descriptor_for(address, image, depth);
		Traits::transition_cached_attachment(commands, image, descriptor.get(), depth, false);
	}

	void retire_attachment(u32 address, bool depth, const owned_surface& owned)
	{
		if (owned.in_common_store())
		{
			const auto descriptor = Traits::lookup_common_owner(m_common_owners, address, depth, owned.common_image);
			ensure(descriptor);
			invalidated_resources.push_back({{}, descriptor});
			Traits::withdraw_common_owner(m_common_owners, address, depth, descriptor.get());
		}
		else
			invalidated_resources.push_back({owned.fallback_image, owned.fallback_descriptor});
	}

	static utils::address_range32 owner_range(u32 address, u32 length)
	{
		ensure(length && u64(address) + length <= (1ull << 32));
		return utils::address_range32::start_length(address, length);
	}

public:
	INT g_descriptor_stride_rtv = 0;

	D3D12_CPU_DESCRIPTOR_HANDLE current_rtts_handle{};
	D3D12_CPU_DESCRIPTOR_HANDLE current_ds_handle{};

	void init(ID3D12Device *device);

	std::pair<u8, u8> m_bound_render_targets_config = {};
	u8 m_shared_draw_color_count = 0; // packed native RTV indices
	std::array<u8, 4> m_shared_draw_guest_slots{}; // native RTV index -> guest slot
	u8 m_shared_draw_blend_mask = 0;
	bool m_shared_color_blocked_by_tests = false;
	std::array<u8, 4> m_byte_disjoint_color_writes{};
	bool m_equal_overlap_color_writes = false;
	bool m_equal_overlap_zeta_writes = false;
	u8 m_byte_disjoint_zeta = 0; // active depth/stencil test lanes
	u8 m_shared_stencil_read_mask = 0;
	u8 m_shared_stencil_op_read_mask = 0;
	bool m_shared_stencil_compare_reads = false;
	bool m_shared_depth_compare_reads = false;
	u8 m_byte_disjoint_zeta_writes = 0; // subset of protected lanes
	bool m_shared_guest_clear = false;
	u8 m_null_color_aliases = 0; // guest slots represented by typed null RTVs
	bool has_native_color_slot(u8 slot) const
	{
		return m_bound_render_targets[slot].second || (m_null_color_aliases & (1u << slot));
	}
	// Slot-local RTVs mirror an indexed owner but are never cache entries.
	std::array<surface_storage_type, 4> m_transient_color_views{};
	u8 transient_color_slots() const
	{
		u8 mask = 0;
		for (u8 slot = 0; slot < m_transient_color_views.size(); ++slot)
			if (Traits::get(m_transient_color_views[slot]))
				mask |= 1u << slot;
		return mask;
	}
	bool is_transient_color_view(surface_type image) const
	{
		return image && std::any_of(m_transient_color_views.begin(), m_transient_color_views.end(),
			[&](const auto& view) { return Traits::get(view) == image; });
	}
	std::array<std::pair<u32, surface_type>, 4> m_bound_render_targets = {};
	std::pair<u32, surface_type> m_bound_depth_stencil = {};

	std::list<d3d12::retired_surface> invalidated_resources;
	// Retire one watch owner without discarding other records whose
	// pitched ranges overlap. Check identity before mutating the index.
	bool invalidate_attachment(u32 address, surface_type expected, bool depth)
	{
		if (!depth && expected)
			for (u8 slot = 0; slot < m_transient_color_views.size(); ++slot)
			{
				auto& view = m_transient_color_views[slot];
				if (Traits::get(view) != expected)
					continue;
				invalidated_resources.push_back({view, {}});
				view.Reset();
				if (m_bound_render_targets[slot].second == expected)
					m_bound_render_targets[slot] = {};
				return true;
			}
		auto& images = depth ? m_depth_stencil_storage : m_render_targets_storage;
		const auto found = images.find(address);
		if (!expected || found == images.end() || found->second.image() != expected)
			return false;
		retire_attachment(address, depth, found->second);
		for (auto& color : m_bound_render_targets)
			if (color.second == expected)
				color = {};
		if (m_bound_depth_stencil.second == expected)
			m_bound_depth_stencil = {};
		images.erase(address);
		return true;
	}

	bool invalidate_memory_range(u32 address, u32 size, std::span<const surface_type> preserve = {})
	{
		bool changed = false;
		if (!size)
			return false;

		const u64 end = std::min<u64>(u64(address) + size, 1ull << 32);
		const auto range = utils::address_range32::start_end(address, static_cast<u32>(end - 1));
		const auto invalidate = [&](owner_map& images, bool depth)
		{
			for (auto it = images.begin_range(range); it != images.end();)
			{
				if ((std::find(preserve.begin(), preserve.end(), it->second.image()) != preserve.end()) ||
					!range.overlaps(owner_range(it->first, it->second.span)))
				{
					++it;
					continue;
				}
				auto* resource = it->second.image();
				for (auto& bound : m_bound_render_targets)
					if (bound.second == resource)
						bound = {};
				if (m_bound_depth_stencil.second == resource)
					m_bound_depth_stencil = {};
				retire_attachment(it->first, depth, it->second);
				it = images.erase(it);
				changed = true;
			}
		};
		invalidate(m_render_targets_storage, false);
		invalidate(m_depth_stencil_storage, true);
		return changed;
	}

	render_targets() = default;
	~render_targets() = default;
	render_targets(const render_targets&) = delete;

private:
	// Color and depth use the same range/key/retirement policy. Only
	// the native view format and transition differ in the D3D12 traits.
	template <typename Format, typename... Args>
	surface_type bind_address_as_attachment(resource_storage& frame, u32 address, Format format,
		surface_antialiasing antialias, size_t width, size_t height, size_t pitch,
		context* context_owner, const surface_scaling_config_t& scale, Args&&... extra_params)
	{
		constexpr bool depth = std::is_same_v<Format, surface_depth_format2>;
		auto& images = depth ? m_depth_stencil_storage : m_render_targets_storage;
		const u32 samples = d3d12_sample_count(antialias);
		const u32 span = ::narrow<u32>(u64(pitch) * height * (samples > 1 ? samples / 2 : 1));
		const auto range = owner_range(address, span);
		auto it = images.find(address);
		if (it != images.end())
		{
			auto& owned = it->second;
			if (can_reuse_attachment(address, owned.image(), format, width, height, pitch, antialias, scale))
			{
				auto* image = owned.image();
				const auto descriptor = descriptor_for(address, image, depth);
				Traits::transition_cached_attachment(frame.command_list.Get(), image, descriptor.get(), depth, true);
				return image;
			}

			retire_attachment(address, depth, owned);
			images.erase(it);
		}

		auto created = Traits::create_common_owner(m_common_owners, frame, context_owner, address,
			format, width, height, pitch, antialias, scale, std::forward<Args>(extra_params)...);
		if (created.image)
		{
			auto* result = created.image;
			try
			{
				const bool indexed = images.try_emplace(range, owned_surface{{}, span, {}, result});
				ensure(indexed);
			}
			catch (...)
			{
				// A GPU-use reference may already have been recorded, but
				// don't leave a common entry without a native binding.
				if (const auto* partial = images.find_value(address); partial && partial->image() == result)
					images.erase(address);
				Traits::withdraw_common_owner(m_common_owners, address, depth, created.descriptor.get());
				throw;
			}
			return result;
		}
		auto image = Traits::create_new_surface(address, format, width, height, pitch, antialias,
			std::forward<Args>(extra_params)...);
		auto* result = Traits::get(image);
		auto common = Traits::describe_attachment(result, context_owner, address, format, ::narrow<u32>(pitch), antialias, scale);
		images.emplace(range, owned_surface{std::move(image), span, std::move(common)});
		return result;
	}

public:
	// One decision for watched-surface coherence and native binding.
	// Native format/key checks remain mandatory even when the common
	// store recognizes the guest descriptor.
	template <typename Format>
	bool can_reuse_attachment(u32 address, surface_type expected, Format format, usz width, usz height,
		usz pitch, surface_antialiasing aa, const surface_scaling_config_t& scale) const
	{
		constexpr bool depth = std::is_same_v<Format, surface_depth_format2>;
		const auto& images = depth ? m_depth_stencil_storage : m_render_targets_storage;
		const auto* owned = images.find_value(address);
		if (!owned || !expected || owned->image() != expected)
			return false;
		const auto samples = d3d12_sample_count(aa);
		const bool native_match = [&]
		{
			if constexpr (depth)
				return Traits::ds_has_format_width_height(expected, format, width, height);
			else
				return Traits::rtt_has_format_width_height(expected, format, width, height);
		}();
		if (!native_match || owned->span != u64(pitch) * height * (samples > 1 ? samples / 2 : 1) ||
			!d3d12::matches_guest_attachment_key(expected, {::narrow<UINT>(pitch), UINT(aa), UINT(format)}))
			return false;
		return !owned->in_common_store() || Traits::matches_common_owner(m_common_owners, address,
			expected, format, width, height, pitch, aa, scale);
	}

	d3d12::exact_surface_store* common_owners() const { return m_common_owners.get(); }

	std::shared_ptr<d3d12::common_surface> descriptor_for(u32 address, surface_type image, bool depth) const
	{
		const auto& images = depth ? m_depth_stencil_storage : m_render_targets_storage;
		const auto* found = images.find_value(address);
		if (!found || found->image() != image)
			return {};
		return found->in_common_store() ? Traits::lookup_common_owner(m_common_owners, address, depth, image) : found->fallback_descriptor;
	}

	// Transition the existing binding to a readable state without throwing
	// away its cached allocations. Used when another context takes the FIFO.
	void detach_bindings(command_list_type commands)
	{
		for (auto& color : m_bound_render_targets)
		{
			if (color.second)
				sample_attachment(commands, color.first, color.second, false);
			color = {};
		}
		if (m_bound_depth_stencil.second)
			sample_attachment(commands, m_bound_depth_stencil.first, m_bound_depth_stencil.second, true);
		m_bound_depth_stencil = {};
		m_bound_render_targets_config = {};
		m_null_color_aliases = 0;
		m_shared_draw_color_count = 0;
		m_shared_draw_guest_slots = {};
		m_shared_draw_blend_mask = 0;
		m_shared_color_blocked_by_tests = false;
		m_byte_disjoint_color_writes = {};
		m_equal_overlap_color_writes = false;
		m_equal_overlap_zeta_writes = false;
		m_byte_disjoint_zeta = 0;
		m_shared_stencil_read_mask = 0;
		m_shared_stencil_op_read_mask = 0;
		m_shared_stencil_compare_reads = false;
		m_shared_depth_compare_reads = false;
		m_byte_disjoint_zeta_writes = 0;
		m_shared_guest_clear = false;
	}

	struct attachment_move
	{
		render_targets* source;
		u32 address;
		surface_type expected;
		u64 span;
		bool depth;
	};

	// Prepare all destination COM references before dropping any source
	// reference. This copies handles, not GPU bytes. Never move or retain
	// a map iterator across rehash, and roll back only inserted entries.
	bool adopt_detached_attachments(std::span<const attachment_move> moves, context* destination_owner)
	{
		std::array<bool, 5> added_images{};
		std::array<bool, 5> reserved_descriptors{};
		if (moves.size() > added_images.size())
			return false;

		for (usz i = 0; i < moves.size(); ++i)
		{
			const auto& [source, address, expected, span, depth] = moves[i];
			if (!source || source == this || !expected || !span ||
				m_render_targets_storage.count(address) || m_depth_stencil_storage.count(address))
				return false;
			for (usz j = 0; j < i; ++j)
				if (moves[j].address == address)
					return false;

			auto& images = depth ? source->m_depth_stencil_storage : source->m_render_targets_storage;
			const auto found = images.find(address);
			if (found == images.end() ||
				found->second.image() != expected || found->second.span != span ||
				source->m_bound_depth_stencil.second == expected)
				return false;
			for (const auto& binding : source->m_bound_render_targets)
				if (binding.second == expected)
					return false;
		}

		const auto rollback = [&]
		{
			for (usz i = 0; i < moves.size(); ++i)
			{
				const auto& move = moves[i];
				if (added_images[i])
				{
					auto& destination = move.depth ? m_depth_stencil_storage : m_render_targets_storage;
					const auto* inserted = destination.find_value(move.address);
					if (inserted && inserted->image() == move.expected)
						destination.erase(move.address);
				}
				if (reserved_descriptors[i])
					Traits::cancel_common_handoff(m_common_owners, move.address, move.depth, move.expected);
			}
		};
		try
		{
			for (usz i = 0; i < moves.size(); ++i)
			{
				const auto& [source, address, expected, span, depth] = moves[i];
				auto& images = depth ? source->m_depth_stencil_storage : source->m_render_targets_storage;
				auto& dest_images = depth ? m_depth_stencil_storage : m_render_targets_storage;
				const auto found = images.find(address);
				ensure(found != images.end());
				const auto range = owner_range(address, found->second.span);
				const bool has_common_owner = found->second.in_common_store();
				if (has_common_owner)
				{
					if (!Traits::reserve_common_handoff(m_common_owners, destination_owner, source->m_common_owners,
						address, depth, expected))
					{
						rollback();
						return false;
					}
					reserved_descriptors[i] = true;
				}
				added_images[i] = true;
				if (!dest_images.try_emplace(range, owned_surface{found->second}))
				{
					rollback();
					return false;
				}
			}
		}
		catch (...)
		{
			rollback();
			throw;
		}

		// Caller publishes the entire watch-owner set in the same RSX
		// critical section. No protection is removed by this transfer.
		for (usz i = 0; i < moves.size(); ++i)
		{
			const auto& move = moves[i];
			auto& source = *move.source;
			if (reserved_descriptors[i])
				Traits::publish_common_handoff(m_common_owners, source.m_common_owners, move.address, move.depth, move.expected);
			(move.depth ? source.m_depth_stencil_storage : source.m_render_targets_storage).erase(move.address);
		}
		return true;
	}

	/**
		* Update bound color and depth surface.
		* Must be called everytime surface format, clip, or addresses changes.
		*/
	template <typename ...Args>
	void prepare_render_target(
		resource_storage& frame,
		surface_color_format color_format, surface_depth_format2 depth_format,
		u32 clip_horizontal_reg, u32 clip_vertical_reg,
		surface_target set_surface_target,
		surface_antialiasing antialias,
		const std::array<u32, 4> &surface_addresses, u32 address_z,
		const std::array<u32, 4> &surface_pitch, u32 zeta_pitch,
		context* context_owner, const surface_scaling_config_t& scale, Args&&... extra_params)
	{
		auto* command_list = frame.command_list.Get();
		u32 clip_width = clip_horizontal_reg;
		u32 clip_height = clip_vertical_reg;

		m_bound_render_targets_config = rebind_framebuffer_attachments(m_bound_render_targets, m_bound_depth_stencil,
			set_surface_target, surface_addresses, address_z,
			[&](u32 address, surface_type image, bool depth) { sample_attachment(command_list, address, image, depth); },
			[&](u8 slot, u32 address)
			{
				return bind_address_as_attachment(frame, address, color_format, antialias, clip_width, clip_height,
					surface_pitch[slot], context_owner, scale, std::forward<Args>(extra_params)...);
			},
			[&](u32 address)
			{
				return bind_address_as_attachment(frame, address, depth_format, antialias, clip_width, clip_height,
					zeta_pitch, context_owner, scale, std::forward<Args>(extra_params)...);
			},
			[](u8) {});
	}

	/**
		* Search for given address in stored color surface
		* Return an empty surface_type otherwise.
		*/
	surface_type get_texture_from_render_target_if_applicable(u32 address) const
	{
		if (const auto* found = m_render_targets_storage.find_value(address))
			return found->image();
		return surface_type();
	}

	/**
	* Search for given address in stored depth stencil surface
	* Return an empty surface_type otherwise.
	*/
	surface_type get_texture_from_depth_stencil_if_applicable(u32 address)
	{
		auto It = m_depth_stencil_storage.find(address);
		if (It != m_depth_stencil_storage.end())
			return It->second.image();
		return surface_type();
	}

};

}
