// Host format roles, separate from guest-format conversion/emulation.
#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <unordered_map>
#include <cstdint>

namespace d3d12::format_contract
{
	enum class view_role
	{
		shader_sample,
		shader_load,
		multisample_shader_load,
		render_target,
		depth_stencil,
		uav_typed_load,
		uav_typed_store,
	};

	struct features
	{
		UINT support1 = 0;
		UINT support2 = 0;
		HRESULT status = E_INVALIDARG;
	};

	struct cached_device_features
	{
		Microsoft::WRL::ComPtr<ID3D12Device> device;
		std::unordered_map<UINT, features> formats;
		std::unordered_map<std::uint64_t, UINT> samples;
		std::unordered_map<UINT, UINT8> planes;
	};
	inline thread_local cached_device_features cached_features;
	inline thread_local std::uint64_t feature_queries = 0, feature_cache_hits = 0;
	inline cached_device_features& cache_for(ID3D12Device* device)
	{
		// Retaining the COM identity also prevents address-reuse cache hits.
		if (cached_features.device.Get() != device)
		{
			cached_features = {};
			cached_features.device = device;
		}
		return cached_features;
	}

	// Query the format of the typed view. The backing allocation can be
	// typeless, which is a separate check on its compatible view family.
	inline features query(ID3D12Device* device, DXGI_FORMAT typed_view)
	{
		if (!device || typed_view == DXGI_FORMAT_UNKNOWN)
			return {};
		auto& cache = cache_for(device).formats;
		if (const auto found = cache.find(UINT(typed_view)); found != cache.end())
		{ ++feature_cache_hits; return found->second; }
		++feature_queries;
		D3D12_FEATURE_DATA_FORMAT_SUPPORT data{typed_view, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
		const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &data, sizeof(data));
		const features result = SUCCEEDED(hr) ? features{static_cast<UINT>(data.Support1), static_cast<UINT>(data.Support2), hr}
			: features{0, 0, hr};
		if (SUCCEEDED(hr))
		{
			if (cache.size() >= 256) cache.clear();
			cache.emplace(UINT(typed_view), result);
		}
		return result;
	}

	constexpr UINT dimension_flag(D3D12_RESOURCE_DIMENSION dimension)
	{
		switch (dimension)
		{
		case D3D12_RESOURCE_DIMENSION_BUFFER: return D3D12_FORMAT_SUPPORT1_BUFFER;
		case D3D12_RESOURCE_DIMENSION_TEXTURE1D: return D3D12_FORMAT_SUPPORT1_TEXTURE1D;
		case D3D12_RESOURCE_DIMENSION_TEXTURE2D: return D3D12_FORMAT_SUPPORT1_TEXTURE2D;
		case D3D12_RESOURCE_DIMENSION_TEXTURE3D: return D3D12_FORMAT_SUPPORT1_TEXTURE3D;
		default: return 0;
		}
	}

	constexpr bool native_view(const features& have, D3D12_RESOURCE_DIMENSION dimension, view_role role)
	{
		UINT first = dimension_flag(dimension);
		UINT second = 0;
		if (!first || FAILED(have.status))
			return false;
		switch (role)
		{
		case view_role::shader_sample: first |= D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE; break;
		case view_role::shader_load: first |= D3D12_FORMAT_SUPPORT1_SHADER_LOAD; break;
		case view_role::multisample_shader_load:
			if (dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
				return false;
			first |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD;
			break;
		case view_role::render_target: first |= D3D12_FORMAT_SUPPORT1_RENDER_TARGET; break;
		case view_role::depth_stencil: first |= D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL; break;
		case view_role::uav_typed_load:
			first |= D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
			second = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD;
			break;
		case view_role::uav_typed_store:
			first |= D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
			second = D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
			break;
		default: return false;
		}
		return (have.support1 & first) == first && (have.support2 & second) == second;
	}

	struct multisample
	{
		UINT quality_levels = 0;
		HRESULT status = E_INVALIDARG;
	};

	inline multisample query_samples(ID3D12Device* device, DXGI_FORMAT typed_view, UINT samples)
	{
		if (!device || typed_view == DXGI_FORMAT_UNKNOWN || !samples)
			return {};
		auto& cache = cache_for(device).samples;
		const std::uint64_t key = (std::uint64_t(UINT(typed_view)) << 32) | samples;
		if (const auto found = cache.find(key); found != cache.end())
		{ ++feature_cache_hits; return {found->second, S_OK}; }
		++feature_queries;
		D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS data{
			typed_view, samples, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0};
		const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &data, sizeof(data));
		if (SUCCEEDED(hr)) { if (cache.size() >= 256) cache.clear(); cache.emplace(key,data.NumQualityLevels); }
		return SUCCEEDED(hr) ? multisample{data.NumQualityLevels, hr} : multisample{0, hr};
	}

	// Only the resource/view families used by current RSX depth surfaces.
	// This does not permit arbitrary casts of a fully typed resource.
	constexpr bool compatible_attachment(DXGI_FORMAT allocation, DXGI_FORMAT attachment)
	{
		if (attachment == DXGI_FORMAT_UNKNOWN)
			return false;
		switch (allocation)
		{
		case DXGI_FORMAT_R16_TYPELESS: return attachment == DXGI_FORMAT_D16_UNORM;
		case DXGI_FORMAT_R24G8_TYPELESS: return attachment == DXGI_FORMAT_D24_UNORM_S8_UINT;
		case DXGI_FORMAT_R32_TYPELESS: return attachment == DXGI_FORMAT_D32_FLOAT;
		case DXGI_FORMAT_R32G8X24_TYPELESS: return attachment == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
		default: return allocation == attachment;
		}
	}

	inline UINT subresource_count(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc)
	{
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
			return 1;
		if (!device || !dimension_flag(desc.Dimension) || !desc.MipLevels || !desc.DepthOrArraySize)
			return 0;
		D3D12_FEATURE_DATA_FORMAT_INFO info{desc.Format, 0};
		auto& cache = cache_for(device).planes;
		if (const auto found = cache.find(UINT(desc.Format)); found != cache.end())
		{ info.PlaneCount = found->second; ++feature_cache_hits; }
		else
		{
			++feature_queries;
			if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info))) || !info.PlaneCount)
				return 0; // Never invent support after a failed driver query.
			if (cache.size() >= 256) cache.clear();
			cache.emplace(UINT(desc.Format),info.PlaneCount);
		}
		const UINT64 layers = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
		const UINT64 total = UINT64(desc.MipLevels) * layers * info.PlaneCount;
		return total <= ~UINT{0} ? static_cast<UINT>(total) : 0;
	}

	// GetCopyableFootprints reports a total through the last actual row
	// byte. For upload callers return the span including final row padding.
	// This validates an API-created layout, not arbitrary reinterpret copies.
	constexpr bool checked_footprint(const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& placed,
		UINT rows, UINT64 row_bytes, UINT64 total, UINT64& padded_end)
	{
		const auto& f = placed.Footprint;
		constexpr UINT64 limit = ~UINT64{0};
		if (!total || total == limit || !rows || !f.Width || !f.Height || !f.Depth ||
			!f.RowPitch || !row_bytes || row_bytes > f.RowPitch ||
			placed.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT ||
			f.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)
			return false;
		const UINT64 count = UINT64(rows) * f.Depth;
		if (count > (limit - placed.Offset) / f.RowPitch)
			return false;
		padded_end = placed.Offset + count * f.RowPitch;
		return padded_end - f.RowPitch + row_bytes <= total;
	}

	enum class heap_state_policy { mutable_state, fixed_upload, fixed_readback, unclassified };

	constexpr heap_state_policy state_policy(D3D12_HEAP_TYPE heap)
	{
		switch (heap)
		{
		case D3D12_HEAP_TYPE_DEFAULT: return heap_state_policy::mutable_state;
		case D3D12_HEAP_TYPE_UPLOAD: return heap_state_policy::fixed_upload;
		case D3D12_HEAP_TYPE_READBACK: return heap_state_policy::fixed_readback;
		default: return heap_state_policy::unclassified;
		}
	}
}
