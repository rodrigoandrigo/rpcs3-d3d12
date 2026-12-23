#ifdef _MSC_VER
#include "stdafx.h"
#include "stdafx_d3d12.h"
#include "D3D12PipelineLibrary.h"
#include "Emu/RSX/Core/RSXFrameProfile.h"
#include "D3D12PipelineProperties.h"
#include "D3D12ShaderCache.h"
#include "util/sysinfo.hpp"
#include "Utilities/File.h"
#include <util/logs.hpp>
#include <windows.h>
#include <cstddef>
#include <condition_variable>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <atomic>
#include <unordered_set>
#include <vector>

namespace
{
	HRESULT profiled_graphics_pso_create(ID3D12Device* device,
		const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID iid, void** out)
	{
		rsx::frame_profile::scope profile(rsx::frame_profile::metric::d3d12_graphics_pso_create);
		return device->CreateGraphicsPipelineState(desc, iid, out);
	}
}

namespace d3d12::pso
{
	namespace
	{
		// Fixed-layout record, format-compatible with the ps3recomp backend's
		// pso_rec ("PSO1"). Readers within one build use sizeof, so this only
		// needs to be self-consistent per build.
		constexpr u32 PSO_REC_MAGIC = 0x314F5350u; // "PSO1"
		constexpr usz REC_MAX_BLOBS = 512u * 1024 * 1024;

		struct pso_rec
		{
			u32 magic, size;
			u64 name, vs_hash, ps_hash;
			u32 vs_len, ps_len, nel, pad;
			D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{}; // pointers zeroed
			struct { char sem[16]; D3D12_INPUT_ELEMENT_DESC e; } el[16];
		};

		static_assert(offsetof(pso_rec, desc) == 48, "manifest record layout must match the ps3recomp backend");
		static_assert(offsetof(pso_rec, el) == 48 + sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC), "manifest record layout must match the ps3recomp backend");

		struct module_t
		{
			// Bound device + root signature.
			ComPtr<ID3D12Device> device;
			ComPtr<ID3D12RootSignature> root_signature;
			u64 root_hash = 0;

			// The driver pipeline library (null where unavailable).
			ComPtr<ID3D12PipelineLibrary> library;
			bool library_open = false;
            bool single_cache = false;
            ID3D12RootSignature* single_root = nullptr;

			// The CreatePipelineLibrary blob: the ps3recomp backend keeps it alive
			// for the library's lifetime because the driver reads from it lazily.
			std::vector<u8> lib_blob;

			// Load/Store/Serialize share one lock. Sizing and serialization must
			// observe the same library contents; retries still cover driver errors.
			std::mutex lib_mutex;

			// Manifest records read at startup, and the known-name set (name-set
			// checks and manifest appends live under man_mutex).
			std::unique_ptr<pso_rec[]> manifest;
			u32 manifest_n = 0;    // whole records: startup + appended this run
			u32 manifest_read = 0; // records read at startup
			u32 lib_have = 0;      // records the loaded library file is known to hold
			std::unordered_set<u64> names;

			// The manifest-writer queue. One background writer thread at a time.
			struct man_item
			{
				pso_rec r;
				void* sh[2]{}; // VS, PS heap copies
			};
			std::deque<man_item*> man_queue;
			std::mutex man_mutex;
			std::condition_variable man_cv;
			std::thread man_thread;
			bool man_started = false;
			std::atomic<bool> stopping{false};

			// Prebuild bookkeeping.
			std::vector<std::thread> pre_threads;
			std::thread save_thread;
			std::atomic<u32> pre_next{0};
			std::atomic<u32> pre_live{0};
			std::atomic<u32> pre_built{0};
			std::atomic<u32> pre_had{0};
			bool pre_started_once = false;

			// Save bookkeeping (quiet-settle: 120 quiet ticks or 256 stored).
			std::atomic<u64> lib_new{0};
			std::atomic<bool> lib_saving{false};
			u32 lib_quiet = 0;
			std::atomic<u64> lib_hits{0};
			std::atomic<u64> lib_compiles{0};

			// Device references held by prebuild threads, so shutdown never lets
			// the device land on a worker.
			u32 device_users = 0;
			bool device_frozen = false;
			std::mutex user_mutex;
			std::condition_variable user_cv;

			bool open() const { return library_open && library && device && root_signature; }
		};

		using man_item = module_t::man_item;

		module_t& m()
		{
			static module_t s;
			return s;
		}

		std::string cache_leaf(const char* leaf)
		{
			return shader_cache::cache_dir() + leaf;
		}

		bool write_file_all(const std::string& path, const void* p, usz n)
		{
			// Through a temporary name + rename: a crash or a second process never
			// leaves a half-written file under the real name.
			const std::string temp = path + fmt::format(".%u.%u.tmp", static_cast<unsigned>(GetCurrentProcessId()), static_cast<unsigned>(GetCurrentThreadId()));
			fs::file f{temp, fs::rewrite};
			if (!f || f.write(p, n) != n)
			{
				f.close();
				fs::remove_file(temp);
				return false;
			}
			f.close();
			if (!fs::rename(temp, path, true))
			{
				fs::remove_file(temp);
				return false;
			}
			return true;
		}

		std::vector<u8> read_file_all(const std::string& path)
		{
			std::vector<u8> data;
			fs::file f{path, fs::read};
			if (!f)
				return data;
			const usz size = f.size();
			if (size <= REC_MAX_BLOBS)
			{
				data.resize(size);
				if (size && f.read(data.data(), size) != size)
					data.clear();
			}
			return data;
		}

		// Root-signature hash + description + shader bytes + input layout.
		// Assigned blend/stencil substructures can reintroduce padding even when
		// the outer description was zero-initialized.
		u64 desc_key(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd)
		{
			auto& s = m();
			u64 h = fnv64(&s.root_hash, sizeof(s.root_hash));
			D3D12_GRAPHICS_PIPELINE_STATE_DESC c;
			std::memcpy(&c, pd, sizeof c);
			d3d12::canonicalize_pipeline_state_padding(c);
			c.pRootSignature = nullptr;
			c.VS.pShaderBytecode = nullptr;
			c.PS.pShaderBytecode = nullptr;
			c.DS.pShaderBytecode = nullptr;
			c.HS.pShaderBytecode = nullptr;
			c.GS.pShaderBytecode = nullptr;
			c.StreamOutput.pSODeclaration = nullptr;
			c.StreamOutput.pBufferStrides = nullptr;
			c.InputLayout.pInputElementDescs = nullptr;
			c.CachedPSO.pCachedBlob = nullptr;
			h = fnv64(&c, sizeof c, h);
			const D3D12_SHADER_BYTECODE* sh[5] = { &pd->VS, &pd->PS, &pd->DS, &pd->HS, &pd->GS };
			for (const auto* b : sh)
			{
				if (b->pShaderBytecode)
					h = fnv64(b->pShaderBytecode, b->BytecodeLength, h);
			}
			for (UINT i = 0; i < pd->InputLayout.NumElements; i++)
			{
				D3D12_INPUT_ELEMENT_DESC e = pd->InputLayout.pInputElementDescs[i];
				h = fnv64(e.SemanticName, std::strlen(e.SemanticName), h);
				e.SemanticName = nullptr;
				h = fnv64(&e, sizeof e, h);
			}
			return h;
		}

		// ----------------- Library Load/Store -----------------

		ID3D12PipelineState* lib_load_locked(const std::wstring& name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd)
		{
			ID3D12PipelineState* pso = nullptr;
			if (SUCCEEDED(m().library->LoadGraphicsPipeline(name.c_str(), pd, IID_PPV_ARGS(&pso))))
				return pso;
			return nullptr;
		}

		// Store a pipeline under its name unless the library has that name
		// already. Storing a name the library held (from the file, or stored by
		// another thread in the meantime) made the library's next Serialize read
		// past a buffer in D3D12Core, as the backend recorded in 2026-10, so the
		// name is looked up first under the same lock.
		bool lib_store_locked(const std::wstring& name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, ID3D12PipelineState* pso)
		{
			if (ID3D12PipelineState* had = lib_load_locked(name, pd))
			{
				had->Release();
				return false;
			}
			if (FAILED(m().library->StorePipeline(name.c_str(), pso)))
				return false;
			m().lib_new++;
			return true;
		}

		void lib_save()
		{
			auto& s = m();
			for (int tries = 0; tries < 3; tries++)
			{
				const u64 pending = s.lib_new.exchange(0);
				u32 recs;
				{ std::lock_guard lock(s.man_mutex); recs = s.manifest_n; }
				SIZE_T n = 0;
				HRESULT serialized = E_FAIL;
				std::vector<u8> buf;
				{
					// Sizing and serialization see the same library generation.
					std::lock_guard lock(s.lib_mutex);
					n = s.library->GetSerializedSize();
					if (n && n <= REC_MAX_BLOBS)
					{
						buf.resize(n);
						serialized = s.library->Serialize(buf.data(), n);
					}
				}
				if (SUCCEEDED(serialized))
				{
					if (write_file_all(cache_leaf("pso_library.bin"), buf.data(), n))
					{
						const std::string text = fmt::format("%u", recs);
						write_file_all(cache_leaf("pso_library.n"), text.data(), text.size());
						rsx_log.notice("D3D12 pipeline library saved: %llu KB, %u manifest records; loads %llu, created %llu",
							static_cast<u64>(n >> 10), recs, s.lib_hits.load(), s.lib_compiles.load());
						return;
					}
				}
				// Restore the unaccounted store count and retry.
				s.lib_new += pending;
			}
		}

		void lib_save_thread_main()
		{
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			try { lib_save(); }
			catch (...) { rsx_log.warning("D3D12 pipeline library background save failed"); }
			m().lib_saving = false;
		}

		// ----------------- Manifest record queue -----------------

		void manifest_write_item(man_item* it)
		{
			auto& s = m();
			pso_rec* r = &it->r;
			fs::create_path(shader_cache::cache_dir() + "pso_blobs");

			const u64 hs[2] = { r->vs_hash, r->ps_hash };
			const u32 ls[2] = { r->vs_len, r->ps_len };
			for (int i = 0; i < 2; i++)
			{
				const std::string bp = shader_cache::cache_dir() + "pso_blobs/" + fmt::format("%016llx", static_cast<unsigned long long>(hs[i])) + ".dxbc";
				fs::file probe{bp, fs::read};
				const bool exists = bool(probe);
				probe.close();
				if (!exists && !write_file_all(bp, it->sh[i], ls[i]))
					return; // blobs not written; the record would be useless later
			}

			std::lock_guard lk(s.man_mutex);
			if (r->name && s.names.find(r->name) == s.names.end())
			{
				fs::file f{cache_leaf("pso_manifest.bin"), fs::write + fs::create + fs::append};
				if (f && f.write(r, sizeof *r) == sizeof *r)
				{
					s.names.insert(r->name);
					s.manifest_n++;
				}
			}
		}

		void manifest_free_item(man_item* it)
		{
			std::free(it->sh[0]);
			std::free(it->sh[1]);
			delete it;
		}

		man_item* manifest_pop_wait()
		{
			auto& s = m();
			std::unique_lock lk(s.man_mutex);
			s.man_cv.wait(lk, [] { return !m().man_queue.empty() || m().stopping.load(); });
			if (s.man_queue.empty())
				return nullptr;
			man_item* it = s.man_queue.front();
			s.man_queue.pop_front();
			return it;
		}

		void manifest_thread_main()
		{
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			for (;;)
			{
				auto* it = manifest_pop_wait();
				if (!it)
					return; // stopping with an empty queue
				manifest_write_item(it);
				manifest_free_item(it);
				m().man_cv.notify_all();
			}
		}

		void manifest_flush_queue()
		{
			auto& s = m();
			for (;;)
			{
				man_item* it;
				{
					std::lock_guard lk(s.man_mutex);
					if (s.man_queue.empty())
						return;
					it = s.man_queue.front();
					s.man_queue.pop_front();
				}
				manifest_write_item(it);
				manifest_free_item(it);
			}
		}
	}

	std::wstring library_name(u64 key)
	{
		wchar_t text[20];
		swprintf(text, std::size(text), L"%016llx", static_cast<unsigned long long>(key));
		return text;
	}

	namespace
	{
		void manifest_add(u64 name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd)
		{
			auto& s = m();
			if (pd->DS.pShaderBytecode || pd->HS.pShaderBytecode || pd->GS.pShaderBytecode ||
				!pd->VS.pShaderBytecode || !pd->PS.pShaderBytecode || pd->InputLayout.NumElements > 16 ||
				pd->StreamOutput.NumEntries)
				return;

			auto* item = new man_item{};
			auto* row = &item->r;
			row->magic = PSO_REC_MAGIC;
			row->size = sizeof(pso_rec);
			row->name = name;
			std::memcpy(&row->desc, pd, sizeof row->desc);
			row->desc.pRootSignature = nullptr;
			row->desc.VS.pShaderBytecode = nullptr;
			row->desc.PS.pShaderBytecode = nullptr;
			row->desc.InputLayout.pInputElementDescs = nullptr;
			row->desc.CachedPSO.pCachedBlob = nullptr;
			row->desc.CachedPSO.CachedBlobSizeInBytes = 0;
			row->nel = pd->InputLayout.NumElements;
			row->pad = 0;
			for (u32 i = 0; i < row->nel; i++)
			{
				row->el[i].e = pd->InputLayout.pInputElementDescs[i];
				snprintf(row->el[i].sem, sizeof row->el[i].sem, "%s", pd->InputLayout.pInputElementDescs[i].SemanticName);
				row->el[i].e.SemanticName = nullptr;
			}

			const D3D12_SHADER_BYTECODE* sh[2] = { &pd->VS, &pd->PS };
			row->vs_hash = fnv64(sh[0]->pShaderBytecode, sh[0]->BytecodeLength);
			row->ps_hash = fnv64(sh[1]->pShaderBytecode, sh[1]->BytecodeLength);
			row->vs_len = static_cast<u32>(sh[0]->BytecodeLength);
			row->ps_len = static_cast<u32>(sh[1]->BytecodeLength);

			for (int i = 0; i < 2; i++)
			{
				item->sh[i] = std::malloc(sh[i]->BytecodeLength ? sh[i]->BytecodeLength : 1);
				if (!item->sh[i])
				{
					std::free(item->sh[0]);
					delete item;
					return;
				}
				std::memcpy(item->sh[i], sh[i]->pShaderBytecode, sh[i]->BytecodeLength);
			}

			bool start_thread = false;
			bool write_here = false;
			{
				std::lock_guard lk(s.man_mutex);
				if (s.stopping)
				{
					// Teardown already ran: write synchronously instead.
					write_here = true;
				}
				else
				{
					s.man_queue.push_back(item);
					if (!s.man_started)
					{
						s.man_started = true;
						start_thread = true;
					}
				}
			}

			if (write_here)
			{
				manifest_write_item(item);
				manifest_free_item(item);
			}
			else
			{
				if (start_thread)
					s.man_thread = std::thread(manifest_thread_main);
				s.man_cv.notify_all();
			}
		}

		// ----------------- Startup prebuild -----------------

		// True when a device token was taken. Shutdown freezes tokens before
		// releasing the device, and a frozen module hands out none.
		bool prebuild_device_token()
		{
			auto& s = m();
			std::lock_guard lk(s.user_mutex);
			if (s.device_frozen)
				return false;
			s.device_users++;
			return true;
		}

		void prebuild_device_drop()
		{
			auto& s = m();
			std::lock_guard lk(s.user_mutex);
			s.device_users--;
			if (s.device_users == 0)
				s.user_cv.notify_all();
		}

		// One startup build: the record's shaders from pso_blobs, its description
		// back together, and its name checked against the rebuilt description.
		// Returns 1 = built, 2 = the library had it, 0 = not built.
		int prebuild_one(const pso_rec* r)
		{
			auto& s = m();
			ID3D12Device* device = s.device.Get();
			ID3D12RootSignature* rs = s.root_signature.Get();
			if (!device || !rs)
				return 0;

			const u64 hs[2] = { r->vs_hash, r->ps_hash };
			const u32 ls[2] = { r->vs_len, r->ps_len };
			std::vector<u8> blob[2];
			for (int i = 0; i < 2; i++)
			{
				blob[i] = read_file_all(shader_cache::cache_dir() + "pso_blobs/" + fmt::format("%016llx", static_cast<unsigned long long>(hs[i])) + ".dxbc");
				const u64 h = blob[i].size() == ls[i] ? fnv64(blob[i].data(), blob[i].size()) : 0;
				if (h != hs[i])
					return 0;
			}

			D3D12_INPUT_ELEMENT_DESC il[16];
			D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
			std::memcpy(&pd, &r->desc, sizeof pd);
			pd.pRootSignature = rs;
			pd.VS.pShaderBytecode = blob[0].data();
			pd.VS.BytecodeLength = blob[0].size();
			pd.PS.pShaderBytecode = blob[1].data();
			pd.PS.BytecodeLength = blob[1].size();
			for (u32 i = 0; i < r->nel && i < 16; i++)
			{
				il[i] = r->el[i].e;
				il[i].SemanticName = r->el[i].sem;
			}
			pd.InputLayout.pInputElementDescs = r->nel ? il : nullptr;
			if (desc_key(&pd) != r->name)
				return 0; // another build's layout, or a stale root signature

			const std::wstring name = library_name(r->name);
			// A record pso_library.n does not count may be in the library already
			// (a store between sizing and writing, or a crash between the files):
			// it is loaded then, not built.
			{
				std::lock_guard lk(s.lib_mutex);
				if (ID3D12PipelineState* had = lib_load_locked(name, &pd))
				{
					had->Release();
					return 2;
				}
			}

			ID3D12PipelineState* pso = nullptr;
			HRESULT hr = E_FAIL;
			if (prebuild_device_token())
			{
				{
					std::lock_guard lk(s.lib_mutex);
					hr = profiled_graphics_pso_create(device, &pd, IID_PPV_ARGS(&pso));
					if (SUCCEEDED(hr) && pso)
					{
						lib_store_locked(name, &pd, pso);
					}
				}
				prebuild_device_drop();
			}
			if (!pso)
			{
				rsx_log.warning("D3D12 pipeline prebuild: record %016llx could not be created (0x%08x)", r->name, static_cast<u32>(hr));
				return 0;
			}
			pso->Release();
			return SUCCEEDED(hr) ? 1 : 0;
		}

		void prebuild_thread_main()
		{
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			auto& s = m();
			for (;;)
			{
				if (s.stopping)
					break;
				const u32 i = s.lib_have + s.pre_next.fetch_add(1);
				if (i >= s.manifest_read)
					break;
				switch (int(prebuild_one(&s.manifest[i])))
				{
				case 1: s.pre_built++; break;
				case 2: s.pre_had++; break;
				default: break;
				}
			}
			if (s.pre_live.fetch_sub(1) == 1)
			{
				const u32 wanted = s.manifest_read > s.lib_have ? s.manifest_read - s.lib_have : 0;
				rsx_log.notice("D3D12 pipeline prebuild: %u of %u pipelines built, %u there already",
					s.pre_built.load(), wanted, s.pre_had.load());
			}
		}

		void prebuild_start()
		{
			auto& s = m();
			const u32 wanted = s.manifest_read > s.lib_have ? s.manifest_read - s.lib_have : 0;
			if (!wanted)
				return;

			// One quarter of the cores, 1..4 threads, as the backend does.
			SYSTEM_INFO si;
			GetSystemInfo(&si);
			u32 count = static_cast<u32>(si.dwNumberOfProcessors / 4);
			count = std::max(1u, std::min(4u, count));

			s.pre_next = 0;
			s.pre_live = count;
			s.pre_threads.reserve(count);
			for (u32 i = 0; i < count; i++)
			{
				try { s.pre_threads.emplace_back(prebuild_thread_main); }
				catch (...)
				{
					s.pre_live -= count - i;
					rsx_log.warning("D3D12 pipeline prebuild could not start every worker");
					break;
				}
			}
		}

		bool manifest_write_pending()
		{
			std::lock_guard lk(m().man_mutex);
			return !m().man_queue.empty();
		}
	}

	void init(ID3D12Device* device, ID3D12RootSignature* root_signature,
		const void* serialized_root_signature, usz size, bool enabled, bool single_cache)
	{
		auto& s = m();
		if (s.device)
			shutdown(); // re-initialization (another renderer boot in this process)

        const bool xbox=utils::get_cpu_brand().find("Xbox")!=std::string::npos;
        single_cache=runtime::allow_driver_cache(xbox,single_cache);
        enabled=runtime::allow_driver_cache(xbox,enabled);
        if(xbox)rsx_log.notice("D3D12 Xbox compatibility: opaque driver PSO caches disabled; shader/LLVM caches retained");
        s.single_cache=single_cache;s.single_root=single_cache?root_signature:nullptr;
        if(single_cache)s.root_hash=fnv64(serialized_root_signature,size);
        // Some Xbox UWP drivers lose the device even on an empty library
        // creation. Honor the host setting before touching the device/cache.
        if (!enabled)
        {
            rsx_log.notice("D3D12 native pipeline library: disabled; using direct pipeline creation");
            return;
        }

		// shutdown()'s teardown flags are session-scoped: undo them so the
		// next session queues manifest records and starts a prebuild again.
		s.stopping = false;
		s.device_frozen = false;
		s.device = device;
		s.root_signature = root_signature;
		s.root_hash = fnv64(serialized_root_signature, size);

		ComPtr<ID3D12Device1> d1;
		if (FAILED(device->QueryInterface(IID_PPV_ARGS(d1.GetAddressOf()))))
		{
			rsx_log.warning("D3D12 pipeline library unavailable: the device lacks ID3D12Device1");
			return;
		}

		// The loaded library blob outlives the library (backend behavior): the
		// driver reads from it lazily, so it stays in module memory.
		HRESULT hr = E_FAIL;
		ComPtr<ID3D12PipelineLibrary> lib;
		bool had_blob = false;
		{
			s.lib_blob = read_file_all(cache_leaf("pso_library.bin"));
			if (s.lib_blob.size() >= 16)
			{
				had_blob = true;
				// A blob from another driver or GPU is rejected here; the empty
				// library of the fallback simply starts over.
				if (FAILED(hr = d1->CreatePipelineLibrary(s.lib_blob.data(), static_cast<SIZE_T>(s.lib_blob.size()), IID_PPV_ARGS(lib.ReleaseAndGetAddressOf()))))
				{
					rsx_log.error("D3D12 pipeline library blob rejected (0x%08x), likely from another driver or GPU; rebuilding it", static_cast<u32>(hr));
					s.lib_blob.clear();had_blob = false;
				}
			}
			else
			{
				s.lib_blob.clear();
			}
		}
		if (!lib)
		{
			if (FAILED(hr = d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(lib.ReleaseAndGetAddressOf()))))
			{
				rsx_log.warning("D3D12 pipeline library is unavailable (0x%08x)", static_cast<u32>(hr));
				return;
			}
		}

		s.library = lib;
		s.library_open = true;

		// The manifest: whole records; a torn tail is cut off.
		const std::vector<u8> man = read_file_all(cache_leaf("pso_manifest.bin"));
		u32 cnt = 0;
		const usz whole = man.size() / sizeof(pso_rec);
		if (whole > 0)
		{
			auto* rows = new pso_rec[whole];
			std::memcpy(rows, man.data(), whole * sizeof(pso_rec));
			for (u32 i = 0; i < whole; i++)
			{
				if (rows[i].magic != PSO_REC_MAGIC || rows[i].size != sizeof(pso_rec))
					break;
				cnt++;
			}
			if (cnt * sizeof(pso_rec) != man.size())
			{
				rsx_log.notice("D3D12 pipeline manifest: keeping the first %u whole records", cnt);
				write_file_all(cache_leaf("pso_manifest.bin"), rows, cnt * sizeof(pso_rec));
			}
			for (u32 i = 0; i < cnt; i++)
			{
				if (rows[i].name)
					s.names.insert(rows[i].name);
			}
			s.manifest.reset(rows);
			s.manifest_n = s.manifest_read = cnt;
		}

		// pso_library.n counts how many manifest rows the library FILE held, so
		// the prebuild skips them. It only applies when that blob actually
		// loaded: a new library (none yet, or another driver's) holds none of
		// the manifest's pipelines, so every record is prepared again. After a
		// crash between the two files it only undercounts: the next startup
		// finds those pipelines in the library and prebuild_one loads instead
		// of building them.
		if (had_blob)
		{
			fs::file f{cache_leaf("pso_library.n"), fs::read};
			if (f)
			{
				char text[16];
				const usz bytes = std::min<usz>(f.size(), sizeof text - 1);
				f.read(text, bytes);
				text[bytes] = 0;
				s.lib_have = std::min(static_cast<u32>(std::strtoul(text, nullptr, 10)), cnt);
			}
		}
		else
		{
			s.lib_have = 0;
		}

		rsx_log.notice("D3D12 pipeline library: %s (%u KB), %u manifest records, %u to prebuild",
			had_blob ? "loaded" : "new",
			static_cast<u32>(s.lib_blob.size() >> 10), cnt, cnt - s.lib_have);
	}

    // Independent single-PSO blobs. This never creates ID3D12PipelineLibrary.
    // Capability-gated, bounded and checksummed before opaque bytes reach the driver.
    HRESULT create_direct(ID3D12Device* device,const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,ComPtr<ID3D12PipelineState>& out)
    {
        auto& s=m();
        D3D12_FEATURE_DATA_SHADER_CACHE support{};
        const bool eligible=s.single_cache&&desc->pRootSignature==s.single_root&&!desc->CachedPSO.CachedBlobSizeInBytes&&
            !desc->StreamOutput.NumEntries&&SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE,&support,sizeof(support)))&&
            (support.SupportFlags&D3D12_SHADER_CACHE_SUPPORT_SINGLE_PSO);
        if(s.single_cache&&desc->pRootSignature==s.single_root)runtime::pso_cache_support=eligible?1:0;
        if(!eligible)return profiled_graphics_pso_create(device, desc,IID_PPV_ARGS(out.GetAddressOf()));
        const auto luid=device->GetAdapterLuid();
        const auto key=desc_key(desc);
        const auto folder=shader_cache::cache_dir()+"single_pso/";
        const auto path=folder+fmt::format("%08x%08x-%016llx.bin",u32(luid.HighPart),luid.LowPart,key);
        struct header {u64 magic,size,checksum;};
        constexpr u64 magic=0x31534f5053504352ull;
        std::vector<u8> bytes;
        if(fs::file f{path,fs::read};f&&f.size()>=sizeof(header)&&f.size()<=64ull*1024*1024)
        {
            header h{};
            if(f.read(&h,sizeof(h))==sizeof(h)&&h.magic==magic&&h.size==f.size()-sizeof(h))
            {
                bytes.resize(h.size);
                if(f.read(bytes.data(),bytes.size())!=bytes.size()||fnv64(bytes.data(),bytes.size())!=h.checksum)bytes.clear();
            }
        }
        auto cached=*desc;
        if(!bytes.empty())
        {
            cached.CachedPSO={bytes.data(),bytes.size()};
            const auto hr=profiled_graphics_pso_create(device, &cached,IID_PPV_ARGS(out.GetAddressOf()));
            if(SUCCEEDED(hr)){++runtime::pso_hits;rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_single_pso_hit, 1);return hr;}
            out.Reset();
            const auto removed=device->GetDeviceRemovedReason();
            if(FAILED(removed))return hr; // Never retry work on a removed device.
            fs::remove_file(path);
        }
        ++runtime::pso_misses;
        const auto hr=profiled_graphics_pso_create(device, desc,IID_PPV_ARGS(out.GetAddressOf()));
        if(SUCCEEDED(hr)&&out)
        {
            ComPtr<ID3DBlob> blob;
            if(SUCCEEDED(out->GetCachedBlob(blob.GetAddressOf()))&&blob&&blob->GetBufferSize()&&blob->GetBufferSize()<64ull*1024*1024-sizeof(header))
            {
                header h{magic,blob->GetBufferSize(),fnv64(blob->GetBufferPointer(),blob->GetBufferSize())};
                const auto temp=path+fmt::format(".%u.%u.tmp",GetCurrentProcessId(),GetCurrentThreadId());
                if(fs::create_path(folder))
                {
                    if(fs::file f{temp,fs::rewrite};f&&f.write(&h,sizeof(h))==sizeof(h)&&f.write(blob->GetBufferPointer(),h.size)==h.size)
                    {f.close();if(!fs::rename(temp,path,true))fs::remove_file(temp);}
                }
            }
        }
        return hr;
    }

	HRESULT create_cached(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
		ComPtr<ID3D12PipelineState>& out)
	{
        runtime::operation compiling(runtime::stage::pipeline);
		auto& s = m();
		out = nullptr;
		ensure(device && desc);

		// Pipelines against any root signature other than the registered one
		// (the overlay pass, tests) are not library-managed: plain path.
		if (!s.open() || !desc->pRootSignature || desc->pRootSignature != s.root_signature.Get())
		{
			HRESULT hr = create_direct(device, desc, out);
			if (SUCCEEDED(hr))
				s.lib_compiles++;
			return hr;
		}

		const u64 key = desc_key(desc);
		{
			std::lock_guard lk(s.lib_mutex);
			if (ID3D12PipelineState* loaded = lib_load_locked(library_name(key), desc))
			{
				out.Attach(loaded);
				s.lib_hits++;
				rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_pipeline_library_hit, 1);
				return S_OK;
			}
		}

		s.lib_compiles++;
		HRESULT hr = profiled_graphics_pso_create(device, desc, IID_PPV_ARGS(out.GetAddressOf()));
		if (SUCCEEDED(hr) && out)
		{
			{
				std::lock_guard lk(s.lib_mutex);
				lib_store_locked(library_name(key), desc, out.Get());
			}
			manifest_add(key, desc);
		}
		return hr;
	}

	void tick()
	{
		auto& s = m();
		if (!s.open() || s.stopping)
			return;

		// Once per present, on the render thread. The backend's per-title index
		// stage is not applicable to RPCS3's renderer; records are built from
		// the manifest while its pipelines reach draws the ordinary way.
		if (!s.pre_started_once)
		{
			s.pre_started_once = true;
			prebuild_start();
		}

		// Save in the background once creation bursts settled: no stores since
		// 120 frames, and the manifest queue has been written out (pso_library.n
		// counts its records). As the backend: 120 quiet presents, or 256
		// pipelines pending.
		const u64 new_count = s.lib_new;
		if (!new_count || s.lib_saving || s.pre_live || manifest_write_pending())
			return;
		if (++s.lib_quiet < 120 && new_count < 256)
			return;
		if (!s.lib_saving.exchange(true))
		{
			s.lib_quiet = 0;
			if (s.save_thread.joinable()) s.save_thread.join();
			try { s.save_thread = std::thread(lib_save_thread_main); }
			catch (...) { s.lib_saving = false; rsx_log.warning("D3D12 pipeline save worker could not start"); }
		}
	}

	namespace
	{
		void stop_background()
		{
			auto& s = m();s.stopping = true;
			{ std::lock_guard lock(s.user_mutex); s.device_frozen = true; }
			s.man_cv.notify_all();
			if (s.man_thread.joinable()) s.man_thread.join();
			s.man_started = false;
			for (auto& worker : s.pre_threads) if (worker.joinable()) worker.join();
			s.pre_threads.clear();
			if (s.save_thread.joinable()) s.save_thread.join();
		}
		void save_final() noexcept
		{
			auto& s = m();
			if (!s.library) return;
			s.lib_saving = true;
			try { manifest_flush_queue(); lib_save(); }
			catch (...) { rsx_log.warning("D3D12 pipeline library final save failed"); }
			s.lib_saving = false;
		}
	}
	void flush()
	{
		stop_background();save_final();
	}

	void shutdown(bool save) noexcept
	{
		auto& s = m();
		s.stopping = true;

		stop_background();save_final();

		s.manifest.reset();
		s.manifest_n = s.manifest_read = 0;
		s.lib_have = 0;
		s.names.clear();
		s.pre_started_once = false;
		s.pre_next = 0; s.pre_live = 0; s.pre_built = 0; s.pre_had = 0;
		s.lib_new = 0; s.lib_hits = 0; s.lib_compiles = 0; s.lib_quiet = 0;
		s.library = nullptr;
		s.lib_blob.clear();
		s.library_open = false;
		s.root_signature = nullptr;
		s.device = nullptr;
        s.single_cache=false;s.single_root=nullptr;
	}
}
#endif
