#pragma once
#include <string>
#include <string_view>

namespace d3d12
{
// D3D12 uploads the current draw's constants directly into vc (no indirection).
inline constexpr std::string_view vertex_constant_fetch = R"(
#define _fetch_constant(x) vc[x]
// The shared vertex decompiler applies the RSX 512-entry address wrap before
// calling this helper. Match the GLSL prologue's zero for entries 468..511;
// never expose transform_branch_bits or constant-buffer padding as a float4.
float4 _fetch_indexed_constant(int index)
{
    return index >= 0 && index < 468 ? _fetch_constant(index) : float4(0.,0.,0.,0.);
}
)";
// Shader Model 5 fma is double-only; RSX operands are single precision.
inline constexpr std::string_view float_multiply_add = "#define fma mad\n";
// Match the shared RSX helper's clamp expression for scalar/vector operands.
inline constexpr std::string_view rsx_saturate = "#define _saturate(x) clamp((x), 0.0f, 1.0f)\n";
inline constexpr std::string_view fragment_discard = "void _kill() { discard; }\n";
// RSX conditional moves select bits; lerp contaminates the chosen value with
// NaN/Inf from the rejected operand (including precision_clamp's NaN repair).
inline constexpr std::string_view conditional_select = R"(
float _select(float a, float b, bool c) { return c ? b : a; }
float2 _select(float2 a, float2 b, bool2 c) { return float2(c.x?b.x:a.x,c.y?b.y:a.y); }
float3 _select(float3 a, float3 b, bool3 c) { return float3(c.x?b.x:a.x,c.y?b.y:a.y,c.z?b.z:a.z); }
float4 _select(float4 a, float4 b, bool4 c) { return float4(c.x?b.x:a.x,c.y?b.y:a.y,c.z?b.z:a.z,c.w?b.w:a.w); }
)";

// Shared GLSL decompilers emit scalar zero/one constructors. HLSL requires
// explicit vector components. Only literal splats are expanded: expressions
// may already be vectors and must retain their original evaluation semantics.
inline std::string expand_literal_splats(std::string source)
{
	for (const std::string_view type : {"float", "int", "uint", "bool"})
	{
		for (unsigned width = 2; width <= 4; ++width)
		{
			for (const std::string_view value : {"0", "0.", "0.0", "0.0f", "1", "1.", "1.0", "1.0f", "false", "true"})
			{
				const std::string prefix = std::string(type) + std::to_string(width);
				const std::string original = prefix + "(" + std::string(value) + ")";
				std::string replacement = prefix + "(";
				for (unsigned component = 0; component < width; ++component)
				{
					if (component) replacement += ", ";
					replacement += value;
				}
				replacement += ")";
				size_t position = 0;
				while ((position = source.find(original, position)) != std::string::npos)
				{
					const char previous = position ? source[position - 1] : '\0';
					const bool identifier = (previous >= 'a' && previous <= 'z') ||
						(previous >= 'A' && previous <= 'Z') || (previous >= '0' && previous <= '9') || previous == '_';
					if (!identifier)
					{
						source.replace(position, original.size(), replacement);
						position += replacement.size();
					}
					else position += original.size();
				}
			}
		}
	}
	return source;
}

// GLSL also broadcasts nonliteral scalar expressions (packing instructions
// return a scalar). HLSL's explicit vector cast broadcasts scalars and keeps
// vector expressions intact, evaluating the argument exactly once. Leave
// multiargument constructors unchanged, including their nested commas.
inline std::string cast_single_argument_vectors(std::string source)
{
	for (const std::string_view type : {"float", "int", "uint", "bool"})
	for (unsigned width = 2; width <= 4; ++width)
	{
		const std::string name = std::string(type) + std::to_string(width);
		const std::string token = name + "(";
		size_t before = source.size();
		while (before)
		{
			const size_t pos = source.rfind(token, before - 1);
			if (pos == std::string::npos) break;
			before = pos;
			const char prev = pos ? source[pos - 1] : '\0';
			if ((prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z') ||
				(prev >= '0' && prev <= '9') || prev == '_') continue;
			size_t end = pos + token.size();
			unsigned depth = 1;
			bool comma = false;
			for (; end < source.size(); ++end)
			{
				const char c = source[end];
				if (c == '(') ++depth;
				else if (c == ')' && !--depth) break;
				else if (c == ',' && depth == 1) comma = true;
			}
			if (depth || comma || end == pos + token.size()) continue;
			source.insert(end, ")");
			source.replace(pos, token.size(), "((" + name + ")(");
		}
	}
	return source;
}
}
