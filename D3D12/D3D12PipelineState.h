#pragma once

#include "D3D12Utils.h"
#include "../Program/ProgramStateCache.h"
#include "D3D12VertexProgramDecompiler.h"
#include "D3D12FragmentProgramDecompiler.h"
#include "D3D12ShaderSplat.h"
#include "D3D12PipelineLibrary.h"
#include "D3D12ShaderRecovery.h"
#include "D3D12CompilePool.h"
#include "D3D12DepthBias.h"
#include "Utilities/File.h"
#include "Emu/system_config.h"


#include "D3D12PipelineProperties.h"
#include "D3D12PipelineVariantTrace.h"

/** Storage for a shader
*   Embeds the D3DBlob
*/
struct Shader
{
public:
	enum class SHADER_TYPE
	{
		SHADER_TYPE_VERTEX,
		SHADER_TYPE_FRAGMENT
	};

	Shader() = default;
	~Shader() = default;
	Shader(const Shader &) = delete;

	u32 id = 0;
	mutable ComPtr<ID3DBlob> bytecode;
	mutable bool loaded_from_disk = false;
	mutable d3d12::compile_pool::ticket pending_compile;
	UINT compile_flags = 0;
	SHADER_TYPE shader_type = SHADER_TYPE::SHADER_TYPE_VERTEX;
	// For debugging
	std::string content;
	size_t vertex_shader_input_count = 0;
	std::vector<u32> constant_offsets;
	std::vector<u16> vertex_constant_ids;
	bool vertex_constants_indexed = false;
	size_t m_textureCount = 0;

	/**
	* Decompile a fragment shader located in the PS3's Memory.  This function operates synchronously.
	* @param prog RSXShaderProgram specifying the location and size of the shader in memory
	*/
	//	void Decompile(RSXFragmentProgram& prog)

	/** Compile the decompiled fragment shader into a format we can use with OpenGL. */
	void Compile(const std::string &code, enum SHADER_TYPE st);
	HRESULT RecoverCachedBytecode() const;
	void FinishCompile() const;
};

static
bool has_attribute(size_t attribute, const std::vector<D3D12_INPUT_ELEMENT_DESC> &desc)
{
	for (const auto &attribute_desc : desc)
	{
		if (attribute_desc.SemanticIndex == attribute)
			return true;
	}
	return false;
}

struct D3D12Traits
{
	struct pipeline_deleter
	{
		void operator()(ID3D12PipelineState* value) const noexcept { if (value) value->Release(); }
	};
	using vertex_program_type = Shader;
	using fragment_program_type  = Shader;
	using pipeline_type = ID3D12PipelineState;
	using pipeline_storage_type = std::unique_ptr<pipeline_type, pipeline_deleter>;
	using pipeline_properties  = D3D12PipelineProperties;

	static
	void recompile_fragment_program(const RSXFragmentProgram &RSXFP, fragment_program_type& fragmentProgramData, size_t ID)
	{
		u32 size;
		D3D12FragmentDecompiler FS(RSXFP, size);
		const std::string shader = d3d12::cast_single_argument_vectors(d3d12::expand_literal_splats(FS.Decompile()));
		fragmentProgramData.Compile(shader, Shader::SHADER_TYPE::SHADER_TYPE_FRAGMENT);
		// The current decompiler records literal locations in properties, not
		// as legacy fc<offset> uniforms. Preserve its packed-array order for
		// program_state_cache::fill_fragment_constants_buffer().
		fragmentProgramData.constant_offsets.assign(FS.properties.constant_offsets.begin(), FS.properties.constant_offsets.end());
		fragmentProgramData.m_textureCount = 0;
		for (const ParamType& PT : FS.m_parr.params[PF_PARAM_UNIFORM])
		{
			for (const ParamItem PI : PT.items)
			{
				if (PT.type == "sampler1D" || PT.type == "sampler2D" || PT.type == "samplerCube" || PT.type == "sampler3D")
				{
					size_t texture_unit = atoi(PI.name.c_str() + 3);
					fragmentProgramData.m_textureCount = std::max(texture_unit + 1, fragmentProgramData.m_textureCount);
					continue;
				}
			}
		}
		if (g_cfg.video.log_programs)
			fs::file(fs::get_cache_dir() + "shaderlog/FragmentProgram" + std::to_string(ID) + ".hlsl", fs::rewrite).write(shader);
		fragmentProgramData.id = (u32)ID;
	}

	static
	void recompile_vertex_program(const RSXVertexProgram &RSXVP, vertex_program_type& vertexProgramData, size_t ID)
	{
		D3D12VertexProgramDecompiler VS(RSXVP);
		std::string shaderCode = d3d12::cast_single_argument_vectors(d3d12::expand_literal_splats(VS.Decompile()));
		vertexProgramData.Compile(shaderCode, Shader::SHADER_TYPE::SHADER_TYPE_VERTEX);
		vertexProgramData.vertex_constant_ids.assign(VS.m_constant_ids.begin(), VS.m_constant_ids.end());
		vertexProgramData.vertex_constants_indexed = VS.properties.has_indexed_constants;
		vertexProgramData.vertex_shader_input_count = 1; // Unified raw RSX stream.
		if (g_cfg.video.log_programs)
			fs::file(fs::get_cache_dir() + "shaderlog/VertexProgram" + std::to_string(ID) + ".hlsl", fs::rewrite).write(shaderCode);
		vertexProgramData.id = (u32)ID;
	}

	static
	void validate_pipeline_properties(const vertex_program_type&, const fragment_program_type&, pipeline_properties&)
	{
	}

	static D3D12_GRAPHICS_PIPELINE_STATE_DESC describe_pipeline(const vertex_program_type& vertexProgramData,
        const fragment_program_type& fragmentProgramData,const pipeline_properties& pipelineProperties,
        ID3D12RootSignature* root_signatures)
    {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC graphicPipelineStateDesc = {};

		vertexProgramData.FinishCompile();
		fragmentProgramData.FinishCompile();

		if (vertexProgramData.bytecode == nullptr)
			fmt::throw_exception("Vertex program compilation failure");
		graphicPipelineStateDesc.VS.BytecodeLength = vertexProgramData.bytecode->GetBufferSize();
		graphicPipelineStateDesc.VS.pShaderBytecode = vertexProgramData.bytecode->GetBufferPointer();

		if (fragmentProgramData.bytecode == nullptr)
			fmt::throw_exception("Fragment program compilation failure");
		graphicPipelineStateDesc.PS.BytecodeLength = fragmentProgramData.bytecode->GetBufferSize();
		graphicPipelineStateDesc.PS.pShaderBytecode = fragmentProgramData.bytecode->GetBufferPointer();

		graphicPipelineStateDesc.pRootSignature = root_signatures;

		graphicPipelineStateDesc.BlendState = pipelineProperties.Blend;
		graphicPipelineStateDesc.DepthStencilState = pipelineProperties.DepthStencil;
		graphicPipelineStateDesc.RasterizerState = pipelineProperties.Rasterization;
		graphicPipelineStateDesc.PrimitiveTopologyType = pipelineProperties.Topology;

		graphicPipelineStateDesc.NumRenderTargets = pipelineProperties.numMRT;
		for (unsigned i = 0; i < pipelineProperties.numMRT; i++)
			graphicPipelineStateDesc.RTVFormats[i] = pipelineProperties.RenderTargetsFormat;
		graphicPipelineStateDesc.DSVFormat = pipelineProperties.DepthStencilFormat;

		graphicPipelineStateDesc.SampleDesc.Count = pipelineProperties.SampleCount;
		graphicPipelineStateDesc.SampleMask = pipelineProperties.SampleMask;
		graphicPipelineStateDesc.NodeMask = 1;

		graphicPipelineStateDesc.IBStripCutValue = pipelineProperties.CutValue;

        d3d12::canonicalize_inactive_pipeline_state(graphicPipelineStateDesc.BlendState,
            graphicPipelineStateDesc.DepthStencilState,graphicPipelineStateDesc.NumRenderTargets);
        return graphicPipelineStateDesc;
    }

	static
	pipeline_type* build_pipeline(
		const vertex_program_type &vertexProgramData, const fragment_program_type &fragmentProgramData, const pipeline_properties &pipelineProperties,
		bool /*compile_async*/, const std::function<pipeline_type*(pipeline_storage_type&)>& callback,
		ID3D12Device *device, ID3D12RootSignature* root_signatures)
	{
		auto graphicPipelineStateDesc = describe_pipeline(vertexProgramData,fragmentProgramData,pipelineProperties,root_signatures);

		const auto pipeline_start=std::chrono::steady_clock::now();
		ComPtr<ID3D12PipelineState> pso;
		CHECK_HRESULT(d3d12::create_with_shader_recovery(device, graphicPipelineStateDesc, pso,
			vertexProgramData.loaded_from_disk, fragmentProgramData.loaded_from_disk,
			[&](const auto& desc, auto& output) { return d3d12::pso::create_cached(device, &desc, output); },
			[&](bool vertex, D3D12_SHADER_BYTECODE& code) {
				const auto& program = vertex ? vertexProgramData : fragmentProgramData;
				const HRESULT hr = program.RecoverCachedBytecode();
				if (SUCCEEDED(hr)) code = {program.bytecode->GetBufferPointer(), program.bytecode->GetBufferSize()};
				return hr;
			}));

		d3d12::trace_pipeline_variant(pipelineProperties,graphicPipelineStateDesc,
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-pipeline_start).count());
		std::wstring name = L"PSO_" + std::to_wstring(vertexProgramData.id) + L"_" + std::to_wstring(fragmentProgramData.id);
		pso->SetName(name.c_str());
		pipeline_storage_type storage(pso.Detach());
		return callback(storage);
	}
};

class PipelineStateObjectCache : public program_state_cache<D3D12Traits>
{
};
