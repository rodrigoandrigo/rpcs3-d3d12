#ifdef _MSC_VER
#include "stdafx.h"
#include "stdafx_d3d12.h"
#include "D3D12ShaderCache.h"
#include "Emu/system_config.h"
#include "Utilities/File.h"
#include <util/logs.hpp>
#include <d3dcompiler.h>
#include <windows.h>
#include <thread>
#include <mutex>
#include <atomic>
#include <vector>

extern pD3DCompile wrapD3DCompile;

namespace d3d12
{
	u64 fnv64(const void* data, usz size, u64 seed)
	{
		const auto* p = static_cast<const u8*>(data);
		while (size--)
		{
			seed ^= *p++;
			seed *= 0x100000001b3ull; // FNV-1a 64-bit prime
		}
		return seed;
	}

	namespace shader_cache
	{
		namespace
		{
			// Bump when the key composition or file layout changes, so caches from
			// an older schema are ignored instead of silently reused.
			constexpr u64 s_cache_schema = 0x52504353ull; // "RPCS"
			constexpr usz s_max_cached_blob = 64u * 1024 * 1024;

			struct warm_state_t
			{
				std::mutex mutex;
				std::vector<std::thread> threads;
				std::vector<std::string> names;
				std::atomic<u64> next;
                std::atomic<u32> completed{0};
				std::atomic<bool> stopping;
				bool started = false;
			};

			warm_state_t& warm_state()
			{
				static warm_state_t s;
				return s;
			}

			const std::string& dir_locked()
			{
				static std::string root;
				if (root.empty())
				{
					root = fs::get_cache_dir() + "d3d12/";
					if (!fs::is_dir(root) && !fs::create_path(root))
					{
						// Unwritable cache root: compiles always miss with a warning.
						rsx_log.warning("D3D12 shader cache directory could not be created (error '%s')", fs::g_tls_error);
						root = fs::get_cache_dir();
						return root;
					}
					fs::create_path(root + "fxc/");
				}
				return root;
			}

			std::string blob_path(const std::string& dir, const std::string& profile, u64 key)
			{
				// The ps3recomp backend hashed names this way; the profile is a
				// fixed set ("vs_5_0", "ps_5_0"), so a bare profile in the name
				// keeps the layout flat and greppable.
				return dir + "fxc/" + profile + "_" + fmt::format("%016llx", key) + ".dxbc";
			}

			decltype(&D3DCreateBlob) get_d3d_create_blob()
			{
				// The experimental renderer already links the SDK's d3dcompiler
				// (see stdafx_d3d12.h and wrapD3DCompile), so the blob factory
				// comes from the same import.
				return D3DCreateBlob;
			}

			ComPtr<ID3DBlob> blob_from_bytes(const void* data, usz size)
			{
				if (auto create = get_d3d_create_blob())
				{
					ComPtr<ID3DBlob> blob;
					if (SUCCEEDED(create(size, blob.GetAddressOf())))
					{
						std::memcpy(blob->GetBufferPointer(), data, size);
						return blob;
					}
				}
				return {};
			}

			// One bookmark worker: read the next listed file whole, then the next
			// one, until stopped or the list ends.
			void warm_files_loop(const std::string& directory)
			{
				SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
				for (;;)
				{
					if (warm_state().stopping)
						return;
					const auto i = warm_state().next.fetch_add(1);
					if (static_cast<usz>(i) >= warm_state().names.size())
						return;
					fs::file f{directory + "fxc/" + warm_state().names[static_cast<usz>(i)], fs::read};
					if (!f) { ++warm_state().completed; continue; }
					u8 buf[64 * 1024]; // the programs are a few KB each
					while (f.read(buf, sizeof(buf)) == sizeof(buf))
						;
                    ++warm_state().completed;
				}
			}
		}

		const std::string& cache_dir()
		{
			return dir_locked();
		}

		HRESULT compile_cached(const void* src, usz src_size, const char* source_name,
			D3D_SHADER_MACRO* defines, ID3DInclude* include, const char* entry,
			const char* profile, UINT flags1, UINT flags2, ID3DBlob** out,
			ID3DBlob** errors, bool* loaded_from_disk, bool force_recompile, bool defer_on_miss, ID3DBlob* supplied_bytecode)
		{
			if (loaded_from_disk) *loaded_from_disk = false;
			if (out) *out = nullptr;
			if (errors) *errors = nullptr;
			if (!out || !src || !src_size || !profile || !entry) return E_INVALIDARG;

			// Key: schema, entry point, profile, compile flags, defines, and source
			// bytes. Each macro's name and definition participate when a caller
			// passes defines (none currently does).
			u64 key = fnv64(&s_cache_schema, sizeof(s_cache_schema));
			key = fnv64(entry, std::strlen(entry), key);
			key = fnv64(profile, std::strlen(profile), key);
			key = fnv64(&flags1, sizeof(flags1), key);
			key = fnv64(&flags2, sizeof(flags2), key);
			for (const D3D_SHADER_MACRO* m = defines; m && m->Name; ++m)
			{
				key = fnv64(m->Name, std::strlen(m->Name), key);
				key = fnv64(m->Definition ? m->Definition : "", m->Definition ? std::strlen(m->Definition) : 0, key);
			}
			key = fnv64(src, src_size, key);

			const std::string& dir = dir_locked();
			const std::string path = blob_path(dir, profile, key);

			// Cache hit: a cached file is used only if it parses as a whole DXBC
			// container, like the backend's shader_cache_load: the header's
			// total-size field (offset 24) must match the file length.
			if (force_recompile) fs::remove_file(path);
			if (!force_recompile && !supplied_bytecode)
			{
				fs::file cached{path, fs::read};
				if (cached)
				{
					const usz size = cached.size();
					if (size > 32 && size <= s_max_cached_blob)
					{
						std::vector<u8> data(size);
						if (cached.read(data.data(), size) == size && std::memcmp(data.data(), "DXBC", 4) == 0)
						{
							const u32 container = static_cast<u32>(data[24]) | (static_cast<u32>(data[25]) << 8) |
								(static_cast<u32>(data[26]) << 16) | (static_cast<u32>(data[27]) << 24);
							if (container == size)
							{
								ComPtr<ID3DBlob> blob;
								if (blob = blob_from_bytes(data.data(), size); blob)
								{
									*out = blob.Detach();
									if (loaded_from_disk) *loaded_from_disk = true;
                                    ++runtime::shader_hits;
									return S_OK;
								}
							}
						}
					}
				}

			} // Close cached file before replacing it (Windows file sharing).

			// Owner-side cache probing/finalization keeps filesystem work out of workers.
			if (defer_on_miss && !supplied_bytecode) {++runtime::shader_misses;return E_PENDING;}
			HRESULT hr = S_OK;
			if (supplied_bytecode) { supplied_bytecode->AddRef(); *out = supplied_bytecode; }
			else {runtime::operation compiling(runtime::stage::fxc);hr = wrapD3DCompile(src, src_size, source_name, defines, include, entry, profile, flags1, flags2, out, errors);}
			if (SUCCEEDED(hr) && !*out) hr = E_FAIL;
			if (SUCCEEDED(hr) && *out)
			{
				const void* bytes = (*out)->GetBufferPointer();
				const usz n = (*out)->GetBufferSize();

				// Through a temporary name + rename, like the ps3recomp backend: a
				// crash or a second process never leaves a half-written file under
				// the real name.
				const std::string temp = path + fmt::format(".%016llx.%u.%u.tmp", key, static_cast<unsigned>(GetCurrentProcessId()), static_cast<unsigned>(GetCurrentThreadId()));
				if (fs::file f{temp, fs::rewrite})
				{
					if (f.write(bytes, n) == n)
					{
						f.close();
						if (!fs::rename(temp, path, true))
							fs::remove_file(temp);
					}
					else
					{
						f.close();
						fs::remove_file(temp);
					}
				}

				if (g_cfg.video.log_programs)
				{
					// Differential debugging aid, like the backend's
					// PS3_SHADER_CACHE_HLSL: source beside each compiled program.
					fs::file f{path + ".hlsl", fs::rewrite};
					if (f) f.write(src, src_size);
				}
			}
			else if (FAILED(hr))
			{
				// A failed compile must not look like a successful cached one later.
				fs::remove_file(path);
			}
			return hr;
		}

		void warm_readahead()
		{
			auto& w = warm_state();
			{
				std::lock_guard lock(w.mutex);
				if (w.started)
					return;
				w.started = true;
			}

			warm_state().stopping.store(false);

			// A previous session in this process may have left names behind.
			w.names.clear();

			// Read-ahead happens in the directory the first compile creates, so
			// list directly: an empty or missing cache is a zero-cost no-op.
			const std::string& dir = dir_locked();
			WIN32_FIND_DATAA fd;
			HANDLE h = FindFirstFileA((dir + "fxc/*.dxbc").c_str(), &fd);
			if (h == INVALID_HANDLE_VALUE)
				return;

			usz cap = 0;
			do
			{
				if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || std::strlen(fd.cFileName) >= 96)
					continue;
				if (w.names.size() == cap)
				{
					cap = cap ? cap * 2 : 4096;
					w.names.reserve(cap);
				}
				w.names.push_back(fd.cFileName);
			} while (FindNextFileA(h, &fd));
			FindClose(h);

			if (w.names.empty())
				return;

			w.next = 0;
            w.completed = 0;
			// The backend's PS3_SHADER_CACHE_WARM default: 4 background readers.
			for (int i = 0; i < 4; i++)
				w.threads.emplace_back([&dir] { warm_files_loop(dir); });
			rsx_log.notice("D3D12 shader cache read-ahead: %llu files on 4 threads", static_cast<u64>(w.names.size()));
		}

        std::pair<u32,u32> warm_progress()
        { auto& w=warm_state();return {static_cast<u32>(w.names.size()),w.completed.load()}; }

		void shutdown() noexcept
		{
			shutdown_compiler();
			auto& w = warm_state();
			std::vector<std::thread> threads;
			{
				std::lock_guard lock(w.mutex);
				w.stopping = true;
				threads.swap(w.threads);
				w.started = false;
			}
			for (auto& t : threads)
			{
				if (t.joinable())
					t.join();
			}
		}
	}
}
#endif
