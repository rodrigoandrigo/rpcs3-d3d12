#pragma once
#ifdef RPCS3_UWP
// Shared host option for native D3D12 and Vulkan/Dozen. No backend owns it.
// Read before starting RSX; disabled by default on Xbox UWP.
inline bool g_uwp_pso_library = false;
inline bool g_uwp_single_pso_cache = true;
#endif
