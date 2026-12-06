#pragma once
#include "D3D12FidelityFX.h"
#include <mutex>
namespace d3d12::temporal
{
struct fidelityfx_runtime_snapshot {fidelityfx_runtime runtime;std::uint64_t generation=0;};
class fidelityfx_runtime_registry
{
    std::mutex mutex_;fidelityfx_runtime_snapshot current_;
public:
    void set(fidelityfx_runtime runtime)
    {
        if(runtime.owner&&!runtime.available())throw std::invalid_argument("Incomplete FidelityFX runtime");
        if(!runtime.owner&&(runtime.create||runtime.destroy||runtime.query||runtime.dispatch))
            throw std::invalid_argument("Unowned FidelityFX callbacks");
        // Retire the former owner outside the lock: a host release callback may
        // reenter the embedding API. Snapshots/contexts pin older generations.
        {
            std::lock_guard lock(mutex_);
            if(current_.generation==UINT64_MAX)throw std::overflow_error("FidelityFX generation exhausted");
            std::swap(current_.runtime,runtime);++current_.generation;
        }
    }
    fidelityfx_runtime_snapshot snapshot(){std::lock_guard lock(mutex_);return current_;}
};
inline fidelityfx_runtime_registry& fidelityfx_registry(){static fidelityfx_runtime_registry registry;return registry;}
}
