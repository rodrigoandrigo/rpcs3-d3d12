#pragma once
#include <d3dcompiler.h>
#include "D3D12RuntimeStatus.h"
#include <wrl/client.h>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace d3d12
{
// Compile-only workers: no renderer/device/cache references cross this boundary.
// Limits cover retained sources and completed results, not FXC's internal memory.
class compile_pool
{
public:
    struct limits { size_t jobs = 192, input_bytes = 16u*1024*1024, output_bytes = 32u*1024*1024; };
private:
    struct state
    {
        std::mutex mutex, accounting_mutex;
        std::condition_variable work;
        bool stopping = false;
        size_t jobs = 0, input = 0, output = 0;
    };
    struct output_lease
    {
        std::shared_ptr<state> owner;size_t bytes;
        ~output_lease() { std::lock_guard lock(owner->accounting_mutex);owner->output -= bytes; }
    };
public:
    struct result
    {
        HRESULT hr = E_UNEXPECTED;
        Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
        std::shared_ptr<output_lease> accounting;
    };
private:
    struct job
    {
        std::shared_ptr<state> owner;
        std::string source, entry, profile, name;
        UINT flags1 = 0, flags2 = 0;
        size_t input = 0;
        bool finished = false;
        std::shared_ptr<result> completion = std::make_shared<result>();
        std::promise<std::shared_ptr<result>> promise;
        std::shared_future<std::shared_ptr<result>> future = promise.get_future().share();
        ~job()
        {
            if (!owner) return;
            std::lock_guard lock(owner->accounting_mutex);
            owner->input -= input;--owner->jobs;
        }
    };
public:
    class ticket
    {
        friend class compile_pool;
        std::shared_ptr<job> pending;
        explicit ticket(std::shared_ptr<job> value) : pending(std::move(value)) {}
    public:
        ticket() = default;
        explicit operator bool() const { return bool(pending); }
        std::shared_ptr<result> get() const { return pending->future.get(); }
        void reset() { pending.reset(); }
    };
    using compiler = decltype(&D3DCompile);
private:
    std::shared_ptr<state> shared = std::make_shared<state>();
    limits caps;
    compiler compile;
    std::deque<std::shared_ptr<job>> queue;
    std::vector<std::weak_ptr<job>> live;
    std::vector<std::thread> threads;

    void run()
    {
        for (;;)
        {
            std::shared_ptr<job> current;
            {
                std::unique_lock lock(shared->mutex);
                shared->work.wait(lock, [&] { return shared->stopping || !queue.empty(); });
                if (shared->stopping && queue.empty()) return;
                current = std::move(queue.front());queue.pop_front();
            }
            auto value = current->completion;
            try
            {
                runtime::operation compiling(runtime::stage::fxc);
                value->hr = compile(current->source.data(), current->source.size(), current->name.empty() ? nullptr : current->name.c_str(),
                    nullptr, nullptr, current->entry.c_str(), current->profile.c_str(),
                    current->flags1, current->flags2, value->code.GetAddressOf(), value->errors.GetAddressOf());
                if (SUCCEEDED(value->hr) && !value->code) value->hr = E_FAIL;
                const size_t code_bytes = value->code ? value->code->GetBufferSize() : 0;
                const size_t error_bytes = value->errors ? value->errors->GetBufferSize() : 0;
                std::lock_guard lock(shared->accounting_mutex);
                const size_t available = caps.output_bytes - shared->output;
                if (code_bytes > available || error_bytes > available - code_bytes)
                {
                    value->code.Reset();value->errors.Reset();value->hr = E_OUTOFMEMORY;
                }
                else if (code_bytes || error_bytes)
                {
                    const size_t bytes = code_bytes + error_bytes;
                    // Build the lease before committing the accounting update.
                    auto lease = std::make_shared<output_lease>();lease->owner = shared;lease->bytes = bytes;
                    value->accounting = std::move(lease);shared->output += bytes;
                }
            }
            catch (...) { value->code.Reset();value->errors.Reset();value->hr = E_OUTOFMEMORY; }
            {
                std::lock_guard lock(shared->mutex);
                std::lock_guard accounting_lock(shared->accounting_mutex);
                shared->input -= current->input;current->input = 0;
                std::string{}.swap(current->source);current->finished = true;
            }
            current->promise.set_value(std::move(value));
        }
    }
public:
    static unsigned default_threads()
    {
        const unsigned count = std::thread::hardware_concurrency();
        return (std::min)(8u, count > 1 ? count - 1 : 1u);
    }
    explicit compile_pool(compiler fn, limits capacity, unsigned workers = default_threads()) : caps(capacity), compile(fn)
    {
        if (!fn || !workers || !caps.jobs) throw std::invalid_argument("Invalid compile pool configuration");
        try { for (unsigned i = 0; i < workers; ++i) threads.emplace_back([this] { run(); }); }
        catch (...) { shutdown();throw; }
    }
    ~compile_pool() { shutdown(); }
    compile_pool(const compile_pool&) = delete;
    compile_pool& operator=(const compile_pool&) = delete;

    ticket submit(const std::string& source, const char* entry, const char* profile, UINT flags1, UINT flags2 = 0, const char* source_name = nullptr)
    {
        if (source.empty() || !entry || !profile || source.size() > caps.input_bytes) return {};
        size_t input_bytes = source.size();
        for (const char* text : {entry, profile, source_name ? source_name : ""})
        {
            const size_t bytes = std::strlen(text);
            if (bytes > caps.input_bytes - input_bytes) return {};
            input_bytes += bytes;
        }
        std::unique_lock lock(shared->mutex);
        if (shared->stopping) return {};
        // Compare full source/metadata: no hash collision can merge programs.
        for (auto it = live.begin(); it != live.end();)
        {
            if (auto existing = it->lock())
            {
                if (!existing->finished && existing->source == source && existing->entry == entry &&
                    existing->profile == profile && existing->name == (source_name ? source_name : "") && existing->flags1 == flags1 && existing->flags2 == flags2)
                    return ticket(std::move(existing));
                ++it;
            }
            else it = live.erase(it);
        }
        std::lock_guard accounting_lock(shared->accounting_mutex);
        if (shared->jobs >= caps.jobs || input_bytes > caps.input_bytes - shared->input) return {};
        auto next = std::make_shared<job>();
        next->source = source;next->entry = entry;next->profile = profile;next->name = source_name ? source_name : "";
        next->flags1 = flags1;next->flags2 = flags2;
        // A job is charged only after both containers have accepted it.
        live.emplace_back(next);
        queue.push_back(next);
        next->owner = shared;next->input = input_bytes;
        ++shared->jobs;shared->input += input_bytes;
        lock.unlock();shared->work.notify_one();return ticket(std::move(next));
    }
    struct usage { size_t jobs, input_bytes, output_bytes; };
    usage current_usage() const
    {
        std::lock_guard lock(shared->accounting_mutex);
        return {shared->jobs, shared->input, shared->output};
    }
    void shutdown() noexcept
    {
        std::deque<std::shared_ptr<job>> cancelled;
        {
            std::lock_guard lock(shared->mutex);
            shared->stopping = true;cancelled.swap(queue);
        }
        // Pending consumers receive cancellation, never a broken promise.
        for (auto& pending : cancelled)
        {
            auto value = pending->completion;value->hr = E_ABORT;
            pending->promise.set_value(std::move(value));
        }
        cancelled.clear();shared->work.notify_all();
        for (auto& worker : threads) if (worker.joinable()) worker.join();
        threads.clear();
    }
};
}
