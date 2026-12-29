#pragma once
#include "D3D12MemoryBlit.h"
#include "D3D12GuestPages.h"
#include <map>
#include <optional>

namespace d3d12
{
    struct deferred_blit_page
    {
        uint32_t address=0,offset=0,length=0;
        uint64_t revision=0;
    };
    // Pending raw-buffer owners share the renderer's existing protection arbiter.
    // Calls are serialized by the RSX thread (or its engine/task exclusion).
    class deferred_blit_store
    {
        struct owner{uint32_t address,bytes;std::vector<deferred_blit_page> pages;std::shared_ptr<memory_blit_job> job;};
        guest_pages& pages;
        std::map<uint64_t,owner> owners;
        std::vector<std::shared_ptr<memory_blit_job>> retired;
        uint64_t next=0x4000000000000000ull;
    public:
        explicit deferred_blit_store(guest_pages& protection):pages(protection){retired.reserve(8);}
        bool empty()const{return owners.empty();}
        size_t count()const{return owners.size()+retired.size();}
        uint64_t bytes()const{uint64_t size=0;for(const auto& [_,o]:owners)size+=o.bytes;for(const auto& o:retired)size+=o->bytes;return size;}
        void collect(){std::erase_if(retired,[](const auto& job){return job->ready();});}
        bool has_budget(uint32_t size)const{return count()<8&&size<=8u*1024*1024&&bytes()+size<=64u*1024*1024;}
        std::optional<uint64_t> reserve(uint32_t address,uint32_t bytes,std::span<const uint64_t> revisions)
        {
            if(!bytes||uint64_t(address)+bytes>(1ull<<32)||!has_budget(bytes)||
                revisions.size()!=((uint64_t(address)+bytes-1)/4096-address/4096+1))return {};
            owner candidate{address,bytes,{},{}};uint64_t cursor=address;
            for(auto revision:revisions){const auto end=(std::min)(uint64_t(address)+bytes,(cursor&~4095ull)+4096);
                candidate.pages.push_back({uint32_t(cursor),uint32_t(cursor-address),uint32_t(end-cursor),revision});cursor=end;}
            const auto key=++next;owners.emplace(key,std::move(candidate));
            bool claimed=false;try{
                const guest_pages::range range{address,bytes};
                if(!(claimed=pages.try_claim_exclusive_surface(key,std::span(&range,1)))){owners.erase(key);return {};}
                if(!pages.protect_exclusive_surface(key,guest_protection::inaccessible))throw std::logic_error("Deferred blit lost its exclusive watch");
            }catch(...){if(claimed)pages.remove(key);owners.erase(key);throw;}
            return key;
        }
        void finish(uint64_t key,std::shared_ptr<memory_blit_job> job)
        {
            auto& target=owners.at(key);if(!job||job->bytes!=target.bytes)throw std::invalid_argument("Deferred blit result size mismatch");target.job=std::move(job);
        }
        void cancel(uint64_t key){auto found=owners.find(key);if(found==owners.end())return;
            if(found->second.job)retired.push_back(found->second.job);pages.remove(key);owners.erase(found);}
        std::shared_ptr<memory_blit_job> exact(uint32_t address,uint32_t size)const
        {
            for(const auto& [_,o]:owners)if(o.address==address&&o.bytes==size&&o.job){uint64_t covered=0;for(const auto& page:o.pages)covered+=page.length;if(covered==size)return o.job;}return {};
        }
        // Lookup alone does not certify VM identity. GPU consumers revalidate
        // every original page under live pins before borrowing its bytes.
        template<class Current>bool validate_exact(uint32_t address,uint32_t size,Current current)const
        {
            for(const auto& [_,o]:owners)if(o.address==address&&o.bytes==size&&o.job){
                uint64_t covered=0;for(const auto& page:o.pages){if(!current(page))return false;covered+=page.length;}return covered==size;}
            return false;
        }
        template<class Commit>void materialize(uint32_t address,uint32_t length,Commit commit)
        {
            for(auto key:pages.surface_hits(address,length)){
                auto found=owners.find(key);if(found==owners.end())continue;auto& o=found->second;
                if(!o.job)throw std::logic_error("Deferred blit accessed before submission");
                auto data=readback_memory_blit(*o.job);
                for(const auto& page:o.pages)commit(page,std::span<const std::byte>(data).subspan(page.offset,page.length));
                pages.remove(key);owners.erase(found);
            }
            collect();
        }
        template<class Commit>void materialize_all(Commit commit)
        {while(!owners.empty()){const auto& o=owners.begin()->second;materialize(o.pages.front().address,1,commit);}}
        // VM has revoked complete pages already. Never pin, wait or touch their bytes here.
        void discard_unmapped(uint32_t address,uint32_t length)
        {
            if((address&4095u)||(length&4095u)||!length||uint64_t(address)+length>(1ull<<32))throw std::invalid_argument("Invalid deferred unmap");
            for(auto it=owners.begin();it!=owners.end();){auto& o=it->second;
                std::erase_if(o.pages,[&](const auto& p){return uint64_t(p.address)<uint64_t(address)+length&&uint64_t(p.address)+p.length>address;});
                pages.forget_exclusive_unmapped_range(it->first,address,length);
                if(o.pages.empty()){if(o.job)retired.push_back(o.job);it=owners.erase(it);}else ++it;
            }
        }
        void abandon(){for(const auto& [key,o]:owners)pages.remove(key);owners.clear();retired.clear();}
    };
}
