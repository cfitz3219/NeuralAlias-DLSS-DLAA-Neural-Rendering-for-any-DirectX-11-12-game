#include "host_dx12/gpu/recordings.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/nr/queue_trace.hpp"
#include <wrl/client.h>
#include <algorithm>
#include <functional>
#include <vector>
namespace na::recordings {
struct SubmissionPosition {
    std::atomic<uintptr_t> queue{0};
    std::atomic<uint64_t> order{0};
    std::atomic<uint64_t> frame{0};
    std::atomic<bool> tag_game_frame{false};
};
namespace {
namespace trace = na::nr::trace;
using Microsoft::WRL::ComPtr;
std::mutex mutex;
thread_local uint32_t internal=0;
struct Internal { Internal(){++internal;} ~Internal(){--internal;} };
std::atomic<uint32_t> records_count{0};
std::atomic<uint64_t> submission_sequence{0};
struct Recording {
    std::shared_ptr<SubmissionPosition> position=std::make_shared<SubmissionPosition>();
    std::shared_ptr<std::atomic<bool>> retired=std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> completed=std::make_shared<std::atomic<bool>>(false);
    ID3D12CommandList* list=nullptr;
    std::shared_ptr<std::atomic<bool>> valid;
    ComPtr<ID3D12Fence> fence;
    std::atomic<uint64_t> value{0};
    std::atomic<uint32_t> forwarding{0};
    std::atomic<bool> failed{false};
    std::atomic<uintptr_t> last_queue{0};
    std::mutex submission_mutex;
    std::vector<std::shared_ptr<void>> retained;
};
std::shared_ptr<Recording> recordings[64];
const GUID token_id={0x354fc040,0xe9a9,0x48cd,{0x8d,0xb1,0xe1,0x6a,0x4d,0x21,0x6c,0xb3}};
class Token final:public IUnknown {
public:
    explicit Token(const std::shared_ptr<Recording>& r):recording(r),valid(r->valid){}
    std::weak_ptr<Recording> recording;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** out) override {
        if(!out)return E_POINTER; *out=nullptr; if(id!=__uuidof(IUnknown))return E_NOINTERFACE;
        *out=this; AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override{return ++refs;}
    ULONG STDMETHODCALLTYPE Release() override{auto n=--refs;if(!n){Invalidate();delete this;}return n;}
    void Invalidate(){valid->store(false);}
private: std::atomic<ULONG> refs{1}; std::shared_ptr<std::atomic<bool>> valid;
};
void Collect() {
    for(auto& r:recordings) if(r && !r->valid->load() && !r->forwarding.load() && !r->failed &&
        (!r->value || (r->fence->GetCompletedValue()!=UINT64_MAX && r->fence->GetCompletedValue()>=r->value))) {
        r->completed->store(r->value.load()!=0,std::memory_order_release);
        r->retired->store(true,std::memory_order_release);
        r.reset(); records_count.fetch_sub(1);
    }
}
Recording* Track(ID3D12GraphicsCommandList* list,ID3D12Device* device) {
    for(auto& r:recordings) if(r && r->list==list && r->valid->load()) return r.get();
    for(auto& r:recordings) if(!r) {
        auto fresh=std::make_shared<Recording>();
        fresh->list=list; fresh->valid=std::make_shared<std::atomic<bool>>(true);
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fresh->fence))))return nullptr;
        auto* token=new Token(fresh); const auto hr=list->SetPrivateDataInterface(token_id,token); token->Release();
        if(FAILED(hr))return nullptr;
        r=std::move(fresh); records_count.fetch_add(1); return r.get();
    }
    return nullptr;
}
}
void Maintain() {
    if(internal)return;Internal guard;
    std::unique_lock<std::mutex> lock(mutex,std::try_to_lock);
    if(lock.owns_lock())Collect();
}
void Reset(ID3D12GraphicsCommandList* list) {
    IUnknown* raw=nullptr;UINT bytes=sizeof(raw);
    // Asked at every reset, and most lists carry no token: an answer, not a failure (so not SUCCEEDED, which logs one).
    if(list && list->GetPrivateData(token_id,&bytes,&raw)>=0 && raw){static_cast<Token*>(raw)->Invalidate();raw->Release();}
}
void RunsOnce(ID3D12GraphicsCommandList* list) {
    IUnknown* raw=nullptr;UINT bytes=sizeof(raw);
    if(!list || list->GetPrivateData(token_id,&bytes,&raw)<0 || !raw)return;
    auto* token=static_cast<Token*>(raw);
    if(const auto r=token->recording.lock();r && r->value.load() && !r->failed.load())token->Invalidate();
    raw->Release();
}
RecordingLease RetainRecording(ID3D12GraphicsCommandList* list,std::shared_ptr<void> payload, bool tag_game_frame) {
    RecordingLease lease;
    if(!list || !payload)return lease;
    ComPtr<ID3D12Device> device;
    if(FAILED(list->GetDevice(IID_PPV_ARGS(&device))))return lease;
    std::lock_guard<std::mutex> lock(mutex);Collect();
    auto* r=Track(list,device.Get());if(!r)return lease;
    if (tag_game_frame) r->position->tag_game_frame.store(true, std::memory_order_release);
    if(std::find(r->retained.begin(),r->retained.end(),payload)==r->retained.end())r->retained.push_back(std::move(payload));
    for(const auto& entry:recordings)if(entry.get()==r){lease.record_=entry;lease.retired_=r->retired;lease.completed_=r->completed;lease.position_=r->position;break;}
    return lease;
}
bool RecordingLease::Ready(ID3D12CommandQueue* consumer) const {
    if(!consumer)return false;
    auto record=record_.lock();
    if(!record)return completed_ && completed_->load(std::memory_order_acquire);
    const auto& r=*static_cast<const Recording*>(record.get());
    // Do not race a second submission or treat recording as submission.
    if(r.forwarding.load() || r.failed.load())return false;
    const auto value=r.value.load();if(!value)return false;
    if(r.last_queue.load()==reinterpret_cast<uintptr_t>(consumer))return true;
    const auto done=r.fence->GetCompletedValue();
    return done!=UINT64_MAX && done>=value && !r.forwarding.load();
}
bool RecordingLease::Retired() const {
    return retired_ && retired_->load(std::memory_order_acquire);
}
bool RecordingLease::Completed() const {
    if(Retired())return true; // discarded recordings have no remaining GPU use
    auto record=record_.lock();
    if(!record)return completed_&&completed_->load(std::memory_order_acquire);
    const auto& r=*static_cast<const Recording*>(record.get());
    if(r.forwarding.load(std::memory_order_acquire)||r.failed.load(std::memory_order_acquire))return false;
    const auto value=r.value.load(std::memory_order_acquire);if(!value)return false;
    const auto done=r.fence->GetCompletedValue();
    return done!=UINT64_MAX&&done>=value&&!r.forwarding.load(std::memory_order_acquire)&&r.value.load(std::memory_order_acquire)==value;
}
bool RecordingLease::Ran() const {
    return Completed() && (!Retired() || (completed_ && completed_->load(std::memory_order_acquire)));
}
bool RecordingLease::SameRecording(const RecordingLease& other) const {
    return retired_ && retired_==other.retired_;
}
uint32_t RecordingLease::Submissions() const {
    auto record=record_.lock();
    if(!record)return 0;
    const auto value=static_cast<const Recording*>(record.get())->value.load(std::memory_order_acquire);
    return value>0xffffffffull?0xffffffffu:static_cast<uint32_t>(value);
}
uint64_t RecordingLease::SubmissionOrder(ID3D12CommandQueue* consumer) const {
    if(!position_ || !Ready(consumer))return 0;
    const auto order=position_->order.load(std::memory_order_acquire);
    if(position_->queue.load(std::memory_order_acquire)!=reinterpret_cast<uintptr_t>(consumer) || !Ready(consumer))return 0;
    return order;
}
uint64_t RecordingLease::SingleSubmissionFrame() const {
    return Retired() && position_ && completed_->load(std::memory_order_acquire)
        ? position_->frame.load(std::memory_order_acquire) : 0;
}
void TraceGpuProgress(){
    std::unique_lock<std::mutex> lock(mutex,std::try_to_lock);
    if(!lock.owns_lock()){trace::Record("nr_progress_busy",nullptr);return;}
    for(const auto& r:recordings)if(r){
        trace::Record("nr_gpu_progress",reinterpret_cast<void*>(r->last_queue.load()),r->fence.Get(),r->value.load(),r->fence->GetCompletedValue());
        trace::Record("nr_recording",reinterpret_cast<void*>(r->last_queue.load()),r->list,r->valid->load(),r->forwarding.load());
    }
}
Submission::Submission(ID3D12CommandQueue* q,UINT n,ID3D12CommandList* const* lists) {
    if(internal || !records_count.load())return;
    for(UINT i=0;i<n;++i) {
        IUnknown* raw=nullptr;UINT bytes=sizeof(raw);
        if(lists[i] && SUCCEEDED(lists[i]->GetPrivateData(token_id,&bytes,&raw)) && raw) {
            auto r=static_cast<Token*>(raw)->recording.lock();raw->Release();
            if(r && r->valid->load()) {
                auto at=std::find(records_,records_+count_,r);
                if(at!=records_+count_)std::rotate(at,at+1,records_+count_); // last execution wins
                else if(count_<64)records_[count_++]=r;
            }
        }
    }
    if(!count_)return; // the game's ordinary submissions never take a lock
    // Lock in pointer order to avoid deadlock, but preserve the game's actual
    // batch order for consumers selecting the last scene writer.
    std::shared_ptr<void> original[64];
    std::copy(records_,records_+count_,original);
    std::sort(records_,records_+count_,[](const auto& a,const auto& b){return std::less<const void*>{}(a.get(),b.get());});
    for(uint32_t i=0;i<count_;++i)ordinals_[i]=uint32_t(std::find(original,original+count_,records_[i])-original);
    ++internal;entered_=true;queue_=q;
    for(uint32_t i=0;i<count_;++i){auto& r=*static_cast<Recording*>(records_[i].get());
        r.forwarding.fetch_add(1);locks_[i]=std::unique_lock<std::mutex>(r.submission_mutex);}
}
Submission::~Submission() {
    if(!queue_)return;
    // J2's observed Execute scope serializes forwards on this queue. These
    // numbers compare same-queue submissions only, never different queues.
    const auto base=submission_sequence.fetch_add(count_,std::memory_order_relaxed)+1;
    for(uint32_t i=0;i<count_;++i){auto& r=*static_cast<Recording*>(records_[i].get());
        r.last_queue.store(reinterpret_cast<uintptr_t>(queue_));
        if(FAILED(queue_->Signal(r.fence.Get(),++r.value)))r.failed.store(true);
        else {
            r.position->queue.store(reinterpret_cast<uintptr_t>(queue_),std::memory_order_relaxed);
            if (r.position->tag_game_frame.load(std::memory_order_acquire))
                r.position->frame.store(r.value.load() == 1 ? na::eventlog::Frame() + 1 : 0,
                                        std::memory_order_relaxed);
            r.position->order.store(base+ordinals_[i],std::memory_order_release);
        }
        trace::Record("nr_receipt",queue_,r.fence.Get(),r.value.load(),r.fence->GetCompletedValue());
        r.forwarding.fetch_sub(1);
        locks_[i].unlock(); // before the shared Recording owner can be destroyed
    }
    if(entered_)--internal;
}
}
