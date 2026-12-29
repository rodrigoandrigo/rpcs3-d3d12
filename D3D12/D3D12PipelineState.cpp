#ifdef _MSC_VER
#include "stdafx.h"
#include "stdafx_d3d12.h"
#include "D3D12PipelineState.h"
// Fragment literal uploads follow the current decompiler's offset table.
#include "D3D12GSRender.h"
#include "D3D12Formats.h"
#include "D3D12BlendConstants.h"
#include "D3D12ShaderCache.h"
#include "D3D12RuntimeStatus.h"
#include "D3D12MRT.h"
#include "Emu/RSX/Overlays/overlay_compile_notification.h"
#include "Utilities/File.h"
#include "../rsx_methods.h"
#include "../Utils/rsx_utils.h"
#include "../Common/TextureUtils.h"

#define TO_STRING(x) #x

extern pD3DCompile wrapD3DCompile;


void Shader::Compile(const std::string &code, SHADER_TYPE st)
{
	content = code;
	if (g_cfg.video.debug_output)
	{
		static u32 serial = 0;
		if (serial < 64) fs::write_file(fs::get_cache_dir() + fmt::format("d3d12-shader-%u.hlsl", serial++), fs::rewrite, code);
	}
	shader_type = st;
	bytecode.Reset();
	pending_compile.reset();
	loaded_from_disk = false;
	compile_flags = g_cfg.video.debug_output ? D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION : 0;
	if (st != SHADER_TYPE::SHADER_TYPE_VERTEX && st != SHADER_TYPE::SHADER_TYPE_FRAGMENT)
		fmt::throw_exception("Invalid D3D12 shader stage");
	const bool vertex = st == SHADER_TYPE::SHADER_TYPE_VERTEX;
	const char* profile = vertex ? "vs_5_0" : "ps_5_0";
	ComPtr<ID3DBlob> errors;
	const HRESULT hr = d3d12::shader_cache::compile_cached(code.data(), code.size(),
		vertex ? "VertexProgram.hlsl" : "FragmentProgram.hlsl", nullptr, nullptr,
		"main", profile, compile_flags, 0, bytecode.GetAddressOf(), errors.GetAddressOf(),
		&loaded_from_disk, false, true);
	if (hr == E_PENDING)
	{
        if (auto* owner=rsx::get_current_renderer(); owner && g_cfg.misc.show_shader_compilation_hint && owner->overlay_manager())
            rsx::overlays::show_shader_compile_notification();
		pending_compile = d3d12::shader_cache::compiler().submit(code, "main", profile, compile_flags, 0,
			vertex ? "VertexProgram.hlsl" : "FragmentProgram.hlsl");
		if (!pending_compile)
		{
			// Saturation is backpressure, never a missing draw or a fallback shader.
			CHECK_HRESULT(d3d12::shader_cache::compile_cached(code.data(), code.size(),
				vertex ? "VertexProgram.hlsl" : "FragmentProgram.hlsl", nullptr, nullptr,
				"main", profile, compile_flags, 0, bytecode.GetAddressOf(), errors.GetAddressOf(), &loaded_from_disk));
		}
		return;
	}
	CHECK_HRESULT(hr);
}

void Shader::FinishCompile() const
{
	if (!pending_compile) return;
	auto completed = pending_compile.get();
	pending_compile.reset();
	if (FAILED(completed->hr))
	{
		fs::write_file(fs::get_cache_dir() + (shader_type == SHADER_TYPE::SHADER_TYPE_VERTEX ?
			"d3d12-failed-vertex.hlsl" : "d3d12-failed-fragment.hlsl"), fs::rewrite, content);
		rsx_log.error("D3D12 FXC worker failed: %s", completed->errors ?
			static_cast<const char*>(completed->errors->GetBufferPointer()) : "No compiler diagnostics");
		CHECK_HRESULT(completed->hr);
	}
	const bool vertex = shader_type == SHADER_TYPE::SHADER_TYPE_VERTEX;
	ComPtr<ID3DBlob> errors;
	CHECK_HRESULT(d3d12::shader_cache::compile_cached(content.data(), content.size(),
		vertex ? "VertexProgram.hlsl" : "FragmentProgram.hlsl", nullptr, nullptr,
		"main", vertex ? "vs_5_0" : "ps_5_0", compile_flags, 0,
		bytecode.ReleaseAndGetAddressOf(), errors.GetAddressOf(), &loaded_from_disk,
		false, false, completed->code.Get()));
}

HRESULT Shader::RecoverCachedBytecode() const
{
	ComPtr<ID3DBlob> replacement, errors;
	const bool vertex = shader_type == SHADER_TYPE::SHADER_TYPE_VERTEX;
	const HRESULT hr = d3d12::shader_cache::compile_cached(content.data(), content.size(),
		vertex ? "VertexProgram.hlsl" : "FragmentProgram.hlsl", nullptr, nullptr,
		"main", vertex ? "vs_5_0" : "ps_5_0", compile_flags, 0,
		replacement.GetAddressOf(), errors.GetAddressOf(), nullptr, true);
	if (FAILED(hr) || !replacement)
	{
		rsx_log.error("D3D12 shader cache recovery failed: %s", errors ?
			static_cast<const char*>(errors->GetBufferPointer()) : "No compiler diagnostics");
		return FAILED(hr) ? hr : E_FAIL;
	}
	bytecode = std::move(replacement);
	loaded_from_disk = false;
	return S_OK;
}

bool D3D12GSRender::resolve_sampler_state(rsx::flags32_t& invalidated_programs)
{
	++d3d12::runtime::sampler_resolves;
	struct descriptor final : rsx::sampled_image_descriptor_base
	{
		u32 remap = 0;
		u64 surface_shape = 0;
		u32 encoded_component_map() const override { return remap; }
	};
	auto& samplers = m_fs_sampler_descriptors;
	for (u32 index = 0; index < samplers.size(); ++index)
	{
		if (!(m_ctx->program.fp_metadata.referenced_textures_mask & (1u << index))) continue;
		const auto& texture = m_ctx->register_state->fragment_textures[index];
		// Surface aliases can appear, disappear or change guest shape without a
		// texture-register write. Keep this cheap lookup even for clean units;
		// actual resource uploads/feedback remain owned by upload_texture_bank.
		auto* target = static_cast<ID3D12Resource*>(nullptr);
		u64 surface_shape = 0;
		if (texture.enabled() && texture.width() && texture.height() &&
			texture.get_extended_texture_dimension() == rsx::texture_dimension_extended::texture_dimension_2d)
		{
			const auto address = rsx::get_address(m_ctx, texture.offset(), texture.location());
			target = surface_cache().get_texture_from_render_target_if_applicable(address);
			if (!target) target = surface_cache().get_texture_from_depth_stencil_if_applicable(address);
			if (target)
			{
				const auto guest = d3d12::guest_size(target);
				surface_shape = u64(guest.width) | (u64(guest.height) << 24) |
					(u64(target->GetDesc().SampleDesc.Count) << 48);
			}
		}
		if (samplers[index] && !(m_ctx->textures.fragment_textures_dirty & (1u << index)) &&
			static_cast<const descriptor&>(*samplers[index]).surface_shape == surface_shape)
		{
			++d3d12::runtime::sampler_state_reuses;
			continue;
		}
		++d3d12::runtime::sampler_state_updates;
		m_cpu_texture_bindings[index].sampler_registers_dirty = true;
		invalidated_programs |= rsx::fragment_program_state_dirty;
		auto image = std::make_unique<descriptor>();
		image->surface_shape = surface_shape;
		image->texcoord_xform = {};
		if (texture.enabled() && texture.width() && texture.height())
		{
			image->image_type = texture.get_extended_texture_dimension();
			image->format_class = rsx::classify_format(texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN));
			image->format_ex = texture.format_ex();
			image->ref_address = rsx::get_address(m_ctx, texture.offset(), texture.location());
			image->remap = texture.remap();
			float physical[3] = {float(texture.width()), float(texture.height()), float(std::max<u16>(1, texture.depth()))};

			if (target)
			{
				const auto description = target->GetDesc();
				// Normalized coordinates span the same guest image at every
				// internal scale; using allocation pixels here crops multipass draws.
				const auto guest=d3d12::guest_size(target);
				physical[0] = float(guest.width);
				physical[1] = float(guest.height);
				if (description.SampleDesc.Count > 1)
				{
					physical[0] *= 2;
					physical[1] *= description.SampleDesc.Count / 2;
				}
			}
			const bool unnormalized = (texture.format() & CELL_GCM_TEXTURE_UN) != 0;
			const float logical[3] = {float(texture.width()), float(texture.height()), float(std::max<u16>(1, texture.depth()))};
			for (u32 axis = 0; axis < 3; ++axis)
				image->texcoord_xform.scale[axis] = (unnormalized ? 1.f : logical[axis]) / physical[axis];
		}
		samplers[index] = std::move(image);
	}

	auto& vertex_samplers = m_vs_sampler_descriptors;
	for (u32 index = 0; index < vertex_samplers.size(); ++index)
	{
		if (!(m_ctx->program.vp_metadata.referenced_textures_mask & (1u << index))) continue;
		if (vertex_samplers[index] && !(m_ctx->textures.vertex_textures_dirty & (1u << index)))
		{
			++d3d12::runtime::sampler_state_reuses;
			continue;
		}
		++d3d12::runtime::sampler_state_updates;
		m_cpu_texture_bindings[16 + index].sampler_registers_dirty = true;
		invalidated_programs |= rsx::vertex_program_state_dirty;
		auto image = std::make_unique<descriptor>();
		image->texcoord_xform = {};
		const auto& texture = m_ctx->register_state->vertex_textures[index];
		if (texture.enabled())
		{
			image->image_type = texture.get_extended_texture_dimension();
			image->format_class = rsx::classify_format(texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN));
			image->format_ex = texture.format();
			image->ref_address = rsx::get_address(m_ctx, texture.offset(), texture.location());
			image->remap = texture.remap();
		}
		vertex_samplers[index] = std::move(image);
	}


	// Preserve the core's ucode/control-state dirty bits. Only the stage whose
	// texture environment changed needs additional program-state decoding.
	if (invalidated_programs & rsx::fragment_program_state_dirty) ++d3d12::runtime::fragment_sampler_invalidations;
	if (invalidated_programs & rsx::vertex_program_state_dirty) ++d3d12::runtime::vertex_sampler_invalidations;
	return true;
}

void D3D12GSRender::load_program()
{



	if (!m_ctx->program.fragment_program.valid)
		return;

	D3D12PipelineProperties prop = {};
	prop.Topology = get_primitive_topology_type(m_ctx->register_state->current_draw_clause.primitive);

	// Every slot needs valid enum defaults when independent blending is enabled.
	const D3D12_RENDER_TARGET_BLEND_DESC default_blend = {
		FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
		D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
		D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
	for (auto& target : prop.Blend.RenderTarget) target = default_blend;
	const unsigned blend_enables = m_ctx->register_state->blend_enabled_mask();

	if (blend_enables && !m_ctx->register_state->logic_op_enabled())
	{
		//We can use the d3d blend factor as long as !(rgb_factor == alpha && a_factor == color)
		rsx::blend_factor sfactor_rgb = m_ctx->register_state->blend_func_sfactor_rgb();
		rsx::blend_factor dfactor_rgb = m_ctx->register_state->blend_func_dfactor_rgb();
		rsx::blend_factor sfactor_a = m_ctx->register_state->blend_func_sfactor_a();
		rsx::blend_factor dfactor_a = m_ctx->register_state->blend_func_dfactor_a();

		D3D12_BLEND d3d_sfactor_rgb = get_blend_factor(sfactor_rgb);
		D3D12_BLEND d3d_dfactor_rgb = get_blend_factor(dfactor_rgb);;
		D3D12_BLEND d3d_sfactor_alpha = get_blend_factor_alpha(sfactor_a);
		D3D12_BLEND d3d_dfactor_alpha = get_blend_factor_alpha(dfactor_a);
		
        const auto kind=[](rsx::blend_factor factor)
        {
            using K=d3d12::blend_constant;
            switch(factor)
            {
            case rsx::blend_factor::constant_color:return K::color;
            case rsx::blend_factor::one_minus_constant_color:return K::inverse_color;
            case rsx::blend_factor::constant_alpha:return K::alpha;
            case rsx::blend_factor::one_minus_constant_alpha:return K::inverse_alpha;
            default:return K::none;
            }
        };
        const auto blend=d3d12::plan_blend_constants(d3d_sfactor_rgb,d3d_dfactor_rgb,
            kind(sfactor_rgb),kind(dfactor_rgb),m_ctx->draw_state.blend.constant_color,m_alpha_blend_factor_supported);
        d3d_sfactor_rgb=blend.source;
        d3d_dfactor_rgb=blend.destination;
        if(!blend.exact)
        {
            // Older devices cannot represent two different nontrivial RGB and
            // alpha constants at once. Keep the legacy approximation explicit;
            // never emit optional ALPHA_FACTOR enums without feature support.
            if(!m_mixed_blend_warning_reported)
            {
                rsx_log.error("D3D12: device lacks constant-alpha blend support; mixed constants require an approximation (color=%f,%f,%f alpha=%f)",
                    blend.value[0],blend.value[1],blend.value[2],blend.value[3]);
                m_mixed_blend_warning_reported=true;
            }
            const auto approximate=[](D3D12_BLEND factor)
            {
                if(factor==D3D12_BLEND_BLEND_FACTOR)return D3D12_BLEND_ONE;
                if(factor==D3D12_BLEND_INV_BLEND_FACTOR)return D3D12_BLEND_ZERO;
                return factor;
            };
            d3d_sfactor_rgb=approximate(d3d_sfactor_rgb);
            d3d_dfactor_rgb=approximate(d3d_dfactor_rgb);
            d3d_sfactor_alpha=approximate(d3d_sfactor_alpha);
            d3d_dfactor_alpha=approximate(d3d_dfactor_alpha);
        }
        m_current_blend_factor=blend.value;
        get_current_resource_storage().command_list->OMSetBlendFactor(blend.value.data());

		for (auto& target : prop.Blend.RenderTarget)
		{
			target.BlendOp = get_blend_op(m_ctx->register_state->blend_equation_rgb());
			target.BlendOpAlpha = get_blend_op(m_ctx->register_state->blend_equation_a());
			target.SrcBlend = d3d_sfactor_rgb;
			target.DestBlend = d3d_dfactor_rgb;
			target.SrcBlendAlpha = d3d_sfactor_alpha;
			target.DestBlendAlpha = d3d_dfactor_alpha;
		}
	}

	prop.DepthStencilFormat = get_depth_stencil_surface_format(m_ctx->register_state->surface_depth_fmt());
	prop.RenderTargetsFormat = get_color_surface_format(m_ctx->register_state->surface_color());

	switch (m_ctx->register_state->surface_color_target())
	{
	case rsx::surface_target::surface_a:
	case rsx::surface_target::surface_b:
		prop.numMRT = 1;
		break;
	case rsx::surface_target::surfaces_a_b:
		prop.numMRT = 2;
		break;
	case rsx::surface_target::surfaces_a_b_c:
		prop.numMRT = 3;
		break;
	case rsx::surface_target::surfaces_a_b_c_d:
		prop.numMRT = 4;
		break;
	default:
		break;
	}
	if (m_ctx->register_state->depth_test_enabled())
	{
		prop.DepthStencil.DepthEnable = TRUE;
		prop.DepthStencil.DepthFunc = get_compare_func(m_ctx->register_state->depth_func());
	}
	else
		prop.DepthStencil.DepthEnable = FALSE;

	prop.DepthStencil.DepthWriteMask = m_ctx->register_state->depth_write_enabled() ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;

	if (m_ctx->register_state->stencil_test_enabled())
	{
		prop.DepthStencil.StencilEnable = TRUE;
		prop.DepthStencil.StencilReadMask = m_ctx->register_state->stencil_func_mask();
		prop.DepthStencil.StencilWriteMask = m_ctx->register_state->stencil_mask();
		prop.DepthStencil.FrontFace.StencilPassOp = get_stencil_op(m_ctx->register_state->stencil_op_zpass());
		prop.DepthStencil.FrontFace.StencilDepthFailOp = get_stencil_op(m_ctx->register_state->stencil_op_zfail());
		prop.DepthStencil.FrontFace.StencilFailOp = get_stencil_op(m_ctx->register_state->stencil_op_fail());
		prop.DepthStencil.FrontFace.StencilFunc = get_compare_func(m_ctx->register_state->stencil_func());

		if (m_ctx->register_state->two_sided_stencil_test_enabled())
		{
			prop.DepthStencil.BackFace.StencilFailOp = get_stencil_op(m_ctx->register_state->back_stencil_op_fail());
			prop.DepthStencil.BackFace.StencilFunc = get_compare_func(m_ctx->register_state->back_stencil_func());
			prop.DepthStencil.BackFace.StencilPassOp = get_stencil_op(m_ctx->register_state->back_stencil_op_zpass());
			prop.DepthStencil.BackFace.StencilDepthFailOp = get_stencil_op(m_ctx->register_state->back_stencil_op_zfail());
		}
		else
		{
			prop.DepthStencil.BackFace.StencilPassOp = get_stencil_op(m_ctx->register_state->stencil_op_zpass());
			prop.DepthStencil.BackFace.StencilDepthFailOp = get_stencil_op(m_ctx->register_state->stencil_op_zfail());
			prop.DepthStencil.BackFace.StencilFailOp = get_stencil_op(m_ctx->register_state->stencil_op_fail());
			prop.DepthStencil.BackFace.StencilFunc = get_compare_func(m_ctx->register_state->stencil_func());
		}
	}

	// Sensible default value
	static D3D12_RASTERIZER_DESC CD3D12_RASTERIZER_DESC =
	{
		D3D12_FILL_MODE_SOLID,
		D3D12_CULL_MODE_NONE,
		FALSE,
		D3D12_DEFAULT_DEPTH_BIAS,
		D3D12_DEFAULT_DEPTH_BIAS_CLAMP,
		D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS,
		TRUE,
		FALSE,
		FALSE,
		0,
		D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF,
	};
	prop.Rasterization = CD3D12_RASTERIZER_DESC;
	prop.Rasterization.DepthClipEnable = m_ctx->register_state->depth_clip_enabled();
	prop.PolygonOffset = d3d12::polygon_offset(prop.Rasterization,
		prop.Topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE && m_ctx->register_state->poly_offset_fill_enabled(),
		m_ctx->register_state->poly_offset_scale(), m_ctx->register_state->poly_offset_bias());

	if (m_ctx->register_state->cull_face_enabled())
	{
		prop.Rasterization.CullMode = get_cull_face(m_ctx->register_state->cull_face_mode());
	}

	prop.Rasterization.FrontCounterClockwise = get_front_face_ccw(m_ctx->register_state->front_face_mode());

	// Descriptors are packed in bound-surface order; retain each guest slot's state.
	unsigned masks = 0, enables = 0, slot = 0;
	for (unsigned guest = 0; guest < 4; ++guest)
	{
		if (!surface_cache().has_native_color_slot(static_cast<u8>(guest))) continue;
		if (!surface_cache().m_bound_render_targets[guest].second)
		{
			// The dormant alias occupies a null descriptor, never a
			// blend/read or write target with guest backing.
			++slot;
			continue;
		}
		unsigned mask = 0;
		mask |= m_ctx->register_state->color_mask_r(guest) ? D3D12_COLOR_WRITE_ENABLE_RED : 0;
		mask |= m_ctx->register_state->color_mask_g(guest) ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0;
		mask |= m_ctx->register_state->color_mask_b(guest) ? D3D12_COLOR_WRITE_ENABLE_BLUE : 0;
		mask |= m_ctx->register_state->color_mask_a(guest) ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0;
		masks |= mask << (slot * 4);
		if (blend_enables & (1u << guest)) enables |= 1u << slot;
		++slot;
	}
	prop.numMRT = slot;
	rsx_d3d12_write_masks(&prop.Blend, slot, masks);
	rsx_d3d12_blend_enables(&prop.Blend, slot,
		m_ctx->register_state->logic_op_enabled() ? 0 : enables);
	if (m_ctx->register_state->logic_op_enabled())
	{
		// D3D12 forbids logic operations with IndependentBlendEnable. A shared
		// mask is representable; differing masks require a shader implementation.
		for (unsigned i = 1; i < slot; ++i)
			ensure(((masks >> (i * 4)) & 15) == (masks & 15),
				"D3D12 logic operations with independent MRT masks require shader emulation");
		prop.Blend.IndependentBlendEnable = FALSE;
		prop.Blend.RenderTarget[0].LogicOpEnable = TRUE;
		prop.Blend.RenderTarget[0].LogicOp = get_logic_op(m_ctx->register_state->logic_operation());
	}

	// Indexed restart is lowered in software; no value is a hardware cut.
	prop.CutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

	prop.numMRT = surface_cache().m_bound_render_targets_config.second;
	prop.SampleCount = rsx::d3d12_sample_count(m_ctx->register_state->surface_antialias());
	prop.SampleMask = prop.SampleCount > 1 && m_ctx->register_state->msaa_enabled()
		? m_ctx->register_state->msaa_sample_mask() : UINT_MAX;
	prop.Blend.AlphaToCoverageEnable = prop.SampleCount > 1 && m_ctx->register_state->msaa_alpha_to_coverage_enabled();
	prop.Rasterization.MultisampleEnable = prop.SampleCount > 1;
	if (!surface_cache().m_bound_depth_stencil.second)
	{
		prop.DepthStencilFormat = DXGI_FORMAT_UNKNOWN;
		prop.DepthStencil.DepthEnable = FALSE;
		prop.DepthStencil.StencilEnable = FALSE;
	}
	else if (m_ctx->register_state->surface_depth_fmt() == rsx::surface_depth_format::z16)
		prop.DepthStencil.StencilEnable = FALSE;
	if (const u64 depth_key = m_tiled_attachment_keys[1])
	{
		const auto& ds = prop.DepthStencil;
		const auto& regs = *m_ctx->register_state;
		const auto& depth_watch = m_watched_surfaces.at(depth_key);
		const auto depth = depth_watch.depth;
		const auto sample_desc = depth_watch.resource->GetDesc().SampleDesc;
		const auto samples = sample_desc.Count;
		const bool d24 = depth == rsx::surface_depth_format2::z24s8_uint;
		const auto face_matches = [](const D3D12_DEPTH_STENCILOP_DESC& face, rsx::comparison_function compare,
			rsx::stencil_op fail, rsx::stencil_op pass, rsx::stencil_op depth_fail)
		{
			return face.StencilFunc == get_compare_func(compare) &&
				face.StencilFailOp == get_stencil_op(fail) &&
				face.StencilPassOp == get_stencil_op(pass) &&
				face.StencilDepthFailOp == get_stencil_op(depth_fail);
		};
		const bool two_sided = regs.two_sided_stencil_test_enabled();
		const bool z_test = regs.depth_test_enabled();
		const bool z_write = z_test && regs.depth_write_enabled();
		const bool z_match = bool(ds.DepthEnable) == z_test &&
			ds.DepthWriteMask == (z_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO) &&
			(!z_test || ds.DepthFunc == get_compare_func(regs.depth_func()));
		const auto keeps_stencil = [](const D3D12_DEPTH_STENCILOP_DESC& face)
		{
			return face.StencilFailOp == D3D12_STENCIL_OP_KEEP &&
				face.StencilDepthFailOp == D3D12_STENCIL_OP_KEEP && face.StencilPassOp == D3D12_STENCIL_OP_KEEP;
		};
		const bool read_only_local_stencil = d24 && m_tiled_attachment_keys[0] && depth_watch.tiled->local_seed() &&
			!ds.DepthEnable && ds.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ZERO && !two_sided &&
			keeps_stencil(ds.FrontFace) && keeps_stencil(ds.BackFace);
		// The existing watch derives write authority from the verified
		// native state: Z writes and the S bit mask are independent.
		const bool planes_match = z_match && (regs.stencil_test_enabled()
			? d24 && ds.StencilEnable &&
				ds.StencilReadMask == regs.stencil_func_mask() &&
				(ds.StencilWriteMask || read_only_local_stencil) && ds.StencilWriteMask == regs.stencil_mask() &&
				face_matches(ds.FrontFace, regs.stencil_func(), regs.stencil_op_fail(),
					regs.stencil_op_zpass(), regs.stencil_op_zfail()) &&
				(two_sided ? ds.StencilReadMask == regs.back_stencil_func_mask() &&
					ds.StencilWriteMask == regs.back_stencil_mask() && regs.stencil_func_ref() == regs.back_stencil_func_ref() &&
					face_matches(ds.BackFace, regs.back_stencil_func(), regs.back_stencil_op_fail(),
						regs.back_stencil_op_zpass(), regs.back_stencil_op_zfail())
				: face_matches(ds.BackFace, regs.stencil_func(), regs.stencil_op_fail(),
					regs.stencil_op_zpass(), regs.stencil_op_zfail()))
			: z_write && !ds.StencilEnable);
		const u64 color_key = m_tiled_attachment_keys[0];
		const bool color_matches = [&]
		{
			if (!color_key)
				return prop.numMRT == 0;
			const auto& color = m_watched_surfaces.at(color_key);
			const auto color_samples = color.resource->GetDesc().SampleDesc;
			const auto& target = prop.Blend.RenderTarget[0];
			const u8 slot = surface_cache().m_bound_render_targets_config.first;
			const bool blend = (blend_enables & (1u << slot)) != 0;
			const bool blend_matches = bool(target.BlendEnable) == blend && (!blend ||
				(color.color == rsx::surface_color_format::a8r8g8b8 &&
					target.SrcBlend == get_blend_factor(regs.blend_func_sfactor_rgb()) &&
					target.DestBlend == get_blend_factor(regs.blend_func_dfactor_rgb()) &&
					target.SrcBlendAlpha == get_blend_factor_alpha(regs.blend_func_sfactor_a()) &&
					target.DestBlendAlpha == get_blend_factor_alpha(regs.blend_func_dfactor_a()) &&
					target.BlendOp == get_blend_op(regs.blend_equation_rgb()) &&
					target.BlendOpAlpha == get_blend_op(regs.blend_equation_a())));
			const bool paired_samples = color_samples.Count == samples && color_samples.Quality == sample_desc.Quality &&
				color.pattern == depth_watch.pattern && (samples == 1 ||
					color.color == rsx::surface_color_format::a8r8g8b8);
			return paired_samples && !color.is_depth && (color.color == rsx::surface_color_format::a8r8g8b8 ||
				color.color == rsx::surface_color_format::r5g6b5) &&
				prop.numMRT == 1 && prop.RenderTargetsFormat == get_color_surface_format(color.color) &&
				target.RenderTargetWriteMask && blend_matches && !target.LogicOpEnable;
		}();
		const bool stencil_only_msaa = d24 && !ds.DepthEnable &&
			ds.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ZERO && ds.StencilEnable &&
			(ds.StencilWriteMask != 0 || read_only_local_stencil);
		const bool samples_match = sample_desc.Quality == 0 && prop.SampleCount == samples && (samples == 1 ||
			((!d24 || stencil_only_msaa) && (samples == 2 || samples == 4) &&
				prop.SampleMask == regs.msaa_sample_mask() && prop.Rasterization.MultisampleEnable &&
				!prop.Blend.AlphaToCoverageEnable && depth_watch.common->depth_pattern_matches(m_active_sample_pattern)));
		if ((!d24 && depth != rsx::surface_depth_format2::z16_uint) ||
			!color_matches || !samples_match || prop.DepthStencilFormat != get_depth_stencil_surface_format(depth) ||
			!planes_match)
			fmt::throw_exception("D3D12 tiled integer depth draw has incompatible native pipeline state");
	}
	else if (m_tiled_attachment_keys[0] && (prop.SampleCount != 1 ||
		m_watched_surfaces.at(m_tiled_attachment_keys[0]).resource->GetDesc().SampleDesc.Count != 1))
	{
		const auto& color = m_watched_surfaces.at(m_tiled_attachment_keys[0]);
		const auto samples = color.resource->GetDesc().SampleDesc.Count;
		const auto& target = prop.Blend.RenderTarget[0];
		if ((samples != 2 && samples != 4) || prop.SampleCount != samples ||
			prop.SampleMask != m_ctx->register_state->msaa_sample_mask() ||
			prop.numMRT != 1 || color.color != rsx::surface_color_format::a8r8g8b8 ||
			prop.RenderTargetsFormat != get_color_surface_format(color.color) ||
			prop.DepthStencilFormat != DXGI_FORMAT_UNKNOWN || target.BlendEnable || target.LogicOpEnable ||
			!target.RenderTargetWriteMask || prop.Blend.AlphaToCoverageEnable || !prop.Rasterization.MultisampleEnable)
			fmt::throw_exception("D3D12 tiled MSAA color draw has incompatible native pipeline state");
	}
	else if (m_tiled_attachment_keys[0] && m_framebuffer_layout.color_format == rsx::surface_color_format::r5g6b5)
	{
		const auto& target = prop.Blend.RenderTarget[0];
		if (prop.numMRT != 1 || prop.SampleCount != 1 || prop.RenderTargetsFormat != DXGI_FORMAT_B5G6R5_UNORM ||
			prop.DepthStencilFormat != DXGI_FORMAT_UNKNOWN || target.BlendEnable || target.LogicOpEnable)
			fmt::throw_exception("D3D12 tiled RGB565 draw has incompatible native pipeline state");
	}
    // The common core invalidates these hints when shader inputs change.
    // Binding still occurs in emit_draw after any command-list reset.
    const auto& hint=m_ctx->program.cache_hint;
    if (std::get<0>(m_current_pso) && m_current_vertex_shader && m_current_fragment_shader &&
        hint.has_vertex_program() && hint.has_fragment_program() &&
        hint.get_vertex_program<Shader>()==m_current_vertex_shader &&
        hint.get_fragment_program<Shader>()==m_current_fragment_shader &&
        prop==m_current_pipeline_properties)
    {
        ++d3d12::pipeline_state_reuses;
        m_current_pipeline_properties=prop; // Retain current guest diagnostic state.
        return;
    }
    ++d3d12::pipeline_state_lookups;
    const auto previous_pipelines=d3d12::runtime::operations[1].started.load();
	auto [pipeline, vertex_shader, fragment_shader] = m_pso_cache.get_graphics_pipeline(&m_ctx->program.cache_hint, m_ctx->program.vertex_program, m_ctx->program.fragment_program, prop, false, false, m_device.Get(), m_shared_root_signature.Get());
    if (g_cfg.misc.show_shader_compilation_hint && m_ctx->rsxthr->overlay_manager() && d3d12::runtime::operations[1].started.load()!=previous_pipelines)
        rsx::overlays::show_shader_compile_notification();
	ensure(pipeline && vertex_shader && fragment_shader);
	m_current_pipeline_properties = prop;
	m_current_vertex_shader = vertex_shader;
	m_current_fragment_shader = fragment_shader;
	ComPtr<ID3D12PipelineState> owned_pipeline = pipeline;
	m_current_pso = std::make_tuple(std::move(owned_pipeline), vertex_shader->vertex_shader_input_count, fragment_shader->m_textureCount);
	return;
}

std::pair<std::string, std::string> D3D12GSRender::get_programs() const
{
	return std::make_pair(m_current_vertex_shader ? m_current_vertex_shader->content : std::string{}, m_current_fragment_shader ? m_current_fragment_shader->content : std::string{});
}

void D3D12GSRender::notify_tile_unbound(u32 /*tile*/, std::span<const utils::address_range32> ranges)
{
	queue_tile_texture_invalidation(ranges);
}

void D3D12GSRender::notify_tile_bound(u32 /*tile*/, std::span<const utils::address_range32> ranges)
{
	queue_tile_texture_invalidation(ranges);
}

void D3D12GSRender::queue_tile_texture_invalidation(std::span<const utils::address_range32> ranges)
{
	// Firmware captured the old/new physical ranges as part of publication.
	// Leave cache and GPU work to the renderer safe point.
	if (ranges.empty())
		return;
	std::lock_guard lock(m_surface_invalidation_mutex);
	m_tile_texture_invalidations.insert(m_tile_texture_invalidations.end(), ranges.begin(), ranges.end());
}
#endif
