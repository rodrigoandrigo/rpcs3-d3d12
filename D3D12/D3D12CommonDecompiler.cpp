#ifdef _MSC_VER
#include "stdafx.h"
#include "D3D12FragmentBuiltins.h"
#include "D3D12ShaderSplat.h"
#include "D3D12Packing.h"
#include "stdafx_d3d12.h"
#include "D3D12CommonDecompiler.h"

std::string getFloatTypeNameImp(size_t elementCount)
{
	switch (elementCount)
	{
	default:
		fmt::throw_exception("Invalid HLSL vector width %u", elementCount);
	case 1:
		return "float";
	case 2:
		return "float2";
	case 3:
		return "float3";
	case 4:
		return "float4";
	}
}

std::string getFunctionImp(FUNCTION f)
{
	switch (f)
	{
	default:
		rsx_log.error("Unsupported D3D12 program function %u", static_cast<u32>(f));
		logs::listener::sync_all();
		fmt::throw_exception("Unsupported program function %d", (u32)f);
	case FUNCTION::DP2:
		return "dot($0.xy, $1.xy).xxxx";
	case FUNCTION::DP2A:
		return "(dot($0.xy, $1.xy) + $2.x).xxxx";
	case FUNCTION::DP3:
	case FUNCTION::DP3_PRECISE:
		return "dot($0.xyz, $1.xyz).xxxx";
	case FUNCTION::DP4:
		return "dot($0, $1).xxxx";
	case FUNCTION::DPH:
		return "dot(float4($0.xyz, 1.0), $1).xxxx";
	case FUNCTION::SFL:
		return "float4(0., 0., 0., 0.)";
	case FUNCTION::STR:
		return "float4(1., 1., 1., 1.)";
	case FUNCTION::FRACT:
		return "frac($0)";
	case FUNCTION::REFL:
		return "($0 - 2.0 * (dot($0, $1)) * $1)";
	case FUNCTION::TEXTURE_SAMPLE1D:
		return "$t.Sample($tsampler, $0.x)";
	case FUNCTION::TEXTURE_SAMPLE1D_PROJ:
		return "$t.Sample($tsampler, ($0.x / $0.w))";
	case FUNCTION::TEXTURE_SAMPLE1D_BIAS:
		return "$t.SampleBias($tsampler, $0.x, $1)";
	case FUNCTION::TEXTURE_SAMPLE1D_LOD:
		return "$t.SampleLevel($tsampler, $0.x, $1)";
	case FUNCTION::TEXTURE_SAMPLE1D_GRAD:
		return "$t.SampleGrad($tsampler, $0.x, $1, $2)";
	case FUNCTION::TEXTURE_SAMPLE2D:
		return "$t.Sample($tsampler, $0.xy * $t_scale)";
	case FUNCTION::TEXTURE_SAMPLE2D_PROJ:
		return "$t.Sample($tsampler, ($0.xy / $0.w) * $t_scale)";
	case FUNCTION::TEXTURE_SAMPLE2D_BIAS:
		return "$t.SampleBias($tsampler, $0.xy * $t_scale, $1)";
	case FUNCTION::TEXTURE_SAMPLE2D_LOD:
		return "$t.SampleLevel($tsampler, $0.xy * $t_scale, $1)";
	case FUNCTION::TEXTURE_SAMPLE2D_GRAD:
		return "$t.SampleGrad($tsampler, $0.xy * $t_scale, $1.xy * $t_scale, $2.xy * $t_scale)";
	case FUNCTION::TEXTURE_SAMPLE2D_SHADOW:
		return "$t.SampleCmpLevelZero($tsampler, texture_coords($0.xy, $_i), shadow_reference($0.z, $_i))";
	case FUNCTION::TEXTURE_SAMPLE2D_SHADOW_PROJ:
		return "$t.SampleCmpLevelZero($tsampler, texture_coords(($0.xy / $0.w), $_i), shadow_reference(($0.z / $0.w), $_i))";
	case FUNCTION::TEXTURE_SAMPLE3D:
		return "$t.Sample($tsampler, $0.xyz)";
	case FUNCTION::TEXTURE_SAMPLE3D_PROJ:
		return "$t.Sample($tsampler, ($0.xyz / $0.w))";
	case FUNCTION::TEXTURE_SAMPLE3D_BIAS:
		return "$t.SampleBias($tsampler, $0.xyz, $1)";
	case FUNCTION::TEXTURE_SAMPLE3D_LOD:
		return "$t.SampleLevel($tsampler, $0.xyz, $1)";
	case FUNCTION::TEXTURE_SAMPLE3D_GRAD:
		return "$t.SampleGrad($tsampler, $0.xyz, $1, $2)";
	case FUNCTION::DFDX:
		return "ddx($0)";
	case FUNCTION::DFDY:
		return "ddy($0)";
	case FUNCTION::TEXTURE_SAMPLE2D_DEPTH_RGBA:
		return "texture2DReconstruct($t.Sample($tsampler, $0.xy * $t_scale).r, texture_parameters[$_i * 3 + 2].z)";
	}
}

std::string compareFunctionImp(COMPARE f, const std::string &Op0, const std::string &Op1)
{
	switch (f)
	{
	default:
		fmt::throw_exception("Unsupported HLSL comparison %u", static_cast<u32>(f));
	case COMPARE::SEQ:
		return "_hlsl_seq(" + Op0 + ", " + Op1 + ")";
	case COMPARE::SGE:
		return "_hlsl_sge(" + Op0 + ", " + Op1 + ")";
	case COMPARE::SGT:
		return "_hlsl_sgt(" + Op0 + ", " + Op1 + ")";
	case COMPARE::SLE:
		return "_hlsl_sle(" + Op0 + ", " + Op1 + ")";
	case COMPARE::SLT:
		return "_hlsl_slt(" + Op0 + ", " + Op1 + ")";
	case COMPARE::SNE:
		return "_hlsl_sne(" + Op0 + ", " + Op1 + ")";
	}
}

void insert_d3d12_legacy_function(std::ostream& OS, bool is_fragment_program)
{
	OS << d3d12::rsx_lighting;
	OS << "#define bvec2 bool2\n#define bvec3 bool3\n#define bvec4 bool4\n";
	OS << "#define vec2 float2\n#define vec3 float3\n#define vec4 float4\n"
		"#define mix lerp\n#define floatBitsToUint asuint\n#define uintBitsToFloat asfloat\n";
	// The shared condition/swizzle parser treats '=' as a chained assignment.
	// Keep relational operators inside HLSL helpers rather than parsed operands.
	for (const auto& [name, op] : {std::pair{"seq", "=="}, {"sge", ">="}, {"sgt", ">"},
		{"sle", "<="}, {"slt", "<"}, {"sne", "!="}})
	{
		for (u32 width = 1; width <= 4; ++width)
		{
			const std::string suffix = width == 1 ? "" : std::to_string(width);
			OS << "bool" << suffix << " _hlsl_" << name << "(float" << suffix << " a, float" << suffix
				<< " b) { return a " << op << " b; }\n";
		}
	}
	OS << d3d12::conditional_select;

	OS << "float4 lit_legacy(float4 val)";
	OS << "{\n";
	OS << "	float4 clamped_val = val;\n";
	OS << "	clamped_val.x = max(val.x, 0);\n";
	OS << "	clamped_val.y = max(val.y, 0);\n";
	OS << "	float4 result;\n";
	OS << "	result.x = 1.0;\n";
	OS << "	result.w = 1.;\n";
	OS << "	result.y = clamped_val.x;\n";
	OS << "	result.z = clamped_val.x > 0.0 ? exp(clamped_val.w * log(max(clamped_val.y, 1.E-10))) : 0.0;\n";
	OS << "	return result;\n";
	OS << "}\n\n";

	if (!is_fragment_program)
		return;

	OS << R"(
bool comparison_passes(float a, float b, uint func)
{
    switch (func)
    {
    case 0x200: return false;
    case 0x201: return a < b;
    case 0x202: return a == b;
    case 0x203: return a <= b;
    case 0x204: return a > b;
    case 0x205: return a != b;
    case 0x206: return a >= b;
    case 0x207: return true;
    default: return false;
    }
}
)";

	OS << d3d12::fragment_packing;
	OS << "float read_value(float4 src, uint remap_index)\n";
	OS << "{\n";
	OS << "	switch (remap_index)\n";
	OS << "	{\n";
	OS << "		case 0: return src.a;\n";
	OS << "		case 1: return src.r;\n";
	OS << "		case 2: return src.g;\n";
	OS << "		case 3: return src.b;\n";
	OS << "	}\n";
	OS << "}\n\n";

	OS << "float4 texture2DReconstruct(float depth_value, float remap)\n";
	OS << "{\n";
	OS << "	uint value = round(depth_value * 16777215);\n";
	OS << "	uint b = (value & 0xff);\n";
	OS << "	uint g = (value >> 8) & 0xff;\n";
	OS << "	uint r = (value >> 16) & 0xff;\n";
	OS << "	float4 result = float4(g/255., b/255., 1., r/255.);\n\n";
	OS << "	uint remap_vector = asuint(remap) & 0xFF;\n";
	OS << "	if (remap_vector == 0xE4) return result;\n\n";
	OS << "	float4 tmp;\n";
	OS << "	uint remap_a = remap_vector & 0x3;\n";
	OS << "	uint remap_r = (remap_vector >> 2) & 0x3;\n";
	OS << "	uint remap_g = (remap_vector >> 4) & 0x3;\n";
	OS << "	uint remap_b = (remap_vector >> 6) & 0x3;\n";
	OS << "	tmp.a = read_value(result, remap_a);\n";
	OS << "	tmp.r = read_value(result, remap_r);\n";
	OS << "	tmp.g = read_value(result, remap_g);\n";
	OS << "	tmp.b = read_value(result, remap_b);\n";
	OS << "	return tmp;\n";
	OS << "}\n\n";
}
#endif
