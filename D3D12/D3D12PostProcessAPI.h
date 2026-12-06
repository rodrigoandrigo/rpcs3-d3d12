#pragma once
#include <stdint.h>
// Optional embedding control, applied atomically at the next flip.
// Width/height both zero keep guest display dimensions. Default flags are zero.
#define RPCS3_D3D12_POST_FXAA 1u
#define RPCS3_D3D12_POST_AREA_BICUBIC 2u
#define RPCS3_D3D12_POST_SMAA 4u
#if defined(_WIN32) && defined(RPCS3_D3D12_POSTPROCESS_IMPLEMENTATION)
#define RPCS3_D3D12_POST_API __declspec(dllexport)
#else
#define RPCS3_D3D12_POST_API
#endif
#ifdef __cplusplus
extern "C" {
#endif
RPCS3_D3D12_POST_API int32_t rpcs3_core_set_d3d12_postprocess(uint32_t flags, uint32_t width, uint32_t height);
RPCS3_D3D12_POST_API int32_t rpcs3_core_set_d3d12_sharpening(float strength);
#define RPCS3_D3D12_COLOR_SRGB 0u
#define RPCS3_D3D12_COLOR_SCRGB 1u
#define RPCS3_D3D12_COLOR_HDR10 2u
#define RPCS3_D3D12_TRANSFER_SRGB 0u
#define RPCS3_D3D12_TRANSFER_LINEAR 1u
// HDR opt-in: host owns swapchain format/color-space setup and SDR fallback.
RPCS3_D3D12_POST_API int32_t rpcs3_core_set_d3d12_hdr(uint32_t output_space,uint32_t source_transfer,float white_nits);
typedef struct rpcs3_d3d12_frame_info {
    uint32_t size, color_space, dxgi_format, width, height;
    float white_nits;
    uint64_t serial;
} rpcs3_d3d12_frame_info;
// Set info.size=sizeof(info). Returns an owning ID3D12Resource reference in
// *resource plus matching metadata atomically; host must Release after its fence.
// S_FALSE means no frame. The legacy acquisition API remains unchanged.
RPCS3_D3D12_POST_API int32_t rpcs3_core_acquire_d3d12_frame_ex(void** resource,rpcs3_d3d12_frame_info* info);
#ifdef __cplusplus
}
#endif
