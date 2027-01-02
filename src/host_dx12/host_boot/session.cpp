#include "host_dx12/host_boot/session.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/diag/crash_note.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include <windows.h>
#include <atomic>
#include "host_dx12/fg/preset_profile.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include <cmath>
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/observe/pipelines_ahead.hpp"
#include "host_dx12/upscalers/ffx_intercept.hpp"
#include "host_dx12/upscalers/xess_intercept.hpp"
#include "host_dx12/scale/settings_read_hook.hpp"
#include <mutex>

namespace na::host {
namespace {
using ExitFn=void(WINAPI*)(UINT);
ExitFn original=nullptr;
using TerminateFn=BOOL(WINAPI*)(HANDLE,UINT);
TerminateFn original_terminate=nullptr;
std::atomic<bool> started{false},evidence{false},ready{false},save_pending{false},ending{false};
std::atomic<uint32_t> exit_code{0};
std::atomic<bool> clean_exit_hook{false};
HANDLE wake=nullptr,finished=nullptr;
std::mutex qualification;
void qualify_renderer(){
    std::lock_guard<std::mutex> lock(qualification);
    if(ready.load(std::memory_order_acquire) || ending.load(std::memory_order_acquire))return;
    diag::crash_note::MarkRendering(); // from here an exit that is not normal counts as a crash (diag/crash_note.hpp)
    settings::BeginRendererSession(clean_exit_hook.load());
    if (settings::SafeStart()) { diag::crumbs::SetEnabled(true); pipelines::Stop(); }
    settings::PublishRendererReady(); // recovery/settings precede the first NGX query
    ready.store(true,std::memory_order_release);
}
bool request_save(){
    if(ending.load())return false;
    if(ready.load() && !settings::CanPersist())return settings::SaveFromWorker(); // read-only: no disk writes
    save_pending.store(true);settings::SetSavePending();if(wake)SetEvent(wake);return true;
}
void end(uint32_t code){
    exit_code.store(code);ending.store(true);if(wake)SetEvent(wake);
    if(finished)WaitForSingleObject(finished,2000); // teardown only; never a live frame wait
}
void WINAPI Exit(UINT code){end(code);diag::crash_note::CleanExit();original(code);}
// Many games end themselves this way when the player quits, without ExitProcess: no error code and no fault before it is a
// normal end, not a crash, and the next start is not a careful one (switched off, with a message).
BOOL WINAPI Terminate(HANDLE process,UINT code){
    const bool self=process==GetCurrentProcess() || (process && GetProcessId(process)==GetCurrentProcessId());
    if(self && code==0 && !ending.load() && !diag::crash_note::FaultJustNow()){end(code);diag::crash_note::CleanExit();}
    return original_terminate(process,code);
}
}
void StartSession(){
    if(started.exchange(true))return;
    wake=CreateEventW(nullptr,FALSE,FALSE,nullptr);finished=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    settings::DeferForRenderer(&request_save);
    auto target=GetProcAddress(GetModuleHandleW(L"kernel32.dll"),"ExitProcess");
    if(target && hooking::BeginInstallWait("session clean exit")){
        if(hooking::PrepareHook(reinterpret_cast<void*>(target),reinterpret_cast<void*>(&Exit),reinterpret_cast<void**>(&original)))clean_exit_hook.store(hooking::CommitInstall());
        else hooking::AbandonInstall();
    }
    target=GetProcAddress(GetModuleHandleW(L"kernel32.dll"),"TerminateProcess");
    if(target && hooking::BeginInstallWait("session end by the game itself")){
        if(hooking::PrepareHook(reinterpret_cast<void*>(target),reinterpret_cast<void*>(&Terminate),reinterpret_cast<void**>(&original_terminate)))hooking::CommitInstall();
        else hooking::AbandonInstall();
    }
}
void RendererObserved(){
    if(started.load(std::memory_order_acquire) && !evidence.exchange(true,std::memory_order_acq_rel) && wake)SetEvent(wake);
}
bool SessionReady(){return ready.load(std::memory_order_acquire);}
bool CleanExitObserved(){return clean_exit_hook.load(std::memory_order_acquire);}
void RendererInitialized(){
    if(!started.load(std::memory_order_acquire))return;
    evidence.store(true,std::memory_order_release);
    // NGX initialization is a startup boundary, NOT a live frame callback.
    // Complete recovery here: waking the worker cannot order the game's very
    // next optimal-settings query. No driver/profile activation under this lock.
    qualify_renderer();
    if(wake)SetEvent(wake);
}
void RunSessionWorker(RendererReadyFn activate){
    // Keep the existing initialization worker for renderer election, journals
    // and queued settings. Helpers never receive real renderer evidence.
    bool activated=false;
    while(!ending.load(std::memory_order_acquire)){
        if(evidence.load(std::memory_order_acquire) && !ready.load())qualify_renderer();
        if(ready.load()){
            if(!activated){activated=true;if(activate)activate();}
            settings::FlushSessionFailure();
            if(save_pending.exchange(false))settings::SaveFromWorker();
        }
        if(wake)WaitForSingleObject(wake,250);else Sleep(250);
    }
    std::lock_guard<std::mutex> lock(qualification);
    if(ready.load()){
        if(save_pending.exchange(false))settings::SaveFromWorker();
        settings::EndSession(exit_code.load());
    }
    ready.store(false);if(finished)SetEvent(finished);
}
void StopSessionForTests(uint32_t code){end(code);}
void ActivateSavedRequests(const wchar_t* ini){
    const bool safe=settings::SafeStart();auto& st=settings::Get();
    pipelines::FirstFrame();
    if(settings::CanPersist())na::fg::preset::Initialize();
    if(!j2::SwitchedByPlayer())j2::SetPaused(safe); // a click in the first seconds counts
    if(j2::Configured()){
        // The menu's Texture mip bias choice (automatic = total -1). The old [j2] mip_bias key
        // chooses nothing: a legacy saved Off must not switch texture detail off.
        const float user=settings::DlaaMipBias(st);
        if(!safe)st.j2_mip_bias_x100.store(settings::DlaaMipBiasX100(st));
        float bias=safe?0.f:user;
        if(!safe&&j2::RenderSmall()){
            // Render-small: apply the mode's existing total live, including the
            // native sampler bias exactly once (overlay small_follow_mode).
            float wanted[4]={user,user,user,user};
            for(int m=1;m<=3;++m)wanted[m]=j2::SmallMipBias(user,static_cast<float>(scale::FractionForMode(m)));
            observe::SetSamplerMipLevelsWanted(wanted,4);
            bias=j2::SmallMipBias(user,present::RenderScale());
        }
        observe::SetSamplerMipBias(bias);
    }
    // Anisotropic filtering: automatic and live (twins of the game's objects), following the
    // shared detector for DX11 and DX12; a safe start keeps the game's own.
    observe::SetSamplerAfFollow(safe ? 0 : 2);
    if(GetPrivateProfileIntW(L"fsr",L"enabled",1,ini)==1)
        ffx::SetMode(settings::AddedUpscalingAllowed() && !safe && GetPrivateProfileIntW(L"fsr",L"replace",0,ini)==1?ffx::Mode::ReplaceWithDlss:ffx::Mode::Observe);
    if(GetPrivateProfileIntW(L"xess",L"enabled",1,ini)==1)
        xess::SetMode(settings::AddedUpscalingAllowed() && !safe && GetPrivateProfileIntW(L"xess",L"replace",0,ini)==1?xess::Mode::ReplaceWithDlss:xess::Mode::Observe);
    if(safe || !st.enabled.load())return;
    // Engine render-size setters run only after the user's Apply button.
    // Saved settings still participate in the game's own NGX query/create path.
}
}
