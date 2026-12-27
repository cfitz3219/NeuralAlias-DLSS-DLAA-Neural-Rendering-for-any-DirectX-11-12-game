#include "scoped_bindings.hpp"
#include "host_dx12/observe/producers.hpp"
#include <algorithm>
#include <cstdio>
namespace na::scale {
bool ShaderDescriptorArena::Allocate(ID3D12Device* device,UINT count,Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>& heap,UINT& first,std::string* error){
    if(!device||!count||count>capacity_){if(error)*error="Invalid private descriptor allocation size.";return false;}
    const na::observe::HostWorkScope host;std::lock_guard<std::mutex> lock(mutex_);
    if(!current_.heap||count>current_.capacity-current_.used){
        Block block;block.capacity=capacity_;
        const bool visible=type_==D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV||type_==D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        const D3D12_DESCRIPTOR_HEAP_DESC desc{type_,block.capacity,visible?D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE:D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        const auto result=device->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&block.heap));
        if(FAILED(result)){++stats_.failures;stats_.last_hr=unsigned(result);
            if(error){static const char* names[]={"shader","sampler","RTV","DSV"};char text[200];
                std::snprintf(text,sizeof text,"Private %s descriptor heap allocation failed (0x%08X; %u requested, %u capacity, %llu heaps made).",
                    names[unsigned(type_)&3],unsigned(result),count,block.capacity,(unsigned long long)stats_.heaps);*error=text;}return false;}
        current_=std::move(block);++stats_.heaps;}
    heap=current_.heap;first=current_.used;current_.used+=count;stats_.descriptors+=count;return true;
}
std::shared_ptr<const ShaderDescriptorArena::Slice> ShaderDescriptorArena::Find(const std::vector<uint8_t>& content){
    std::lock_guard<std::mutex> lock(mutex_);const auto found=shared_.find(content);if(found==shared_.end())return {};
    auto slice=found->second.lock();if(!slice){shared_.erase(found);return {};}++stats_.shared_hits;return slice;
}
void ShaderDescriptorArena::Remember(const std::vector<uint8_t>& content,const std::shared_ptr<const Slice>& slice){
    std::lock_guard<std::mutex> lock(mutex_);
    if(shared_.size()>=65536)for(auto i=shared_.begin();i!=shared_.end();)i=i->second.expired()?shared_.erase(i):std::next(i);
    shared_[content]=slice;
}
ShaderDescriptorArena::Stats ShaderDescriptorArena::GetStats(){std::lock_guard<std::mutex> lock(mutex_);return stats_;}
namespace {
template<class T>void bytes_of(std::vector<uint8_t>& out,const T& value){const auto* p=reinterpret_cast<const uint8_t*>(&value);out.insert(out.end(),p,p+sizeof value);}
// Byte-identical descriptor contents: kind, retained resource identities,
// typed view description, and for patched CBVs the private buffer address.
// Each plan retains its own resources, so a live slice's pointers cannot be reused.
std::vector<uint8_t> table_content(const BindingSpec& s){
    std::vector<uint8_t> key;key.reserve(s.views.size()*64);
    for(const auto& v:s.views){bytes_of(key,uint32_t(v.kind));bytes_of(key,uint8_t(v.default_view));
        bytes_of(key,uintptr_t(v.resource.Get()));bytes_of(key,uintptr_t(v.counter.Get()));
        if(v.kind==ShaderView::Kind::PatchedCbv){if(v.constant<s.constants.size()&&s.constants[v.constant].buffer){
                bytes_of(key,s.constants[v.constant].buffer->Address());bytes_of(key,uint64_t(s.constants[v.constant].buffer->Bytes()));}}
        else if(v.kind==ShaderView::Kind::NativeCbv)bytes_of(key,v.cbv);
        else if(v.kind==ShaderView::Kind::Srv){if(!v.default_view)bytes_of(key,v.srv);}
        else if(!v.default_view)bytes_of(key,v.uav);}
    return key;
}
}
std::shared_ptr<const PreparedBindings> PreparedBindings::Create(ID3D12Device* device, BindingSpec spec, std::string& error)
{
    error.clear();
    const auto fail = [&](const char* why) -> std::shared_ptr<const PreparedBindings> { error = why; return {}; };
    if (!device || !spec.root || spec.views.size() > 4096 ||
        spec.viewports.size() > 16 || spec.scissors.size() > 16) return fail("incomplete operation bindings");
    auto p = std::shared_ptr<PreparedBindings>(new PreparedBindings);
    p->spec_ = std::move(spec); const auto& s = p->spec_;
    if (s.views.empty() != s.tables.empty()) return fail("private heap and table bindings must be supplied together");
    for (const auto& t : s.tables) {
        if (t.param >= 64 || t.first >= s.views.size() || (p->tables_mask_ & (uint64_t(1) << t.param)))
            return fail("invalid or duplicate private table binding");
        p->tables_mask_ |= uint64_t(1) << t.param;
    }
    for (size_t i = 0; i < s.constants.size(); ++i) {
        if (!s.constants[i].buffer) return fail("missing prepared constant buffer");
        for (size_t j = 0; j < i; ++j) if (s.constants[i].buffer == s.constants[j].buffer)
            return fail("duplicate GPU copy of one constant buffer in the same scope");
    }
    for (const auto& c : s.root_cbvs) {
        if (c.param >= 64 || c.constant >= s.constants.size() || (p->cbv_mask_ & (uint64_t(1) << c.param)) ||
            (p->tables_mask_ & (uint64_t(1) << c.param))) return fail("invalid root constant-buffer binding");
        p->cbv_mask_ |= uint64_t(1) << c.param;
    }
    for (const auto& v : s.viewports) { D3D12_VIEWPORT scaled;
        if (!ScaleViewport(v, s.native_extent, s.render_extent, scaled)) return fail("invalid operation viewport");
        p->viewports_.push_back(scaled);
    }
    for (const auto& r : s.scissors) { D3D12_RECT scaled;
        if (!ScaleScissor(r, s.native_extent, s.render_extent, scaled)) return fail("invalid operation scissor");
        p->scissors_.push_back(scaled);
    }
    if (!s.views.empty()) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, static_cast<UINT>(s.views.size()), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        p->increment_ = device->GetDescriptorHandleIncrementSize(hd.Type);
        std::vector<uint8_t> content;
        if(s.descriptors){
            for (const auto& v : s.views) if (v.kind == ShaderView::Kind::PatchedCbv && v.constant >= s.constants.size()) return fail("invalid table constant-buffer index");
            content=table_content(s);
            if(auto shared=s.descriptors->Find(content)){p->shared_views_=shared;p->views_=shared->heap;p->views_first_=shared->first;}
        }
        if(!p->views_){
        if(s.descriptors){if(!s.descriptors->Allocate(device,hd.NumDescriptors,p->views_,p->views_first_,&error))return {};}
        else { const auto hr=device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&p->views_)); if (FAILED(hr)) { char t[96]; std::snprintf(t,sizeof t,"private shader descriptor heap failed (0x%08X)",unsigned(hr)); return fail(t);} }
        auto cpu = p->views_->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr+=SIZE_T(p->views_first_)*p->increment_;
        for (const auto& v : s.views) {
            if (v.kind == ShaderView::Kind::PatchedCbv) {
                if (v.constant >= s.constants.size()) return fail("invalid table constant-buffer index");
                const auto& c = s.constants[v.constant].buffer;
                D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{c->Address(), (c->Bytes() + 255u) & ~255u};
                device->CreateConstantBufferView(&cbv, cpu);
            } else if (v.kind == ShaderView::Kind::NativeCbv) device->CreateConstantBufferView(&v.cbv, cpu);
            else if (v.kind == ShaderView::Kind::Srv) device->CreateShaderResourceView(v.resource.Get(), v.default_view ? nullptr : &v.srv, cpu);
            else device->CreateUnorderedAccessView(v.resource.Get(), v.counter.Get(), v.default_view ? nullptr : &v.uav, cpu);
            cpu.ptr += p->increment_;
        }
        if(s.descriptors){auto slice=std::make_shared<ShaderDescriptorArena::Slice>();slice->heap=p->views_;slice->first=p->views_first_;slice->count=hd.NumDescriptors;
            p->shared_views_=slice;s.descriptors->Remember(content,slice);}
        }
    }
    return p;
}
} // namespace na::scale
