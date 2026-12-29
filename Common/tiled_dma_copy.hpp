#pragma once

#include <util/types.hpp>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <utility>
#include "tiled_dma_address.h"

// Set this to 1 to force all decoding to be done on the CPU.
#define DEBUG_DMA_TILING 0

// This is a 1:1 port of the GPU code for my own sanity when debugging misplaced bits
// For a high-level explanation, read https://envytools.readthedocs.io/en/latest/hw/memory/vram.html
namespace rsx
{
#define RSX_DMA_OP_ENCODE_TILE 0
#define RSX_DMA_OP_DECODE_TILE 1

	struct tiled_dma_texel_offsets
	{
		uint32_t tiled = 0; // relative to the physical backing window
		uint32_t linear = 0;
	};

	// Strict planner for consumers that must know the exact byte
	// ranges before touching either buffer. No silent per-texel
	// clipping, underflow or cross-pitch wrapping on this path.
	static inline bool plan_tiled_dma_texel(uint32_t row, uint32_t col, const detiler_config& conf,
		u64 tiled_bytes, u64 linear_bytes, tiled_dma_texel_offsets& offsets)
	{
		offsets = {};
		const auto bpp = conf.image_bpp;
		if ((bpp != 2 && bpp != 4) || !conf.tile_size ||
			!conf.tile_pitch || conf.tile_pitch % RSX_TILE_WIDTH ||
			conf.num_tiles_per_row != conf.tile_pitch / RSX_TILE_WIDTH ||
			!conf.factor || conf.factor == 3 || u64(conf.prime) * conf.factor != conf.num_tiles_per_row ||
			row >= conf.image_height || col >= conf.image_width ||
			conf.tile_base_address % 65536 || conf.tile_address_offset % bpp ||
			conf.tile_address_offset >= conf.tile_size || conf.tile_rw_offset >= conf.tile_size)
			return false;
		const u64 row_bytes = u64(conf.image_width) * bpp;
		if (row_bytes > conf.image_pitch ||
			row_bytes > conf.tile_pitch - (conf.tile_address_offset % conf.tile_pitch))
			return false;

		const u64 logical = u64(row) * conf.tile_pitch + conf.tile_address_offset;
		const u64 linear = u64(row) * conf.image_pitch;
		const u64 end_x = u64(col + 1) * bpp;
		if (logical >= conf.tile_size || end_x > conf.tile_size - logical ||
			u64(conf.tile_base_address) + logical + end_x > (1ull << 32) ||
			linear >= linear_bytes || end_x > linear_bytes - linear || linear + end_x > (1ull << 32))
			return false;

		const u64 absolute = tiled_dma_address(row, col, conf);
		const u64 window_base = u64(conf.tile_base_address) + conf.tile_rw_offset;
		const u64 tile_end = u64(conf.tile_base_address) + conf.tile_size;
		if (absolute < window_base || absolute + bpp > tile_end || absolute + bpp > (1ull << 32) ||
			absolute - window_base + bpp > tiled_bytes)
			return false;

		offsets.tiled = static_cast<uint32_t>(absolute - window_base);
		offsets.linear = static_cast<uint32_t>(linear + end_x - bpp);
		return true;
	}

	static inline void tiled_dma_copy(const uint32_t row, const uint32_t col, const detiler_config& conf, char* tiled_data, char* linear_data, int direction)
	{
		const auto tile_address = tiled_dma_address(row, col, conf);
		// Calculate relative addresses and sample
		const uint32_t linear_image_offset = (row * conf.image_pitch) + (col * conf.image_bpp);
		const uint32_t tile_base_offset = tile_address - conf.tile_base_address;  // Distance from tile base address
		const uint32_t tile_data_offset = tile_base_offset - conf.tile_rw_offset; // Distance from data base address

		if (tile_base_offset >= conf.tile_size)
		{
			// Do not touch anything out of bounds
			return;
		}

		if (direction == RSX_DMA_OP_ENCODE_TILE)
		{
			std::memcpy(tiled_data + tile_data_offset, linear_data + linear_image_offset, conf.image_bpp);
		}
		else
		{
			std::memcpy(linear_data + linear_image_offset, tiled_data + tile_data_offset, conf.image_bpp);
		}
	}

	static inline std::pair<uint32_t, uint32_t> tiled_dma_pitch_factors(uint32_t pitch)
	{
		const uint32_t base = pitch >> 8;
		if ((pitch & (pitch - 1)) == 0)
			return {1u, base};
		for (const auto prime : {3u, 5u, 7u, 11u, 13u})
			if (base % prime == 0)
				return {prime, base / prime};
		return {};
	}

	// Entry point. In GPU code this is handled by dispatch + main
	template <typename T, bool Decode = false>
	void tile_texel_data(void* dst, const void* src, uint32_t base_address, uint32_t base_offset, uint32_t tile_size, uint8_t bank_sense, uint16_t row_pitch_in_bytes, uint16_t image_width, uint16_t image_height)
	{
		const auto [prime, factor] = tiled_dma_pitch_factors(row_pitch_in_bytes);
		const uint32_t tiles_per_row = prime * factor;
		constexpr int op = Decode ? RSX_DMA_OP_DECODE_TILE : RSX_DMA_OP_ENCODE_TILE;

		auto src2 = static_cast<char*>(const_cast<void*>(src));
		auto dst2 = static_cast<char*>(dst);

		const detiler_config dconf = {
			.prime = prime,
			.factor = factor,
			.num_tiles_per_row = tiles_per_row,
			.tile_base_address = base_address,
			.tile_size = tile_size,
			.tile_address_offset = base_offset,
			.tile_rw_offset = base_offset,
			.tile_pitch = row_pitch_in_bytes,
			.tile_bank = bank_sense,
			.image_width = image_width,
			.image_height = image_height,
			.image_pitch = row_pitch_in_bytes,
			.image_bpp = sizeof(T)
		};

		for (u16 row = 0; row < image_height; ++row)
		{
			for (u16 col = 0; col < image_width; ++col)
			{
				if constexpr (op == RSX_DMA_OP_DECODE_TILE)
				{
					tiled_dma_copy(row, col, dconf, src2, dst2, op);
				}
				else
				{
					tiled_dma_copy(row, col, dconf, dst2, src2, op);
				}
			}
		}
	}

	[[maybe_unused]] static auto tile_texel_data16 = tile_texel_data<u16, false>;
	[[maybe_unused]] static auto tile_texel_data32 = tile_texel_data<u32, false>;
	[[maybe_unused]] static auto detile_texel_data16 = tile_texel_data<u16, true>;
	[[maybe_unused]] static auto detile_texel_data32 = tile_texel_data<u32, true>;

#undef RSX_TILE_WIDTH
#undef RSX_TILE_HEIGHT
#undef RSX_DMA_OP_ENCODE_TILE
#undef RSX_DMA_OP_DECODE_TILE
}
