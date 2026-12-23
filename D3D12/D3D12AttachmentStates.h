#pragma once

#include "D3D12ResourceStates.h"
#include <stdexcept>

namespace d3d12
{
	struct guest_attachment_key
	{
		UINT pitch;
		UINT aa_mode;
		UINT format;
		bool operator==(const guest_attachment_key&) const = default;
	};

	// Match exact guest layout, not just the DXGI type and sample count.
	// Two RSX formats or sample patterns may share the same host shape.
	inline constexpr GUID guest_attachment_key_id{0x7cd8d0e1, 0xf895, 0x4cb9, {0xb8, 0xc5, 0xa2, 0x8b, 0x53, 0x66, 0x91, 0xbd}};

	inline void set_guest_attachment_key(ID3D12Resource* image, guest_attachment_key key)
	{
		if (FAILED(image->SetPrivateData(guest_attachment_key_id, sizeof(key), &key)))
			throw std::runtime_error("Could not store D3D12 guest attachment key");
	}

	inline bool matches_guest_attachment_key(ID3D12Resource* image, const guest_attachment_key& expected)
	{
		guest_attachment_key key{};
		UINT size = sizeof(key);
		return SUCCEEDED(image->GetPrivateData(guest_attachment_key_id, &size, &key)) &&
			size == sizeof(key) && key == expected;
	}

	enum class attachment_use { color_write, depth_write, sampling, copy_source, copy_destination };

	constexpr D3D12_RESOURCE_STATES attachment_state(attachment_use use)
	{
		switch (use)
		{
		case attachment_use::color_write: return D3D12_RESOURCE_STATE_RENDER_TARGET;
		case attachment_use::depth_write: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
		case attachment_use::sampling: return D3D12_RESOURCE_STATE_GENERIC_READ;
		case attachment_use::copy_source: return D3D12_RESOURCE_STATE_COPY_SOURCE;
		case attachment_use::copy_destination: return D3D12_RESOURCE_STATE_COPY_DEST;
		}
		return D3D12_RESOURCE_STATE_COMMON;
	}

	inline void transition_attachment(ID3D12GraphicsCommandList* commands, ID3D12Resource* image,
		attachment_use from, attachment_use to)
	{
		if (from == to)
			return;
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, attachment_state(from), attachment_state(to)};
		barriers::record(commands, 1, &barrier);
	}
}
