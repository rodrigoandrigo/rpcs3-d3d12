#pragma once

#include "D3D12ResolutionScale.h"
#include "D3D12Formats.h"
#include "Emu/Memory/vm.h"
#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/RSX/Common/surface_row_span.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <span>
#include <utility>
#include <vector>

namespace d3d12
{
	inline bool allow_shared_msaa()
	{
		static const bool enabled = []
		{
			const auto* value = std::getenv("RSX_D3D12_MSAA_MRT");
			return value && value[0] == '1' && !value[1];
		}();
		return enabled;
	}

	inline usz guest_color_component_bytes(rsx::surface_color_format format)
	{
		return format == rsx::surface_color_format::w16z16y16x16 ? 2
			: format == rsx::surface_color_format::w32z32y32x32 ? 4 : rsx::get_format_block_size_in_bytes(format);
	}

	// Restrict differing RSX formats to known channel-compatible UNORM
	// variants. Equal byte width or a shared typeless family alone is
	// insufficient: different component order changes the guest bytes.
	inline bool color_alias_is_bit_compatible(rsx::surface_color_format source, rsx::surface_color_format destination)
	{
		if (source == destination)
			return true;
		const auto native = get_color_surface_format(source);
		if (native != get_color_surface_format(destination) ||
			rsx::get_format_block_size_in_bytes(source) != rsx::get_format_block_size_in_bytes(destination) ||
			guest_color_component_bytes(source) != guest_color_component_bytes(destination))
			return false;
		switch (native)
		{
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B5G5R5A1_UNORM:
			return true;
		default:
			return false;
		}
	}

	// These two RSX color words use the same byte reversal at each
	// guest boundary. Reinterpret the stored bytes, not the logical
	// shader RGBA channels. Keep X8/implicit-alpha and depth out.
	inline bool color_alias_can_copy_through_buffer(rsx::surface_color_format source, rsx::surface_color_format destination)
	{
		using color = rsx::surface_color_format;
		static const bool enabled = []
		{
			const auto* flag = std::getenv("RSX_D3D12_COLOR_REINTERPRET");
			return flag && flag[0] == '1' && !flag[1];
		}();
		return enabled && ((source == color::a8r8g8b8 && destination == color::a8b8g8r8) ||
			(source == color::a8b8g8r8 && destination == color::a8r8g8b8));
	}

	inline bool color_inheritance_formats_compatible(rsx::surface_color_format source, rsx::surface_color_format destination)
	{
		return color_alias_is_bit_compatible(source, destination) ||
			color_alias_can_copy_through_buffer(source, destination);
	}

	// Use emulated pixel sizes and AA grid. The DXGI format/extent may
	// expand zeta or be scaled and does not describe guest byte ownership.
	inline rsx::surface_row_span guest_surface_rows(u32 width, u32 height, u32 samples, u32 pitch,
		rsx::surface_color_format color, rsx::surface_depth_format2 depth, bool is_depth)
	{
		const u64 row_bytes = u64(width) * (samples > 1 ? 2 : 1) *
			(is_depth ? rsx::get_format_block_size_in_bytes(depth) : rsx::get_format_block_size_in_bytes(color));
		const u64 rows = u64(height) * (samples > 1 ? samples / 2 : 1);
		if (row_bytes > UINT32_MAX || rows > UINT32_MAX)
			return {};
		return {pitch, static_cast<u32>(row_bytes), static_cast<u32>(rows)};
	}

	struct guest_draw_rows
	{
		rsx::surface_row_span rows{};
		u32 address = 0;
		u64 packed_start = 0;
	};

	// The accepted shared draw is unscaled, so the native scissor covers
	// the same logical pixels. Each boundary expands to a whole sample word.
	inline guest_draw_rows shared_draw_rows(u32 address, rsx::surface_row_span full,
		guest_extent extent, u32 samples, u32 word, const D3D12_RECT& clip)
	{
		if (!full.valid() || !word)
			return {full, address, 0};
		const auto edge = [](LONG value, u32 limit) { return static_cast<u32>(std::clamp<s64>(value, 0, limit)); };
		const u32 x1 = edge(clip.left, extent.width), x2 = edge(clip.right, extent.width);
		const u32 y1 = edge(clip.top, extent.height), y2 = edge(clip.bottom, extent.height);
		const u32 sx = samples > 1 ? 2 : 1, sy = samples / sx;
		if (x1 >= x2 || y1 >= y2 || u64(extent.width) * sx * word != full.row_bytes ||
			u64(extent.height) * sy != full.rows)
			return {full, address, 0}; // conservative on an empty or inconsistent clip
		const u64 x = u64(x1) * sx * word, y = u64(y1) * sy;
		const u64 start = u64(address) + y * full.pitch + x;
		const rsx::surface_row_span rows{full.pitch, (x2 - x1) * sx * word, (y2 - y1) * sy};
		if (start > UINT32_MAX || rows.occupied_bytes() > (1ull << 32) - start)
			return {full, address, 0};
		return {rows, static_cast<u32>(start), y * full.row_bytes + x};
	}

	struct guest_color_overlay
	{
		u32 x = 0, y = 0, width = 0, height = 0;
		explicit operator bool() const { return width && height; }
		bool operator==(const guest_color_overlay&) const = default;

		bool intersects(const guest_color_overlay& other) const
		{
			return *this && other &&
				u64(x) < u64(other.x) + other.width && u64(other.x) < u64(x) + width &&
				u64(y) < u64(other.y) + other.height && u64(other.y) < u64(y) + height;
		}
	};

	// Prove the clipped component. The caller accounts separately for
	// any earlier channel writes that may own bits of the full grid.
	inline guest_draw_rows native_blit_transfer_rows(ID3D12Resource* image, u32 address,
		rsx::surface_row_span full, rsx::surface_color_format format, guest_color_overlay clip,
		bool is_depth)
	{
		if (!clip || is_depth || !full.valid())
			return {};
		const auto desc = image->GetDesc();
		const auto extent = guest_size(image);
		if (desc.SampleDesc.Count != 1 || desc.Width != extent.width || desc.Height != extent.height ||
			(desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM && desc.Format != DXGI_FORMAT_B5G6R5_UNORM) ||
			(clip.width == extent.width && clip.height == extent.height) ||
			u64(clip.x) + clip.width > extent.width || u64(clip.y) + clip.height > extent.height)
			return {};
		const u32 word = rsx::get_format_block_size_in_bytes(format);
		const auto written = shared_draw_rows(address, full, extent, 1, word,
			{LONG(clip.x), LONG(clip.y), LONG(clip.x + clip.width), LONG(clip.y + clip.height)});
		if (!written.rows.valid() || written.rows.rows != clip.height || written.rows.row_bytes != u64(clip.width) * word)
			return {};
		return written;
	}

	struct guest_color_overlap
	{
		guest_color_overlay source, destination;
		explicit operator bool() const { return static_cast<bool>(source) && static_cast<bool>(destination); }
		bool operator==(const guest_color_overlap&) const = default;
		bool covers_source(u32 width, u32 height) const
		{
			return source == guest_color_overlay{0, 0, width, height};
		}
	};

	inline guest_color_overlap rectangular_color_overlap(u32 dst_address, rsx::surface_row_span dst,
		u32 src_address, rsx::surface_row_span src, rsx::surface_color_format format)
	{
		const auto overlap = dst.rectangular_overlap(dst_address, src, src_address);
		const u32 pixel = rsx::get_format_block_size_in_bytes(format);
		if (!overlap || overlap.first_x % pixel || overlap.second_x % pixel || overlap.width % pixel ||
			src.row_bytes % pixel || dst.row_bytes % pixel)
			return {};
		return {{overlap.second_x / pixel, overlap.second_y, overlap.width / pixel, overlap.height},
			{overlap.first_x / pixel, overlap.first_y, overlap.width / pixel, overlap.height}};
	}

	// Bounded exact runs for sequential inheritance. Any source bytes
	// not represented by the plan must be published separately.
	struct exact_color_run_plan
	{
		static constexpr usz max_regions = 8;
		std::array<guest_color_overlap, max_regions> pieces{};
		usz count = 0;
		u64 covered_bytes = 0;
		auto regions() const { return std::span(pieces).first(count); }
		bool covers_source(rsx::surface_row_span src) const
		{
			return count && covered_bytes == src.packed_bytes();
		}
	};

	inline exact_color_run_plan exact_color_overlap(u32 dst_address, rsx::surface_row_span dst,
		u32 src_address, rsx::surface_row_span src, rsx::surface_color_format format)
	{
		exact_color_run_plan result;
		const u32 pixel = rsx::get_format_block_size_in_bytes(format);
		if (!src.valid() || !dst.valid() || !pixel || src.row_bytes % pixel || dst.row_bytes % pixel)
			return {};
		const auto complete = dst.visit_overlap(dst_address, src, src_address, [&](rsx::surface_row_overlap part)
		{
			if (part.first_x % pixel || part.second_x % pixel || part.width % pixel)
				return false;
			const guest_color_overlap next{
				{part.second_x / pixel, part.second_y, part.width / pixel, 1},
				{part.first_x / pixel, part.first_y, part.width / pixel, 1}};
			result.covered_bytes += part.width;
			if (result.count && src.pitch == dst.pitch)
			{
				auto& previous = result.pieces[result.count - 1];
				if (next.source.x == previous.source.x && next.destination.x == previous.destination.x &&
					next.source.width == previous.source.width &&
					next.source.y == u64(previous.source.y) + previous.source.height &&
					next.destination.y == u64(previous.destination.y) + previous.destination.height)
				{
					++previous.source.height;
					++previous.destination.height;
					return true;
				}
			}
			if (result.count == result.pieces.size())
				return false;
			result.pieces[result.count++] = next;
			return true;
		});
		return complete && result.count > 1 ? result : exact_color_run_plan{};
	}

	inline exact_color_run_plan complete_color_overlap(u32 dst_address, rsx::surface_row_span dst,
		u32 src_address, rsx::surface_row_span src, rsx::surface_color_format format)
	{
		auto plan = exact_color_overlap(dst_address, dst, src_address, src, format);
		return plan.covers_source(src) ? plan : exact_color_run_plan{};
	}

	inline bool valid_guest_color_exclusions(rsx::surface_row_span layout, u32 word,
		std::span<const guest_color_overlay> sorted)
	{
		if (!layout.valid() || !word || layout.row_bytes % word)
			return false;
		for (usz i = 0; i < sorted.size(); ++i)
		{
			const auto& part = sorted[i];
			if (!part || (u64(part.x) + part.width) * word > layout.row_bytes ||
				u64(part.y) + part.height > layout.rows || (i && sorted[i - 1].x > part.x))
				return false;
			for (usz j = 0; j < i; ++j)
				if (part.intersects(sorted[j]))
					return false;
		}
		return true;
	}

	// Walk each row's gaps without touching pitched padding. The caller
	// validates the ordered exclusions against this grid once.
	template <typename Copy>
	void for_each_guest_gap(rsx::surface_row_span layout, u32 word,
		std::span<const guest_color_overlay> sorted, Copy&& copy)
	{
		layout.for_each_texel_run(0, layout.occupied_bytes(), [&](u64 pitched, u64 packed, u64 length)
		{
			const auto row = pitched / layout.pitch;
			u64 cursor = 0;
			for (const auto& part : sorted)
			{
				if (row < part.y || row - part.y >= part.height)
					continue;
				const u64 first = u64(part.x) * word;
				if (cursor < first)
					copy(pitched + cursor, packed + cursor, first - cursor);
				cursor = (u64(part.x) + part.width) * word;
			}
			if (cursor < length)
				copy(pitched + cursor, packed + cursor, length - cursor);
		});
	}

	// Both scatter writeback and restore traverse the same byte runs.
	// Bytes of the rectangle and pitch padding are never touched.
	template <typename Copy>
	void for_each_guest_run_outside(rsx::surface_row_span layout, guest_color_overlay overlay, u64 pixel_size, Copy&& copy)
	{
		const u64 left = u64(overlay.x) * pixel_size;
		const u64 right = (u64(overlay.x) + overlay.width) * pixel_size;
		ensure(!overlay || (pixel_size && right <= layout.row_bytes && u64(overlay.y) + overlay.height <= layout.rows));
		layout.for_each_texel_run(0, layout.occupied_bytes(), [&](u64 pitched, u64 packed, u64 length)
		{
			const u64 row = pitched / layout.pitch;
			if (!overlay || row < overlay.y || row - overlay.y >= overlay.height)
			{
				copy(pitched, packed, length);
				return;
			}
			if (left)
				copy(pitched, packed, left);
			if (right < length)
				copy(pitched + right, packed + right, length - right);
		});
	}

	struct decoded_guest_grid
	{
		std::vector<std::byte> pixels;
		std::vector<std::byte> stencil;
	};

	inline u64 commit_guest_grid(u32 address, std::span<const std::byte> bytes, u32 pitch, u32 rows,
		guest_color_overlay excluded = {}, u64 pixel_size = 1)
	{
		ensure(rows && bytes.size() % rows == 0);
		const rsx::surface_row_span layout{pitch, ::narrow<u32>(bytes.size() / rows), rows};
		const u64 occupied = layout.occupied_bytes();
		ensure(occupied && bytes.size() == layout.packed_bytes() &&
			occupied <= 0xffffffffu && occupied <= (1ull << 32) - address);
		ensure(vm::check_addr(address, vm::page_writable, ::narrow<u32>(occupied)));
		auto* destination = vm::get_super_ptr<std::byte>(address);
		u64 committed = 0;
		for_each_guest_run_outside(layout, excluded, pixel_size, [&](u64 pitched, u64 packed, u64 length)
		{
			std::memcpy(destination + pitched, bytes.data() + packed, length);
			committed += length;
		});
		return committed;
	}

	// In these exact encodings the canonical download reverses each
	// native 32-bit texel. Return masks indexed by guest byte offset,
	// not by the shader's RGBA channel number.
	inline u8 guest_color_byte_mask_for_format(rsx::surface_color_format format, u8 native_mask)
	{
		const auto bit = [&](u8 channel, u8 offset) -> u8 { return (native_mask & channel) ? (1u << offset) : 0; };
		const auto alpha_green = bit(D3D12_COLOR_WRITE_ENABLE_ALPHA, 0) | bit(D3D12_COLOR_WRITE_ENABLE_GREEN, 2);
		if (format == rsx::surface_color_format::a8r8g8b8 ||
			format == rsx::surface_color_format::x8r8g8b8_o8r8g8b8 ||
			format == rsx::surface_color_format::x8r8g8b8_z8r8g8b8)
			return alpha_green | bit(D3D12_COLOR_WRITE_ENABLE_RED, 1) | bit(D3D12_COLOR_WRITE_ENABLE_BLUE, 3);
		if (format == rsx::surface_color_format::a8b8g8r8 ||
			format == rsx::surface_color_format::x8b8g8r8_o8b8g8r8 ||
			format == rsx::surface_color_format::x8b8g8r8_z8b8g8r8)
			return alpha_green | bit(D3D12_COLOR_WRITE_ENABLE_BLUE, 1) | bit(D3D12_COLOR_WRITE_ENABLE_RED, 3);
		return 0xf;
	}

	inline constexpr rsx::surface_byte_authority guest_lane_authority(u8 lanes, u8 word)
	{
		rsx::surface_byte_authority result{{}, word};
		for (u32 lane = 0; lane < word; ++lane)
			if (lanes & (1u << lane)) result.bits[lane] = 0xff;
		return result;
	}

	// Comparison masks and stencil operation inputs are different.
	// Constant operations can merge only their written bits; arithmetic
	// operations may depend on old bits outside that write mask.
	inline constexpr bool comparison_reads_old(rsx::comparison_function op)
	{
		return op != rsx::comparison_function::always && op != rsx::comparison_function::never;
	}

	inline constexpr bool comparison_reads_old(D3D12_COMPARISON_FUNC op)
	{
		return op != D3D12_COMPARISON_FUNC_ALWAYS && op != D3D12_COMPARISON_FUNC_NEVER;
	}

	// Modulo-256 carry or borrow can only affect the same bit or a
	// higher one. A saturating operation also observes overflow and
	// keeps full-byte read authority.
	inline constexpr u8 wrap_stencil_input_mask(u8 write_mask)
	{
		write_mask |= write_mask >> 1;
		write_mask |= write_mask >> 2;
		write_mask |= write_mask >> 4;
		return write_mask;
	}

	inline constexpr u8 stencil_op_read_mask(rsx::stencil_op op, u8 write_mask)
	{
		if (!write_mask || op == rsx::stencil_op::keep || op == rsx::stencil_op::replace || op == rsx::stencil_op::zero)
			return 0;
		if (op == rsx::stencil_op::invert)
			return write_mask;
		if (op == rsx::stencil_op::incr_wrap || op == rsx::stencil_op::decr_wrap)
			return wrap_stencil_input_mask(write_mask);
		return 0xff;
	}

	// Union access masks from the branches whose depth/stencil outcomes
	// are possible. A conditional branch still counts if it might run.
	inline constexpr u8 reachable_stencil_op_bits(u8 fail, u8 pass, u8 depth_fail,
		bool stencil_always, bool stencil_never, bool depth_always, bool depth_never)
	{
		return (stencil_always ? 0 : fail) |
			(stencil_never || depth_never ? 0 : pass) |
			(stencil_never || depth_always ? 0 : depth_fail);
	}

	inline u8 native_stencil_op_read_mask(const D3D12_DEPTH_STENCIL_DESC& ds)
	{
		if (!ds.StencilEnable || !ds.StencilWriteMask)
			return 0;
		const auto dependent = [&](D3D12_STENCIL_OP op) -> u8
		{
			if (op == D3D12_STENCIL_OP_KEEP || op == D3D12_STENCIL_OP_REPLACE || op == D3D12_STENCIL_OP_ZERO)
				return 0;
			if (op == D3D12_STENCIL_OP_INVERT)
				return ds.StencilWriteMask;
			if (op == D3D12_STENCIL_OP_INCR || op == D3D12_STENCIL_OP_DECR)
				return wrap_stencil_input_mask(ds.StencilWriteMask);
			return 0xff;
		};
		const auto face = [&](const D3D12_DEPTH_STENCILOP_DESC& s)
		{
			return reachable_stencil_op_bits(dependent(s.StencilFailOp), dependent(s.StencilPassOp),
				dependent(s.StencilDepthFailOp), s.StencilFunc == D3D12_COMPARISON_FUNC_ALWAYS,
				s.StencilFunc == D3D12_COMPARISON_FUNC_NEVER, !ds.DepthEnable || ds.DepthFunc == D3D12_COMPARISON_FUNC_ALWAYS,
				ds.DepthEnable && ds.DepthFunc == D3D12_COMPARISON_FUNC_NEVER);
		};
		return face(ds.FrontFace) | face(ds.BackFace);
	}

	inline constexpr rsx::surface_byte_authority guest_zeta_test_authority(
		u8 lanes, u8 word, u8 stencil_read_mask, u8 stencil_op_bits)
	{
		auto result = guest_lane_authority(lanes, word);
		if (word == 4 && (lanes & 8))
			result.bits[3] = stencil_op_bits | stencil_read_mask;
		return result;
	}

	// Native masks may enable a channel that has no storage. Do not
	// give that channel guest write or blend-read authority. Keep native
	// PSO masks unchanged, and do not strip X/forced alpha in packed words.
	inline constexpr u8 stored_color_write_mask(rsx::surface_color_format format, u8 mask)
	{
		switch (format)
		{
		case rsx::surface_color_format::b8:
		case rsx::surface_color_format::x32:
			return mask & D3D12_COLOR_WRITE_ENABLE_RED;
		case rsx::surface_color_format::g8b8:
			return mask & (D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN);
		case rsx::surface_color_format::r5g6b5:
			return mask & (D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE);
		default:
			return mask;
		}
	}

	inline constexpr bool shared_blend_copy_format(rsx::surface_color_format format)
	{
		// The stored value is finite UNORM. A floating destination is
		// not assumed irrelevant when arithmetic would multiply a NaN.
		return format == rsx::surface_color_format::a8r8g8b8 || format == rsx::surface_color_format::a8b8g8r8;
	}

	template <typename Registers>
	inline bool shared_guest_blend_copies(rsx::surface_color_format format, const Registers& regs)
	{
		return shared_blend_copy_format(format) &&
			regs.blend_equation_rgb() == rsx::blend_equation::add && regs.blend_equation_a() == rsx::blend_equation::add &&
			regs.blend_func_sfactor_rgb() == rsx::blend_factor::one && regs.blend_func_sfactor_a() == rsx::blend_factor::one &&
			regs.blend_func_dfactor_rgb() == rsx::blend_factor::zero && regs.blend_func_dfactor_a() == rsx::blend_factor::zero;
	}

	inline bool shared_native_blend_copies(rsx::surface_color_format format, const D3D12_RENDER_TARGET_BLEND_DESC& slot)
	{
		return shared_blend_copy_format(format) && slot.BlendOp == D3D12_BLEND_OP_ADD &&
			slot.BlendOpAlpha == D3D12_BLEND_OP_ADD && slot.SrcBlend == D3D12_BLEND_ONE &&
			slot.SrcBlendAlpha == D3D12_BLEND_ONE && slot.DestBlend == D3D12_BLEND_ZERO &&
			slot.DestBlendAlpha == D3D12_BLEND_ZERO;
	}

	// In finite A8 UNORM, add/subtract/reverse-subtract blend is
	// dependent on the selected destination components and, for
	// RGB factors that explicitly read it, the destination alpha.
	// Saturate and unknown modes keep the full-texel proof. Keep
	// guest dependency derivation separate from the actual PSO.
	inline constexpr bool local_guest_blend_op(rsx::blend_equation op)
	{
		using enum rsx::blend_equation;
		return op == add || op == subtract || op == reverse_subtract;
	}

	inline constexpr bool known_guest_blend_factor(rsx::blend_factor factor)
	{
		using enum rsx::blend_factor;
		switch (factor)
		{
		case zero:
		case one:
		case src_color:
		case one_minus_src_color:
		case src_alpha:
		case one_minus_src_alpha:
		case dst_color:
		case one_minus_dst_color:
		case constant_color:
		case one_minus_constant_color:
		case constant_alpha:
		case one_minus_constant_alpha:
		case dst_alpha:
		case one_minus_dst_alpha:
			return true;
		default:
			return false;
		}
	}

	template <typename Registers>
	inline u8 shared_guest_blend_read_channels(rsx::surface_color_format format, const Registers& regs, u8 writes)
	{
		if (!writes || shared_guest_blend_copies(format, regs))
			return 0;
		const auto src_rgb = regs.blend_func_sfactor_rgb();
		const auto dst_rgb = regs.blend_func_dfactor_rgb();
		if (!shared_blend_copy_format(format) ||
			!local_guest_blend_op(regs.blend_equation_rgb()) || !local_guest_blend_op(regs.blend_equation_a()) ||
			!known_guest_blend_factor(src_rgb) || !known_guest_blend_factor(dst_rgb) ||
			!known_guest_blend_factor(regs.blend_func_sfactor_a()) ||
			!known_guest_blend_factor(regs.blend_func_dfactor_a()))
			return D3D12_COLOR_WRITE_ENABLE_ALL;
		const auto reads_alpha = [](rsx::blend_factor factor)
		{
			return factor == rsx::blend_factor::dst_alpha || factor == rsx::blend_factor::one_minus_dst_alpha;
		};
		if ((writes & ~D3D12_COLOR_WRITE_ENABLE_ALPHA) && (reads_alpha(src_rgb) || reads_alpha(dst_rgb)))
			writes |= D3D12_COLOR_WRITE_ENABLE_ALPHA;
		return writes;
	}

	inline constexpr bool local_native_blend_op(D3D12_BLEND_OP op)
	{
		return op == D3D12_BLEND_OP_ADD || op == D3D12_BLEND_OP_SUBTRACT || op == D3D12_BLEND_OP_REV_SUBTRACT;
	}

	inline constexpr bool known_native_blend_factor(D3D12_BLEND factor)
	{
		switch (factor)
		{
		case D3D12_BLEND_ZERO:
		case D3D12_BLEND_ONE:
		case D3D12_BLEND_SRC_COLOR:
		case D3D12_BLEND_INV_SRC_COLOR:
		case D3D12_BLEND_SRC_ALPHA:
		case D3D12_BLEND_INV_SRC_ALPHA:
		case D3D12_BLEND_DEST_COLOR:
		case D3D12_BLEND_INV_DEST_COLOR:
		case D3D12_BLEND_BLEND_FACTOR:
		case D3D12_BLEND_INV_BLEND_FACTOR:
		// The PSO builder emits these only when supported. They
		// refer to the blend constant, not to the target's alpha.
		case D3D12_BLEND_ALPHA_FACTOR:
		case D3D12_BLEND_INV_ALPHA_FACTOR:
		case D3D12_BLEND_DEST_ALPHA:
		case D3D12_BLEND_INV_DEST_ALPHA:
			return true;
		default:
			return false;
		}
	}

	inline u8 shared_native_blend_read_channels(rsx::surface_color_format format,
		const D3D12_RENDER_TARGET_BLEND_DESC& slot, u8 writes)
	{
		if (!writes || !slot.BlendEnable || shared_native_blend_copies(format, slot))
			return 0;
		if (!shared_blend_copy_format(format) ||
			!local_native_blend_op(slot.BlendOp) || !local_native_blend_op(slot.BlendOpAlpha) ||
			!known_native_blend_factor(slot.SrcBlend) || !known_native_blend_factor(slot.DestBlend) ||
			!known_native_blend_factor(slot.SrcBlendAlpha) || !known_native_blend_factor(slot.DestBlendAlpha))
			return D3D12_COLOR_WRITE_ENABLE_ALL;
		const auto reads_alpha = [](D3D12_BLEND factor)
		{
			return factor == D3D12_BLEND_DEST_ALPHA || factor == D3D12_BLEND_INV_DEST_ALPHA;
		};
		if ((writes & ~D3D12_COLOR_WRITE_ENABLE_ALPHA) && (reads_alpha(slot.SrcBlend) || reads_alpha(slot.DestBlend)))
			writes |= D3D12_COLOR_WRITE_ENABLE_ALPHA;
		return writes;
	}

	inline rsx::surface_byte_authority shared_blend_read_authority(rsx::surface_color_format format,
		u8 channels, u8 word)
	{
		if (!shared_blend_copy_format(format))
		{
			// Outside A8, an unknown blend protects the entire guest
			// word, including packed bits that are not color channels.
			rsx::surface_byte_authority result{{}, word};
			if (channels)
				std::fill_n(result.bits.begin(), word, u8{0xff});
			return result;
		}
		return guest_lane_authority(guest_color_byte_mask_for_format(format, channels), word);
	}

	inline rsx::surface_byte_authority shared_guest_color_authority(rsx::surface_color_format format, u8 native)
	{
		switch (format)
		{
		case rsx::surface_color_format::a8r8g8b8:
		case rsx::surface_color_format::a8b8g8r8:
		case rsx::surface_color_format::x8r8g8b8_o8r8g8b8:
		case rsx::surface_color_format::x8r8g8b8_z8r8g8b8:
		case rsx::surface_color_format::x8b8g8r8_o8b8g8r8:
		case rsx::surface_color_format::x8b8g8r8_z8b8g8r8:
			return guest_lane_authority(guest_color_byte_mask_for_format(format, native), 4);
		case rsx::surface_color_format::x1r5g5b5_o1r5g5b5:
		case rsx::surface_color_format::x1r5g5b5_z1r5g5b5:
		{
			// Native A1R5G5B5 is stored as guest ARRRRRGG/GGGBBBBB.
			const u8 high = (native & D3D12_COLOR_WRITE_ENABLE_ALPHA ? 0x80 : 0) |
				(native & D3D12_COLOR_WRITE_ENABLE_RED ? 0x7c : 0) |
				(native & D3D12_COLOR_WRITE_ENABLE_GREEN ? 0x03 : 0);
			const u8 low = (native & D3D12_COLOR_WRITE_ENABLE_GREEN ? 0xe0 : 0) |
				(native & D3D12_COLOR_WRITE_ENABLE_BLUE ? 0x1f : 0);
			return {{high, low}, 2};
		}
		case rsx::surface_color_format::b8:
			return guest_lane_authority(native & D3D12_COLOR_WRITE_ENABLE_RED ? 1 : 0, 1);
		case rsx::surface_color_format::g8b8:
			// R8G8 is packed as a reversed 16-bit guest word: G, then R.
			return guest_lane_authority((native & D3D12_COLOR_WRITE_ENABLE_GREEN ? 1 : 0) |
				(native & D3D12_COLOR_WRITE_ENABLE_RED ? 2 : 0), 2);
		case rsx::surface_color_format::x32:
			return guest_lane_authority(native & D3D12_COLOR_WRITE_ENABLE_RED ? 0xf : 0, 4);
		case rsx::surface_color_format::r5g6b5:
		{
			// The high guest byte holds RRRRRGGG; the low byte GGGBBBBB.
			const u32 high = (native & D3D12_COLOR_WRITE_ENABLE_RED ? 0xf8 : 0) |
				(native & D3D12_COLOR_WRITE_ENABLE_GREEN ? 0x07 : 0);
			const u32 low = (native & D3D12_COLOR_WRITE_ENABLE_GREEN ? 0xe0 : 0) |
				(native & D3D12_COLOR_WRITE_ENABLE_BLUE ? 0x1f : 0);
			return {{static_cast<u8>(high), static_cast<u8>(low)}, 2};
		}
		case rsx::surface_color_format::w16z16y16x16:
		case rsx::surface_color_format::w32z32y32x32:
		{
			// Packing reverses bytes inside each scalar, not the order
			// of native R/G/B/A components; a masked component owns all
			// of its stored bytes without touching its neighbors.
			const u8 component = format == rsx::surface_color_format::w16z16y16x16 ? 2 : 4;
			rsx::surface_byte_authority result{{}, static_cast<u8>(4 * component)};
			for (u8 channel = 0; channel < 4; ++channel)
				if (native & (1u << channel))
					for (u8 byte = 0; byte < component; ++byte)
						result.bits[channel * component + byte] = 0xff;
			return result;
		}
		default:
			return {};
		}
	}

	// A format with no exact byte contract (or a scaled/resolved image)
	// must retain the original full-grid path. A valid zero mask is
	// different: the native mask writes no stored component.
	inline rsx::surface_byte_authority exact_guest_color_authority(rsx::surface_color_format format,
		ID3D12Resource* image, u8 native_mask)
	{
		const auto desc = image->GetDesc();
		const auto extent = guest_size(image);
		const auto samples = desc.SampleDesc.Count;
		const bool exact_sample_grid = samples == 1 || ((samples == 2 || samples == 4) &&
			(format == rsx::surface_color_format::a8r8g8b8 || format == rsx::surface_color_format::a8b8g8r8));
		if (!exact_sample_grid || desc.Width != extent.width || desc.Height != extent.height ||
			desc.Format != get_color_surface_format(format))
			return {};
		return shared_guest_color_authority(format, native_mask);
	}

	inline u64 commit_shared_guest_bits(u32 address, std::span<const std::byte> bytes,
		rsx::surface_row_span grid, const rsx::surface_byte_authority& authority, guest_color_overlay excluded = {})
	{
		ensure(authority.valid() && grid.valid() && grid.row_bytes % authority.word == 0 && bytes.size() == grid.packed_bytes() &&
			grid.occupied_bytes() <= UINT32_MAX && grid.occupied_bytes() <= (1ull << 32) - address &&
			vm::check_addr(address, vm::page_writable, ::narrow<u32>(grid.occupied_bytes())));
		if (!authority) return 0;
		if (authority.full())
			return commit_guest_grid(address, bytes, grid.pitch, grid.rows, excluded, authority.word);
		auto* destination = vm::get_super_ptr<u8>(address);
		u64 committed = 0;
		// Both surviving runs of an excluded rectangle start on a guest
		// texel boundary, so the per-word bit phase is unchanged.
		for_each_guest_run_outside(grid, excluded, authority.word, [&](u64 pitched, u64 packed, u64 length)
		{
			for (u8 lane = 0; lane < authority.word; ++lane)
			{
				const u8 mask = authority.at(lane);
				if (!mask) continue;
				for (u64 x = lane; x < length; x += authority.word)
				{
					auto& dest = destination[pitched + x];
					dest = (dest & ~mask) | (std::to_integer<u8>(bytes[packed + x]) & mask);
				}
				committed += length / authority.word;
			}
		});
		return committed;
	}

	// A cached GPU blit overwrites every component, but only in its
	// proven guest rectangle. Native readback may still be a full grid.
	inline u64 commit_guest_blit_rect(u32 address, std::span<const std::byte> bytes,
		rsx::surface_row_span grid, guest_color_overlay rect, u32 word)
	{
		const u64 occupied = grid.occupied_bytes();
		ensure(word && rect && occupied && occupied <= UINT32_MAX && occupied <= (1ull << 32) - address &&
			bytes.size() == grid.packed_bytes() && (u64(rect.x) + rect.width) * word <= grid.row_bytes &&
			u64(rect.y) + rect.height <= grid.rows &&
			vm::check_addr(address, vm::page_writable, ::narrow<u32>(occupied)));
		auto* dest = vm::get_super_ptr<std::byte>(address);
		const u64 left = u64(rect.x) * word, length = u64(rect.width) * word;
		for (u32 y = rect.y; y < rect.y + rect.height; ++y)
			std::memcpy(dest + u64(y) * grid.pitch + left, bytes.data() + u64(y) * grid.row_bytes + left, length);
		return length * rect.height;
	}

	inline u64 commit_guest_color_grid(u32 address, std::span<const std::byte> bytes, u32 pitch, u32 rows,
		rsx::surface_color_format format, ID3D12Resource* image, u8 native_mask, guest_color_overlay excluded = {})
	{
		const auto authority = exact_guest_color_authority(format, image, native_mask);
		if (!authority.valid())
			return commit_guest_grid(address, bytes, pitch, rows, excluded, rsx::get_format_block_size_in_bytes(format));
		ensure(rows && bytes.size() % rows == 0);
		return commit_shared_guest_bits(address, bytes, {pitch, ::narrow<u32>(bytes.size() / rows), rows}, authority, excluded);
	}

	// Guest Z24S8 is big-endian: three Z bytes followed by one
	// stencil byte. Track native write authority rather than rewriting
	// an unchanged aspect from a decoded/quantized GPU snapshot.
	struct guest_z24s8_writes
	{
		bool depth;
		u8 stencil_mask;

		// Z24 occupies guest bytes 0..2, stencil occupies byte 3.
		constexpr u8 byte_lanes(bool z16 = false) const
		{
			return (depth ? (z16 ? 0x3 : 0x7) : 0) | (stencil_mask ? 0x8 : 0);
		}
	};

	inline constexpr rsx::surface_byte_authority guest_zeta_write_authority(guest_z24s8_writes writes, u8 word)
	{
		auto result = guest_lane_authority(writes.byte_lanes(word == 2), word);
		if (word == 4)
			result.bits[3] = writes.stencil_mask;
		return result;
	}

	inline constexpr bool shared_zeta_is_16bit(rsx::surface_depth_format2 format)
	{
		return format == rsx::surface_depth_format2::z16_uint || format == rsx::surface_depth_format2::z16_float;
	}

	inline constexpr bool supports_shared_guest_zeta(rsx::surface_depth_format2 format, u8 write_lanes, bool native_z16f_restore = false)
	{
		switch (format)
		{
		case rsx::surface_depth_format2::z16_uint:
		case rsx::surface_depth_format2::z24s8_uint:
			return true;
		case rsx::surface_depth_format2::z16_float:
			return !write_lanes || (native_z16f_restore && write_lanes == 0x3);
		case rsx::surface_depth_format2::z24s8_float:
			return (write_lanes & ~0x8u) == 0; // publish stencil only, never quantize float Z
		default:
			return false;
		}
	}

	inline constexpr bool supports_equal_guest_zeta(rsx::surface_depth_format2 format,
		u32 samples, guest_z24s8_writes writes, bool raw_z24_restore)
	{
		// D24's native depth plane packs exactly at 1x. A color
		// alias may change its bytes too, so require exact restore
		// before allowing depth to participate in equality mode.
		// A Z24F stencil tie is only eligible if the caller can
		// restore stencil independently and proves depth is untouched.
		return samples == 1 &&
			((format == rsx::surface_depth_format2::z16_uint && writes.depth && !writes.stencil_mask) ||
			 (format == rsx::surface_depth_format2::z24s8_uint &&
			  (writes.depth ? raw_z24_restore : writes.stencil_mask != 0)) ||
			 (format == rsx::surface_depth_format2::z24s8_float &&
			  !writes.depth && writes.stencil_mask && raw_z24_restore));
	}

	// Stencil readback is one byte per sample; the guest's original
	// Z24S8 grid keeps four bytes per sample. Never manufacture a depth
	// value just to marshal the stencil write back to its fourth byte.
	inline u64 commit_guest_stencil_slice(u32 address, std::span<const std::byte> stencil,
		rsx::surface_row_span full, guest_draw_rows slice, u8 write_mask)
	{
		const auto& selected = slice.rows;
		ensure(write_mask && full.valid() && selected.valid() && full.pitch == selected.pitch &&
			full.row_bytes % 4 == 0 && selected.row_bytes % 4 == 0 && slice.packed_start % 4 == 0 &&
			stencil.size() == full.packed_bytes() / 4);
		const u64 top = slice.packed_start / full.row_bytes, left = slice.packed_start % full.row_bytes;
		const u64 start = u64(address) + top * full.pitch + left;
		const u64 occupied = selected.occupied_bytes();
		const auto access = write_mask == 0xff ? vm::page_writable : vm::page_readable | vm::page_writable;
		ensure(top + selected.rows <= full.rows && left + selected.row_bytes <= full.row_bytes &&
			start == slice.address && occupied <= UINT32_MAX && occupied <= (1ull << 32) - start &&
			vm::check_addr(slice.address, static_cast<u8>(access), ::narrow<u32>(occupied)));
		auto* dest = vm::get_super_ptr<std::byte>(slice.address);
		const auto mask = static_cast<std::byte>(write_mask);
		for (u32 y = 0; y < selected.rows; ++y)
		{
			const u64 src = (slice.packed_start + u64(y) * full.row_bytes) / 4;
			for (u32 x = 0; x < selected.row_bytes / 4; ++x)
			{
				auto& byte = dest[u64(y) * selected.pitch + u64(x) * 4 + 3];
				byte = write_mask == 0xff ? stencil[src + x] : (byte & ~mask) | (stencil[src + x] & mask);
			}
		}
		return selected.packed_bytes() / 4;
	}

	inline u64 commit_guest_z24s8_grid(u32 address, std::span<const std::byte> bytes, u32 pitch,
		u32 rows, guest_z24s8_writes writes)
	{
		if (writes.depth && writes.stencil_mask == 0xff)
			return commit_guest_grid(address, bytes, pitch, rows);

		ensure(rows && !bytes.empty() && bytes.size() % (u64(rows) * 4) == 0);
		const rsx::surface_row_span layout{pitch, ::narrow<u32>(bytes.size() / rows), rows};
		const u64 occupied = layout.occupied_bytes();
		ensure(occupied && occupied <= UINT32_MAX && occupied <= (1ull << 32) - address);
		const auto access = writes.stencil_mask && writes.stencil_mask != 0xff
			? vm::page_readable | vm::page_writable : vm::page_writable;
		ensure(vm::check_addr(address, static_cast<u8>(access), ::narrow<u32>(occupied)));

		auto* destination = vm::get_super_ptr<std::byte>(address);
		const auto mask = static_cast<std::byte>(writes.stencil_mask);
		layout.for_each_texel_run(0, occupied, [&](u64 pitched, u64 packed, u64 length)
		{
			for (u64 byte = 0; byte < length; byte += 4)
			{
				auto* dst = destination + pitched + byte;
				const auto* src = bytes.data() + packed + byte;
				if (writes.depth)
					std::memcpy(dst, src, 3);
				if (writes.stencil_mask == 0xff)
					dst[3] = src[3];
				else if (writes.stencil_mask)
					dst[3] = (dst[3] & ~mask) | (src[3] & mask);
			}
		});
		return bytes.size() / 4 * ((writes.depth ? 3 : 0) + (writes.stencil_mask ? 1 : 0));
	}

	// The other plane is already authoritative on the GPU. Import only
	// the selected bytes from the validated, unscaled Z24 guest grid.
	inline decoded_guest_grid decode_native_z24_plane(ID3D12Resource* image, u32 address, u32 pitch,
		rsx::surface_depth_format2 format, bool stencil_only)
	{
		const auto desc = image->GetDesc();
		const auto extent = guest_size(image);
		ensure(desc.SampleDesc.Count == 1 && desc.Width == extent.width && desc.Height == extent.height &&
			rsx::is_depth_stencil_format(format));
		const rsx::surface_row_span layout{pitch, u32(extent.width) * 4, extent.height};
		const u64 bytes = layout.occupied_bytes();
		if (!bytes || bytes > UINT32_MAX || bytes > (1ull << 32) - address ||
			!vm::check_addr(address, vm::page_readable, ::narrow<u32>(bytes)))
			throw std::runtime_error("Invalid or unmapped RSX guest surface before planar D3D12 restore");
		const auto* source = vm::get_super_ptr<std::byte>(address);
		const bool floating = format == rsx::surface_depth_format2::z24s8_float;
		decoded_guest_grid grid;
		auto& plane = stencil_only ? grid.stencil : grid.pixels;
		const u32 out_word = stencil_only ? 1 : 4;
		plane.resize(u64(extent.width) * extent.height * out_word);
		for (u32 y = 0; y < extent.height; ++y)
		{
			const auto* row = source + u64(y) * pitch;
			auto* dest = plane.data() + u64(y) * extent.width * out_word;
			if (stencil_only)
				for (u32 x = 0; x < extent.width; ++x)
					dest[x] = row[x * 4 + 3];
			else
				for (u32 x = 0; x < extent.width; ++x)
				{
					const auto* texel = row + x * 4;
					const u32 z24 = (std::to_integer<u32>(texel[0]) << 16) |
						(std::to_integer<u32>(texel[1]) << 8) | std::to_integer<u32>(texel[2]);
					const u32 native = floating ? z24 << 7 : z24;
					std::memcpy(dest + x * 4, &native, 4);
				}
		}
		return grid;
	}

	// The caller must make guest memory authoritative before decoding. Do
	// not detach a watch or bypass a dirty GPU owner merely to get bytes.
	inline void decode_packed_guest_color(std::span<std::byte> guest, rsx::surface_color_format color_format)
	{
		const usz component = guest_color_component_bytes(color_format);
		ensure(component && guest.size() % component == 0);
		for (usz i = 0; i < guest.size(); i += component)
			std::reverse(guest.begin() + i, guest.begin() + i + component);
	}

	inline decoded_guest_grid decode_guest_grid(ID3D12Resource* image, u32 address, u32 pitch,
		rsx::surface_color_format color_format, rsx::surface_depth_format2 depth_format, bool is_depth,
		guest_color_overlay overlay = {}, std::span<const guest_color_overlay> ordered_overlays = {},
		u8 raw_depth_word = 0)
	{
		const auto desc = image->GetDesc();
		const u32 sx = desc.SampleDesc.Count > 1 ? 2 : 1;
		const u32 sy = desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1;
		const auto extent = guest_size(image);
		ensure(!raw_depth_word || (is_depth && desc.SampleDesc.Count == 1 && desc.Width == extent.width &&
			desc.Height == extent.height && ((raw_depth_word == 4 && depth_format == rsx::surface_depth_format2::z24s8_uint) ||
				(raw_depth_word == 2 && depth_format == rsx::surface_depth_format2::z16_uint))));
		const usz width = usz(extent.width) * sx, rows = usz(extent.height) * sy;
		const usz pixel_size = is_depth
			? (depth_format == rsx::surface_depth_format2::z16_uint || depth_format == rsx::surface_depth_format2::z16_float ? 2 : 4)
			: rsx::get_format_block_size_in_bytes(color_format);
		const u64 row_bytes = u64(width) * pixel_size;
		if (!width || rows > 0xffffffffu || row_bytes > 0xffffffffu)
			throw std::runtime_error("Invalid RSX guest geometry before D3D12 restore");
		const rsx::surface_row_span layout{pitch, ::narrow<u32>(row_bytes), ::narrow<u32>(rows)};
		const u64 span = layout.occupied_bytes();
		if (!span || span > 0xffffffffu ||
			span > (1ull << 32) - address || !vm::check_addr(address, vm::page_readable, ::narrow<u32>(span)))
			throw std::runtime_error("Invalid or unmapped RSX guest surface before D3D12 restore");
		std::vector<std::byte> guest(layout.packed_bytes());
		const auto* source = vm::get_super_ptr<std::byte>(address);
		// The GPU supplies the rectangle. Restore guest bytes before
		// and after it on the same row, without reading its stale bytes.
		ensure(!overlay || (!is_depth && sx == 1 && sy == 1 &&
			u64(overlay.x) + overlay.width <= width && u64(overlay.y) + overlay.height <= rows));
		ensure(ordered_overlays.empty() || (!overlay && !is_depth && sx == 1 && sy == 1));
		// Multiple overlays must be disjoint and ordered by X. The
		// single-overlay path also serves the partial source writeback.
		for (const auto& part : ordered_overlays)
			ensure(part && u64(part.x) + part.width <= width && u64(part.y) + part.height <= rows);
		for_each_guest_run_outside(layout, overlay, pixel_size, [&](u64 pitched, u64 packed, u64 length)
		{
			const auto row = pitched / pitch;
			u64 cursor = 0;
			for (const auto& part : ordered_overlays)
			{
				if (row < part.y || row - part.y >= part.height)
					continue;
				const u64 first = u64(part.x) * pixel_size;
				ensure(cursor <= first);
				if (cursor < first)
					std::memcpy(guest.data() + packed + cursor, source + pitched + cursor, first - cursor);
				cursor = (u64(part.x) + part.width) * pixel_size;
			}
			if (cursor < length)
				std::memcpy(guest.data() + packed + cursor, source + pitched + cursor, length - cursor);
		});

		std::vector<std::byte> pixels, stencil;
		if (!is_depth)
		{
			decode_packed_guest_color(guest, color_format);
			pixels = std::move(guest);
		}
		else
		{
			pixels.resize(width * rows * (raw_depth_word ? raw_depth_word : 4));
			if (pixel_size == 4) stencil.resize(width * rows);
			for (usz i = 0; i < width * rows; ++i)
			{
				u32 value = (u32(std::to_integer<u8>(guest[i * pixel_size])) << 8) | std::to_integer<u8>(guest[i * pixel_size + 1]);
				float depth;
				if (pixel_size == 4)
				{
					value = (value << 8) | std::to_integer<u8>(guest[i * 4 + 2]);
					stencil[i] = guest[i * 4 + 3];
					if (raw_depth_word == 4)
					{
						std::memcpy(pixels.data() + i * 4, &value, 4);
						continue;
					}
					if (depth_format == rsx::surface_depth_format2::z24s8_float)
					{ const u32 bits = value << 7; std::memcpy(&depth, &bits, 4); }
					else depth = float(double(value) / 16777215.);
				}
				else if (raw_depth_word == 2)
				{
					const u16 word = static_cast<u16>(value);
					std::memcpy(pixels.data() + i * 2, &word, 2);
					continue;
				}
				else if (depth_format == rsx::surface_depth_format2::z16_float)
					depth = rsx::get_depth_clear_value(depth_format, value);
				else depth = float(value) / 65535.f;
				std::memcpy(pixels.data() + i * 4, &depth, 4);
			}
		}
		if (extent.width != desc.Width || extent.height != desc.Height)
		{
			pixels = resize_guest_grid(pixels, extent.width, extent.height, UINT(desc.Width), desc.Height,
				is_depth ? 4 : UINT(pixel_size), desc.SampleDesc.Count);
			if (!stencil.empty())
				stencil = resize_guest_grid(stencil, extent.width, extent.height, UINT(desc.Width), desc.Height,
					1, desc.SampleDesc.Count);
		}
		return {std::move(pixels), std::move(stencil)};
	}
}
