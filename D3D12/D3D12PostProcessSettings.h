#pragma once
#include <d3d12.h>
#include <stdexcept>
#include <cmath>
#include <cstdint>
namespace d3d12
{
enum class output_color_space : std::uint32_t { srgb=0, scrgb=1, hdr10=2 };
enum class source_transfer : std::uint32_t { srgb=0, linear=1 };
struct postprocess_settings
{
    bool fxaa = false, high_quality_scale = false, smaa = false;
    UINT width = 0, height = 0;
    float sharpening = 0.f;
    output_color_space color_space = output_color_space::srgb;
    source_transfer transfer = source_transfer::srgb;
    float white_nits = 80.f;
    void validate() const
    {
        if (color_space!=output_color_space::srgb&&color_space!=output_color_space::scrgb&&color_space!=output_color_space::hdr10)
            throw std::invalid_argument("Unknown output color space");
        if (transfer!=source_transfer::srgb&&transfer!=source_transfer::linear) throw std::invalid_argument("Unknown source transfer");
        if (!std::isfinite(white_nits)||white_nits<=0||white_nits>10000) throw std::invalid_argument("Invalid reference white");
        if (color_space==output_color_space::srgb&&transfer!=source_transfer::srgb) throw std::invalid_argument("Linear source selection requires HDR output");
        if (transfer==source_transfer::linear&&(fxaa||smaa||high_quality_scale||sharpening>0))
            throw std::invalid_argument("Native linear HDR cannot pass through SDR-only filters");
        if (!std::isfinite(sharpening) || sharpening<0 || sharpening>1) throw std::invalid_argument("Invalid sharpening strength");
        if (fxaa && smaa) throw std::invalid_argument("Select one spatial AA mode");
        if ((width==0)!=(height==0) || width>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || height>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
            throw std::invalid_argument("Invalid D3D12 output dimensions");
    }
};
}
