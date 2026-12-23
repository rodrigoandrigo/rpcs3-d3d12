// Opt-in capability inspection. Queries the device; does not create sample textures.
#pragma once

#include "D3D12Formats.h"
#include "D3D12FormatContract.h"
#include "Utilities/File.h"

#include <array>
#include <cstdlib>

namespace d3d12::format_contract
{
	inline bool write_capability_report(ID3D12Device* device, const char* path, bool host_label_wait)
	{
		if (!device || !path || !*path)
			return false;

		using color = rsx::surface_color_format;
		using depth = rsx::surface_depth_format2;
		constexpr std::array colors{
			color::x1r5g5b5_z1r5g5b5, color::x1r5g5b5_o1r5g5b5, color::r5g6b5,
			color::x8r8g8b8_z8r8g8b8, color::x8r8g8b8_o8r8g8b8, color::a8r8g8b8,
			color::b8, color::g8b8, color::x8b8g8r8_z8b8g8r8, color::x8b8g8r8_o8b8g8r8,
			color::a8b8g8r8, color::w16z16y16x16, color::w32z32y32x32, color::x32
		};
		constexpr std::array depths{depth::z16_uint, depth::z16_float, depth::z24s8_uint, depth::z24s8_float};
		const auto dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		const auto flag = [](bool value) { return value ? "true" : "false"; };
		std::string json = fmt::format(
			"{\"schema\":1,\"renderer\":\"d3d12\",\"host_label_gpu_write_native\":false,"
			"\"host_label_fence_then_cpu_fallback_enabled\":%s,\"surfaces\":[", flag(host_label_wait));
		bool first = true;
		const auto surface = [&](const char* kind, u32 guest, DXGI_FORMAT resource, DXGI_FORMAT attachment,
			DXGI_FORMAT shader, view_role attachment_role, const char* packing)
		{
			if (!first)
				json += ',';
			first = false;
			const auto a = query(device, attachment), v = query(device, shader);
			const auto one = query_samples(device, attachment, 1);
			const auto two = query_samples(device, attachment, 2);
			const auto four = query_samples(device, attachment, 4);
			fmt::append(json,
				"{\"kind\":\"%s\",\"rsx_format\":%u,\"resource_dxgi\":%u,"
				"\"attachment_dxgi\":%u,\"shader_dxgi\":%u,\"attachment_native\":%s,"
				"\"shader_sample_format_bit\":%s,\"shader_load_format_bit\":%s,"
				"\"typed_uav_load_format_bit\":%s,\"typed_uav_store_format_bit\":%s,"
				"\"attachment_query_hresult\":%u,\"shader_query_hresult\":%u,"
				"\"msaa_quality_levels\":[%u,%u,%u],\"msaa_query_hresults\":[%u,%u,%u],"
				"\"guest_packing\":\"%s\",\"copy_support_needs_footprint_validation\":true}",
				kind, guest, static_cast<u32>(resource), static_cast<u32>(attachment), static_cast<u32>(shader),
				flag(native_view(a, dimension, attachment_role)), flag(native_view(v, dimension, view_role::shader_sample)),
				flag(native_view(v, dimension, view_role::shader_load)), flag(native_view(v, dimension, view_role::uav_typed_load)),
				flag(native_view(v, dimension, view_role::uav_typed_store)), static_cast<u32>(a.status), static_cast<u32>(v.status),
				one.quality_levels, two.quality_levels, four.quality_levels, static_cast<u32>(one.status),
				static_cast<u32>(two.status), static_cast<u32>(four.status), packing);
		};
		for (auto guest : colors)
		{
			const auto typed = get_color_surface_format(guest);
			surface("color", static_cast<u32>(guest), typed, typed, typed, view_role::render_target, "rsx_color");
		}
		for (auto guest : depths)
		{
			const bool packed_float = guest == depth::z16_float || guest == depth::z24s8_float;
			surface("depth", static_cast<u32>(guest), get_depth_stencil_typeless_surface_format(guest),
				get_depth_stencil_surface_clear_format(guest), get_depth_samplable_surface_format(guest),
				view_role::depth_stencil, packed_float ? "rsx_float_conversion" : "rsx_fixed_depth");
		}
		json += "]}\n";
		fs::pending_file out(path);
		return out.file && out.file.write(json.data(), json.size()) == json.size() && out.commit(false);
	}
}
