#pragma once

#include "../gcm_enums.h"
#include "simple_array.hpp"
#include "surface_row_span.hpp"
#include <array>
#include <utility>

namespace rsx
{
	namespace utility
	{
		rsx::simple_array<u8> get_rtt_indexes(surface_target color_target);
	}

	// A proven dormant color output only needs an empty native slot if
	// an active color or Z/S attachment keeps its intersecting guest texels live.
	// Raw pitch envelopes alone never justify omission.
	inline u8 find_dormant_color_aliases(const std::array<u32, 4>& addresses,
		const std::array<surface_row_span, 4>& rows, u8 selected, u8 writable,
		u32 zeta_address = 0, surface_row_span zeta = {})
	{
		u8 dormant = 0;
		for (u8 slot = 0; slot < 4; ++slot)
		{
			const u8 bit = 1u << slot;
			if (!(selected & bit) || (writable & bit) || !addresses[slot])
				continue;
			if (zeta_address && rows[slot].intersects(addresses[slot], zeta, zeta_address))
			{
				dormant |= bit;
				continue;
			}
			for (u8 other = 0; other < 4; ++other)
			{
				if ((selected & writable & (1u << other)) && addresses[other] &&
					rows[slot].intersects(addresses[slot], rows[other], addresses[other]))
				{
					dormant |= bit;
					break;
				}
			}
		}
		return dormant;
	}

	// Color slots are RSX slots, not a packed native RTV array. Both
	// backends release old targets first, then visit only mapped slots
	// selected by the guest. Preserve depth's relative order.
	template <typename Surface, typename Sample, typename BindColor, typename BindDepth, typename OnColor>
	std::pair<u8, u8> rebind_framebuffer_attachments(
		std::array<std::pair<u32, Surface>, 4>& colors, std::pair<u32, Surface>& depth,
		surface_target selection, const std::array<u32, 4>& addresses, u32 depth_address,
		Sample&& sample, BindColor&& bind_color, BindDepth&& bind_depth, OnColor&& on_color)
	{
		for (auto& color : colors)
		{
			if (color.second)
				sample(color.first, color.second, false);
			color = {};
		}

		const auto indices = utility::get_rtt_indexes(selection);
		std::pair<u8, u8> slots{indices.empty() ? u8{0} : indices.front(), 0};
		for (const auto slot : indices)
		{
			const auto address = addresses[slot];
			if (!address)
				continue;
			colors[slot] = {address, bind_color(slot, address)};
			on_color(slot);
			++slots.second;
		}

		if (depth.second)
			sample(depth.first, depth.second, true);
		depth = {};
		if (depth_address)
			depth = {depth_address, bind_depth(depth_address)};
		return slots;
	}
}
