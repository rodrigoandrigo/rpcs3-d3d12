#pragma once
#include "D3D12FormatContract.h"
#include <d3d12.h>
#include <vector>
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <limits>
namespace d3d12
{
	struct texture_upload_plan
	{
		std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
		std::vector<UINT> rows;
		std::vector<UINT64> row_bytes;
		size_t bytes = 0;
	};
	inline texture_upload_plan plan_texture_upload(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, UINT count)
	{
		if (!device || !count || count > format_contract::subresource_count(device, desc))
			throw std::invalid_argument("Invalid texture upload subresource range");
		texture_upload_plan plan;
		plan.footprints.resize(count);
		plan.rows.resize(count);
		plan.row_bytes.resize(count);
		UINT64 total = 0;
		device->GetCopyableFootprints(&desc, 0, count, 0, plan.footprints.data(), plan.rows.data(), plan.row_bytes.data(), &total);
		for (UINT i = 0; i < count; ++i)
		{
			UINT64 padded_end = 0;
			if (!format_contract::checked_footprint(plan.footprints[i], plan.rows[i], plan.row_bytes[i], total, padded_end) ||
				padded_end > SIZE_MAX)
				throw std::runtime_error("Invalid texture upload footprint");
			plan.bytes = (std::max)(plan.bytes, static_cast<size_t>(padded_end));
		}
		return plan;
	}
} // namespace d3d12
