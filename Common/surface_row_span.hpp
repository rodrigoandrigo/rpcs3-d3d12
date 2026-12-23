#pragma once

#include <util/types.hpp>
#include <algorithm>
#include <array>
#include <span>

namespace rsx
{
	// One exact shared rectangle in the two byte grids. Nonrectangular
	// intersections need a run list, not the bounding box of these fields.
	struct surface_row_overlap
	{
		u32 first_x = 0, first_y = 0, second_x = 0, second_y = 0;
		u32 width = 0, height = 0;
		explicit constexpr operator bool() const { return width && height; }
	};

	struct surface_grid_rect
	{
		u32 x, y, width, height;
	};

	// Geometry only. Callers establish ownership and compatibility of
	// overlapping texels before using the union as a coverage proof.
	inline bool surface_grid_fully_covered(u32 width, u32 height, std::span<const surface_grid_rect> regions)
	{
		constexpr usz limit = 64;
		if (!width || !height || regions.empty() || regions.size() > limit)
			return false;

		std::array<surface_grid_rect, limit> sorted{};
		std::array<u32, limit * 2 + 2> edges{};
		edges[0] = 0;
		edges[1] = height;
		usz count = 2;
		for (usz i = 0; i < regions.size(); ++i)
		{
			const auto& rect = regions[i];
			if (!rect.width || !rect.height || u64(rect.x) + rect.width > width ||
				u64(rect.y) + rect.height > height)
				return false;
			sorted[i] = rect;
			edges[count++] = rect.y;
			edges[count++] = rect.y + rect.height;
		}
		std::sort(sorted.begin(), sorted.begin() + regions.size(), [](const auto& a, const auto& b)
		{
			return a.x < b.x;
		});
		std::sort(edges.begin(), edges.begin() + count);
		for (usz i = 1; i < count; ++i)
		{
			const u32 top = edges[i - 1], bottom = edges[i];
			if (top == bottom)
				continue;
			u32 end = 0;
			for (usz j = 0; j < regions.size(); ++j)
			{
				const auto& rect = sorted[j];
				if (rect.y > top || rect.y + rect.height < bottom)
					continue;
				if (rect.x > end)
					break; // subsequent active intervals start no earlier
				end = std::max(end, rect.x + rect.width);
				if (end == width)
					break;
			}
			if (end != width)
				return false;
		}
		return true;
	}

	// Bit authority repeats in guest byte order independently on each row.
	struct surface_byte_authority
	{
		std::array<u8, 16> bits{};
		u8 word = 0;

		constexpr bool valid() const { return word && word <= bits.size() && !(word & (word - 1)); }
		explicit constexpr operator bool() const
		{
			return valid() && std::any_of(bits.begin(), bits.begin() + word, [](u8 b) { return b != 0; });
		}
		constexpr bool full() const
		{
			return valid() && std::all_of(bits.begin(), bits.begin() + word, [](u8 b) { return b == 0xff; });
		}
		constexpr u8 at(u32 offset) const { return bits[offset & (word - 1)]; }
	};

	struct surface_bit_disagreement
	{
		u64 address = 0;
		u8 mask = 0, first = 0, second = 0;
		explicit constexpr operator bool() const { return mask != 0; }
	};

	// The DMA interval is in guest pitched bytes. Only actual texels
	// are transferred; padding belongs to guest memory and is left alone.
	struct surface_row_span
	{
		u32 pitch;
		u32 row_bytes;
		u32 rows;

		constexpr bool valid() const { return rows && row_bytes && row_bytes <= pitch; }
		constexpr u64 occupied_bytes() const { return valid() ? u64(rows - 1) * pitch + row_bytes : 0; }
		constexpr u64 packed_bytes() const { return u64(rows) * row_bytes; }

		// Enumerate exact guest-byte intersections in address order. The
		// visitor may stop early; neither pitch padding nor a bounding box
		// is reported as a transferable run.
		template <typename Visit>
		constexpr bool visit_overlap(u32 base, surface_row_span other, u32 other_base, Visit&& visit) const
		{
			if (!valid() || !other.valid() ||
				u64(base) + occupied_bytes() <= other_base || u64(other_base) + other.occupied_bytes() <= base)
				return true;

			u64 a = 0, b = 0;
			while (a < rows && b < other.rows)
			{
				const u64 a_start = u64(base) + a * pitch;
				const u64 b_start = u64(other_base) + b * other.pitch;
				const u64 a_end = a_start + row_bytes;
				const u64 b_end = b_start + other.row_bytes;
				if (a_end <= b_start)
				{
					a += 1 + (b_start - a_end) / pitch;
					continue;
				}
				if (b_end <= a_start)
				{
					b += 1 + (a_start - b_end) / other.pitch;
					continue;
				}
				const u64 begin = std::max(a_start, b_start);
				const u64 end = std::min(a_end, b_end);
				if (!visit(surface_row_overlap{static_cast<u32>(begin - a_start), static_cast<u32>(a),
						static_cast<u32>(begin - b_start), static_cast<u32>(b), static_cast<u32>(end - begin), 1}))
					return false;

				// One row can intersect multiple rows of the other grid.
				a += a_end <= b_end;
				b += b_end <= a_end;
			}
			return true;
		}

		// Find the first unequal shared bit in two validated row grids.
		// Value accessors are called only where both masks grant authority;
		// this also permits compact payloads such as stencil-only planes.
		template <typename MaskA, typename MaskB, typename ValueA, typename ValueB>
		constexpr surface_bit_disagreement find_masked_disagreement(u32 base, surface_row_span other, u32 other_base,
			MaskA&& mask_a, MaskB&& mask_b, ValueA&& value_a, ValueB&& value_b) const
		{
			surface_bit_disagreement result{};
			visit_overlap(base, other, other_base, [&](surface_row_overlap run)
			{
				for (u32 i = 0; i < run.width; ++i)
				{
					const u32 xa = run.first_x + i, xb = run.second_x + i;
					const u8 shared = mask_a(run.first_y, xa) & mask_b(run.second_y, xb);
					if (!shared)
						continue;
					const u8 va = value_a(run.first_y, xa), vb = value_b(run.second_y, xb);
					if ((va ^ vb) & shared)
					{
						result = {u64(base) + u64(run.first_y) * pitch + xa, shared, va, vb};
						return false;
					}
				}
				return true;
			});
			return result;
		}

		// Coalesce only if the complete intersection forms the same
		// rectangle in both grids.
		constexpr surface_row_overlap rectangular_overlap(u32 base, surface_row_span other, u32 other_base) const
		{
			surface_row_overlap result;
			const bool complete = visit_overlap(base, other, other_base, [&](surface_row_overlap part)
			{
				if (!result)
					result = part;
				else if (part.first_x != result.first_x || part.second_x != result.second_x ||
					part.width != result.width || part.first_y != u64(result.first_y) + result.height ||
					part.second_y != u64(result.second_y) + result.height)
					return false;
				else
					++result.height;
				return true;
			});
			return complete ? result : surface_row_overlap{};
		}

		// Every requested row must fit wholly into one aligned owner
		// row. Pitches need not match: a raw view can skip owner rows.
		// Never stitch a requested row across adjacent owner rows.
		constexpr bool covers_rows(u32 base, surface_row_span requested, u32 requested_base, u32 alignment) const
		{
			if (!valid() || !requested.valid() || !alignment || requested.row_bytes % alignment)
				return false;
			u32 covered = 0;
			const bool complete = requested.visit_overlap(requested_base, *this, base, [&](surface_row_overlap run)
			{
				if (run.first_x != 0 || run.width != requested.row_bytes || run.second_x % alignment)
					return false;
				++covered;
				return true;
			});
			return complete && covered == requested.rows;
		}

		// Unknown layouts remain the caller's responsibility.
		constexpr bool intersects(u32 base, surface_row_span other, u32 other_base) const
		{
			return !visit_overlap(base, other, other_base, [](surface_row_overlap) { return false; });
		}

		// Byte masks repeat every four bytes from each grid's row
		// origin. Compare the actual row runs so different pitches and
		// byte phases cannot turn disjoint channel names into a collision.
		constexpr bool conflicts_masked_bytes4(u32 base, u8 mask,
			surface_row_span other, u32 other_base, u8 other_mask) const
		{
			return conflicts_masked_bytes(base, mask, 4, other, other_base, other_mask, 4);
		}

		// Different native texel sizes also repeat from their own row origin.
		// With power-of-two sizes, the larger size is their common period.
		constexpr bool conflicts_masked_bytes(u32 base, u32 mask, u32 word_size,
			surface_row_span other, u32 other_base, u32 other_mask, u32 other_word_size) const
		{
			const auto valid_word = [](u32 word, u32 lanes, u32 row)
			{
				return word && word <= 16 && !(word & (word - 1)) &&
					!(lanes >> word) && !(row % word);
			};
			if (!valid() || !other.valid() || !valid_word(word_size, mask, row_bytes) ||
				!valid_word(other_word_size, other_mask, other.row_bytes))
				return true; // unknown geometry is not proof of disjointness
			return !visit_overlap(base, other, other_base, [&](surface_row_overlap run)
			{
				const u32 period = std::max(word_size, other_word_size);
				for (u32 i = 0; i < std::min(run.width, period); ++i)
					if ((mask & (1u << ((run.first_x + i) & (word_size - 1)))) &&
						(other_mask & (1u << ((run.second_x + i) & (other_word_size - 1)))))
						return false;
				return true;
			});
		}

		// Compare only shared written bits in each actual guest row run.
		// For power-of-two patterns the larger word is the common period.
		constexpr bool conflicts_masked_bits(u32 base, const surface_byte_authority& mask,
			surface_row_span other, u32 other_base, const surface_byte_authority& other_mask) const
		{
			if (!valid() || !other.valid() || !mask.valid() || !other_mask.valid() ||
				row_bytes % mask.word || other.row_bytes % other_mask.word)
				return true;
			return !visit_overlap(base, other, other_base, [&](surface_row_overlap run)
			{
				const u32 period = std::max(mask.word, other_mask.word);
				for (u32 i = 0; i < std::min(run.width, period); ++i)
					if (mask.at(run.first_x + i) & other_mask.at(run.second_x + i))
						return false;
				return true;
			});
		}

		template <typename Copy>
		void for_each_texel_run(u64 offset, u64 length, Copy&& copy) const
		{
			const u64 occupied = occupied_bytes();
			if (!length || offset >= occupied)
				return;
			const u64 end = offset + std::min(length, occupied - offset);
			for (u64 row = offset / pitch; row <= (end - 1) / pitch; ++row)
			{
				const u64 row_start = row * pitch;
				const u64 first = std::max(row_start, offset);
				const u64 last = std::min(row_start + row_bytes, end);
				if (first < last)
					copy(first, row * row_bytes + first - row_start, last - first);
			}
		}
	};
}
