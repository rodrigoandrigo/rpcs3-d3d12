// Adapted from ps3recomp rsxc_mv.inc (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <map>
#include <unordered_map>
#include <vector>
namespace d3d12::temporal
{
// Immutable guest register snapshot, before shader constant relocation.
struct alignas(16) motion_constants { std::array<float,468*4> values{}; float zs=1, zo=0; std::uint32_t branch_bits=0; std::array<float,16> scale_offset{}; };
struct motion_draw
{
    // Exact identity comparison, not hash equality alone. First/count are
    // intentionally separate: games may split the same mesh differently.
    std::vector<std::uint32_t> identity;
    std::uint32_t first=0;
    bool blended=false;
    std::array<float,3> position{}; // donor convention: c8-c10.w, not universally world position
    std::shared_ptr<const motion_constants> constants;
};
struct motion_match { std::shared_ptr<const motion_constants> previous; float distance=0; };
struct motion_statistics { std::size_t candidates=0, matched=0, distant=0, duplicate=0; bool overflow=false; };
class motion_history
{
    static std::uint64_t bank_hash(const motion_constants& bank)
    {
        std::uint64_t h=14695981039346656037ull;
        const auto* bytes=reinterpret_cast<const unsigned char*>(bank.values.data());
        for(std::size_t i=0;i<sizeof(bank.values);++i){h^=bytes[i];h*=1099511628211ull;}
        const float extra[]{bank.zs,bank.zo};const auto* p=reinterpret_cast<const unsigned char*>(extra);
        for(std::size_t i=0;i<sizeof(extra);++i){h^=p[i];h*=1099511628211ull;}
        h^=bank.branch_bits;h*=1099511628211ull;
        const auto* matrix=reinterpret_cast<const unsigned char*>(bank.scale_offset.data());
        for(std::size_t i=0;i<sizeof(bank.scale_offset);++i){h^=matrix[i];h*=1099511628211ull;}return h;
    }
    static bool same_bank(const motion_constants& a,const motion_constants& b)
    {return std::memcmp(a.values.data(),b.values.data(),sizeof(a.values))==0&&a.zs==b.zs&&a.zo==b.zo&&a.branch_bits==b.branch_bits&&std::memcmp(a.scale_offset.data(),b.scale_offset.data(),sizeof(a.scale_offset))==0;}
    std::vector<motion_draw> previous_, current_;
    std::unordered_map<std::uint64_t,std::vector<std::shared_ptr<const motion_constants>>> banks_;
    std::size_t bank_count_=0;
    bool overflow_=false;
    std::pair<std::size_t,float> find(const motion_draw& draw,const std::array<float,3>& step,float reach)const
    {
        const auto missing=std::make_pair(previous_.size(),0.f);
        if(overflow_||!std::isfinite(reach)||reach<=0)return missing;
        for(float x:step)if(!std::isfinite(x))return missing;
        auto end=std::upper_bound(previous_.begin(),previous_.end(),draw,
            [](const auto& a,const auto& b){return a.identity<b.identity||(a.identity==b.identity&&a.first<b.first);});
        if(end==previous_.begin())return missing;
        auto last=end-1;if(last->identity!=draw.identity)return missing;
        const auto first=last->first;double best=INFINITY;auto candidate=previous_.size();
        for(auto it=end;it!=previous_.begin();)
        {
            --it;if(it->identity!=draw.identity||it->first!=first)break;
            double distance=0;for(unsigned i=0;i<3;i++){double d=double(it->position[i])-draw.position[i]-step[i];distance+=d*d;}
            if(distance<best){best=distance;candidate=static_cast<std::size_t>(it-previous_.begin());}
        }
        return {candidate,static_cast<float>(std::sqrt(best))};
    }
public:
    static constexpr std::size_t max_banks=4096,max_draws=16384;
    void clear(){previous_.clear();reset_current();}
    void reset_current(){current_.clear();banks_.clear();bank_count_=0;overflow_=false;}
    bool overflow()const{return overflow_;}
    std::size_t kept_banks()const{return bank_count_;}
    std::shared_ptr<const motion_constants> keep(const motion_constants& value)
    {
        if(overflow_||!std::isfinite(value.zs)||!std::isfinite(value.zo))return {};
        for(float p : {value.values[8*4+3],value.values[9*4+3],value.values[10*4+3]})
            if(!std::isfinite(p))return {};
        auto& bucket=banks_[bank_hash(value)];
        for(const auto& bank:bucket)if(same_bank(*bank,value))return bank;
        if(bank_count_==max_banks){overflow_=true;return {};}
        auto bank=std::make_shared<const motion_constants>(value);bucket.push_back(bank);++bank_count_;return bank;
    }
    void add(std::vector<std::uint32_t> identity,std::uint32_t first,std::shared_ptr<const motion_constants> constants,bool blended=false)
    {
        if(overflow_||identity.empty()||!constants)return;
        if(current_.size()==max_draws){overflow_=true;return;}
        motion_draw draw;draw.blended=blended;draw.identity=std::move(identity);draw.first=first;draw.constants=std::move(constants);
        for(unsigned i=0;i<3;i++)draw.position[i]=draw.constants->values[(8+i)*4+3];
        current_.push_back(std::move(draw));
    }
    // A selected copy freezes a prefix; later HUD/offscreen draws must neither
    // win its claims nor enter the next scene's object/camera history.
    std::size_t prefix_size(std::size_t count)const
    {
        if(count==max_draws+1)return current_.size();
        if(count>current_.size())throw std::invalid_argument("Motion prefix exceeds recorded draws");
        return count;
    }
    std::size_t opaque_size(std::size_t count=max_draws+1)const
    {count=prefix_size(count);std::size_t result=0;for(std::size_t i=0;i<count;++i)if(!current_[i].blended)++result;return result;}
    bool has_scene(std::size_t count=max_draws+1)const{return opaque_size(count)>=16;}
    std::size_t current_size()const{return current_.size();}
    // Before a live draw: same nearest/range lookup as final matching, without
    // resolving claims from draws that have not arrived yet. IDs are filtered
    // against the final claim table on the GPU at frame end.
    motion_match latest(const std::array<float,3>& step,float reach)const
    {
        if(current_.empty())return {};
        const auto [candidate,distance]=find(current_.back(),step,reach);
        if(candidate==previous_.size()||!(distance<reach))return {};
        return {previous_[candidate].constants,distance};
    }
    // Caller supplies the camera-relative placement step and rate-scaled guard.
    // Until program semantics establish those conventions these are diagnostics.
    std::vector<motion_match> match(const std::array<float,3>& step,float reach,motion_statistics& stats,std::size_t count=max_draws+1)const
    {
        count=prefix_size(count);
        stats={};stats.candidates=count;stats.overflow=overflow_;
        std::vector<motion_match> result(count);
        if(overflow_||!std::isfinite(reach)||reach<=0)return result;
        for(float x:step)if(!std::isfinite(x))return result;
        std::vector<std::size_t> chosen(count,previous_.size());
        for(std::size_t c=0;c<count;++c)
        {
            const auto [candidate,distance]=find(current_[c],step,reach);
            if(candidate==previous_.size())continue;
            if(!(distance<reach)){++stats.distant;continue;}
            chosen[c]=candidate;result[c]={previous_[candidate].constants,distance};
        }
        // Of copies taking the same old range/bank only the closest survives.
        // Different split ranges are allowed to use the same constant bank.
        std::map<std::pair<std::size_t,std::uint32_t>,std::size_t> winners;
        for(std::size_t c=0;c<count;++c)
        {
            if(!result[c].previous)continue;
            const auto key=std::make_pair(chosen[c],current_[c].first);
            auto [it,inserted]=winners.emplace(key,c);
            if(inserted)continue;
            auto& winner=it->second;
            if(result[c].distance<result[winner].distance)
            {result[winner]={};winner=c;}
            else result[c]={};
            ++stats.duplicate;
        }
        for(const auto& value:result)if(value.previous)++stats.matched;
        return result;
    }
    // Donor estimator: coordinate-wise upper median of at most 1024 accepted
    // opaque correspondences. This convention still requires program validation.
    std::optional<std::array<float,3>> camera_step(const std::vector<motion_match>& matches)const
    {
        if(matches.size()>current_.size()||overflow_)return {};
        std::array<std::vector<float>,3> samples;
        for(std::size_t i=0;i<matches.size()&&samples[0].size()<1024;++i)
        {
            if(!matches[i].previous||current_[i].blended)continue;
            std::array<float,3> delta{};bool valid=true;
            for(unsigned a=0;a<3;++a)
            {
                delta[a]=matches[i].previous->values[(8+a)*4+3]-current_[i].position[a];
                if(!std::isfinite(delta[a]))valid=false;
            }
            if(valid)for(unsigned a=0;a<3;++a)samples[a].push_back(delta[a]);
        }
        if(samples[0].empty())return {};
        std::array<float,3> result{};
        for(unsigned a=0;a<3;++a)
        {auto mid=samples[a].begin()+samples[a].size()/2;std::nth_element(samples[a].begin(),mid,samples[a].end());result[a]=*mid;}
        return result;
    }
    // Only a complete scene replaces history; an explicit discontinuity clears
    // both frames. Copy-only batches may retain the last valid scene.
    void finish(bool scene,bool discontinuity=false,std::size_t count=max_draws+1)
    {
        count=prefix_size(count);
        if(discontinuity||overflow_){clear();return;}
        if(scene&&has_scene(count))
        {
            current_.resize(count);
            previous_=std::move(current_);
            std::stable_sort(previous_.begin(),previous_.end(),[](const auto& a,const auto& b){return a.identity<b.identity||(a.identity==b.identity&&a.first<b.first);});
        }
        reset_current();
    }
};
}
