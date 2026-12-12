#pragma once
#include <d3d12.h>
namespace d3d12::diagnostics
{
// Owning reference protected against renderer teardown while the host reports a failure.
void bind_device(ID3D12Device* device);
void unbind_device(ID3D12Device* device);
HRESULT check_bound_device(const char* where);
}
