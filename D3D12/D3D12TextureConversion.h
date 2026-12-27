#pragma once
#include "../Common/TextureUtils.h"
#include "D3D12TransferCompute.h"
#include <bit>
#include <cstring>
#include <span>
#include <vector>
namespace d3d12
{
	// Metadata comes from the common RSX layout builder; the snapshot remains encoded.
	inline guest_surface_source describe_texture_source(const rsx::subresource_layout& layout, u8 format, bool swizzled)
	{
		guest_surface_source source{layout.data.as_span<const std::byte>(), layout.width_in_block, layout.height_in_block, 0, 1};
		source.depth = layout.depth;
		source.rescale = false;
		source.border = layout.border;
		using C = transfer_codec;
		UINT word = 2;
		bool compressed = false, pair = false;
		switch (format)
		{
		case CELL_GCM_TEXTURE_B8: source.stride = word = 1; break;
		case CELL_GCM_TEXTURE_R6G5B5:
			source.stride = 2;
			source.codec = C::rgb655;
			break;
		case CELL_GCM_TEXTURE_R5G5B5A1:
			source.stride = 2;
			source.codec = C::rgb5a1;
			break;
		case CELL_GCM_TEXTURE_DEPTH16_FLOAT:
			source.stride = 2;
			source.codec = C::guest_e4m12;
			break;
		case CELL_GCM_TEXTURE_DEPTH24_D8:
			source.stride = 4;
			source.codec = C::guest_unorm24;
			break;
		case CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT:
			source.stride = 4;
			source.codec = C::guest_float24;
			break;
		case CELL_GCM_TEXTURE_COMPRESSED_R8B8_R8G8:
			source.stride = 4;
			source.codec = C::rb_rg;
			pair = true;
			break;
		case CELL_GCM_TEXTURE_COMPRESSED_B8R8_G8R8:
			source.stride = 4;
			source.codec = C::br_gr;
			pair = true;
			break;
		case CELL_GCM_TEXTURE_COMPRESSED_DXT1:
			source.stride = 8;
			compressed = true;
			break;
		case CELL_GCM_TEXTURE_COMPRESSED_DXT23:
		case CELL_GCM_TEXTURE_COMPRESSED_DXT45:
			source.stride = 16;
			compressed = true;
			break;
		case CELL_GCM_TEXTURE_A8R8G8B8:
		case CELL_GCM_TEXTURE_D8R8G8B8:
		case CELL_GCM_TEXTURE_X32_FLOAT:
			source.stride = 4;
			word = 4;
			break;
		case CELL_GCM_TEXTURE_W32_Z32_Y32_X32_FLOAT:
			source.stride = 16;
			word = 4;
			break;
		case CELL_GCM_TEXTURE_W16_Z16_Y16_X16_FLOAT: source.stride = 8; break;
		case CELL_GCM_TEXTURE_Y16_X16:
		case CELL_GCM_TEXTURE_Y16_X16_FLOAT: source.stride = 4; break;
		case CELL_GCM_TEXTURE_A1R5G5B5:
		case CELL_GCM_TEXTURE_D1R5G5B5:
		case CELL_GCM_TEXTURE_A4R4G4B4:
		case CELL_GCM_TEXTURE_R5G6B5:
		case CELL_GCM_TEXTURE_G8B8:
		case CELL_GCM_TEXTURE_X16:
		case CELL_GCM_TEXTURE_DEPTH16:
		case CELL_GCM_TEXTURE_COMPRESSED_HILO8:
		case CELL_GCM_TEXTURE_COMPRESSED_HILO_S8: source.stride = 2; break;
		default: throw std::invalid_argument("Unsupported RSX GPU texture codec");
		}
		if (source.codec == C::copy && !compressed)
			source.codec = word == 4 ? C::swap32 : word == 2 ? C::swap16 :
			                                                   C::copy;
		source.pitch = layout.pitch_in_block * source.stride;
		source.slice_pitch = source.pitch * (source.height + source.border * 2);
		if (pair)
		{
			source.width = layout.width_in_texel;
			source.height = layout.height_in_texel;
			source.border = 0;
			source.slice_pitch = source.pitch * source.height;
		}
		else if (compressed)
		{
			source.border = 0;
			source.slice_pitch = source.pitch * source.height;
			if (source.depth > 1 && std::has_single_bit(UINT(layout.width_in_texel)) && std::has_single_bit(UINT(layout.height_in_texel)))
				source.layout = 2;
		}
		else if (swizzled)
		{
			source.layout = 1;
			source.swizzle_width = (source.border ? std::bit_ceil(source.width + 2 * source.border) : source.width) * ((std::max)(source.stride, 4u) / 4);
			source.swizzle_height = source.border ? std::bit_ceil(source.height + 2 * source.border) : source.height;
		}
		return source;
	}
} // namespace d3d12
