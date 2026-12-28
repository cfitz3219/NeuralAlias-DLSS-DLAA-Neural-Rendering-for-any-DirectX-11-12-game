// The host bootstrap that every proxy DLL shares.
//
// Activation is ini-gated: `<ini_name>` next to
// the DLL with `[host] enabled=1`. Without it the proxy stays a pure
// forwarder with zero hooks. A startup import always waits for a successful
// DXGI factory before spawning the init thread: pin the module, hooking core,
// settings, overlay scale/fonts, adapter prepare, overlay Start (which owns
// the swap-chain/queue hooks and the discovery thread), adapter start.
#pragma once

#include <windows.h>

#include <cstdint>

namespace na::host {

// Arms or starts host initialization according to the application's profile.
// Direct callers run after application startup and have no proxy export to call.
enum class Bootstrap { Direct, StartupImport, DynamicLoad };
bool StartFromIni(HMODULE self, const wchar_t* ini_name, const char* default_tag,
                  Bootstrap bootstrap = Bootstrap::Direct);
bool FactoryStartupDeferred();
void StartAfterFactory();
// DLL_PROCESS_DETACH at process exit (lpReserved != nullptr), before the CRT destroys
// statics: late D3D12 releases from exit-time destructors must not touch observe's tables.
void NotifyProcessExit();

struct Status {
    uint32_t host_enabled;    // ini said enabled=1
    uint32_t host_started;    // core attachment succeeded
    uint32_t early_gate_expired; // early queue capture not guaranteed; late attachment remains active
    uint32_t init_complete;   // menu/adapters/logger startup done; worker continues session/save service
    uint32_t adapter_prepared;
    uint32_t adapter_started;
    char adapter_name[32];
    char tag[32];
    char error[96];
};
Status GetStatus();

// G3-03: called by the proxy's DXGI factory exports before forwarding. With
// [observe] producers=1 (early_install defaults to 1), a caller other than the
// init thread waits up to 3 s until producer installation was attempted, so
// early swap-chain queue bindings are captured as well as producer objects.
void WaitForObserveInstall();

// The bridge's private device bootstrap can call back into our DXGI exports.
// Like the host installer, it must not wait on the game-facing factory gate.
class InternalFactoryScope {
public:
    InternalFactoryScope();
    ~InternalFactoryScope();
    InternalFactoryScope(const InternalFactoryScope&) = delete;
    InternalFactoryScope& operator=(const InternalFactoryScope&) = delete;
};

// Device creation nested in our own graphics setup belongs to the runtime,
// not the game's renderer. The 11on12 hook must forward it unchanged too.
bool IsInternalGraphicsCall();

} // namespace na::host
