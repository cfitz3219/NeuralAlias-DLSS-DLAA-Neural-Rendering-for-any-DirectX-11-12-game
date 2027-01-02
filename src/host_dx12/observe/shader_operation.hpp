#pragma once
#include <cstdint>
#include <memory>
struct ID3D12GraphicsCommandList;
namespace na::observe {
enum class ShaderKind { Draw, DrawIndexed, Dispatch };
struct ShaderCall {
    ShaderKind kind = ShaderKind::Dispatch;
    // A draw-only ExecuteIndirect uses the same immutable graphics bindings.
    // Its GPU argument/count buffers remain the native API's responsibility;
    // args[] must not be interpreted as editable draw counts in this case.
    bool indirect = false;
    // Native arguments in API order (BaseVertexLocation remains signed).
    int64_t args[5]{};
};
enum class ShaderAction { Forward, Replaced };
struct ShaderScope {
    ShaderAction action = ShaderAction::Forward;
    std::shared_ptr<void> state;
    // Exact outer operation context survives nested runtime-internal calls.
    // No allocation: the provider supplies its already-retained recording owner.
    std::shared_ptr<void> context;
    void* opaque=nullptr;
    uint64_t list_id=0,recording=0;
};
class ShaderOperationHook {
public:
    virtual ~ShaderOperationHook() = default;
    // No observer locks held; runs in HostWorkScope. Modify forwarded counts or
    // bind prepared owned state. Replaced means the COMPLETE valid output has
    // already been recorded. Otherwise forward exactly once. A failed attempt
    // must restore its changes before returning Forward.
    virtual ShaderScope Before(ID3D12GraphicsCommandList*, ShaderCall&) noexcept = 0;
    // Called in reverse order for every hook whose Before ran, including the
    // replacing hook. Restore game state here, even if registration changed in
    // Before. This CPU scope does NOT replace recording/submission GPU leases.
    virtual void After(ID3D12GraphicsCommandList*, const ShaderCall&, ShaderScope&) noexcept = 0;
    // Asked on the recording thread for each draw that follows one this hook left alone, with nothing set on the list in
    // between: true = Before would again do nothing. `pipeline` = the bound pipeline's registry id. No lock, no locked
    // instruction: the answer comes behind the driver's own writes (observe/producers.cpp, dx12-draw-runs).
    virtual bool IdleForDraw(uint64_t) noexcept { return false; }
    // Same recording lane, before the native Close. A reduced scene can return
    // current dependencies to native allocations before another list consumes
    // them. Runs without registry locks, under HostWorkScope.
    virtual void Closing(ID3D12GraphicsCommandList*) noexcept {}
    virtual void NativeBoundary(ID3D12GraphicsCommandList*) noexcept {}
    // An indirect call or a bundle is about to be recorded: what it draws is not known, only where it would go.
    virtual void Unseen(ID3D12GraphicsCommandList*) noexcept {}
    // The game clears a depth picture (observer id), before and after its call.
    virtual void DepthClearing(ID3D12GraphicsCommandList*, uint64_t /*depth*/, uint32_t /*D3D12_CLEAR_FLAGS*/, bool /*before*/) noexcept {}
    // A render pass about to begin (BeginRenderPass), before it is passed on: the last point where copies and
    // dispatches may be recorded ahead of it (none are allowed inside). Same lane and scope as NativeBoundary.
    struct RenderPassStart {
        uint64_t rt[8]{};          // the colour attachments' resources (observer ids)
        uint32_t access[8]{};      // their D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE
        uint32_t n = 0;
        uint64_t ds = 0;           // the depth attachment's resource, 0 without one
        bool continues = false;    // it resumes a suspended pass or is suspended at its end: no other work may stand between its parts
        bool preserve[8]{};        // set by the hook: attachment i keeps its contents (a DISCARD at the start becomes a
                                   // PRESERVE, one valid outcome of a discard; any other access is left as it is)
    };
    virtual void BeforeRenderPass(ID3D12GraphicsCommandList*, RenderPassStart&) noexcept {}
    // That render pass has ended (after the game's EndRenderPass): copies and dispatches are allowed again. Not called
    // for a pass that `continues`.
    virtual void AfterRenderPass(ID3D12GraphicsCommandList*) noexcept {}
};
// Reconstruction first; Bindings only if forwarding remains necessary (no owner now). Two explicit lanes let
// independent owners share the existing host hook rather than patching the same draw/dispatch function twice.
enum class ShaderLane { Reconstruction = 0, Bindings = 1 };
void SetShaderOperationHook(ShaderLane lane, std::shared_ptr<ShaderOperationHook> hook);
} // namespace na::observe
