#pragma once
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/diag/gpu_timing.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/observe/small_cover.hpp"

namespace na::overlay {
// Reused from the 9853a49, independently qualified on the 6f baseline.
// Only our private completion bookkeeping is host work. The actual game
// submission and subscriber callbacks stay outside these scopes.
inline void BeforeGameSubmission(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    const na::observe::HostWorkScope host;
    na::dlss::BeforeExecute(q,n,lists);
}
inline void AfterGameSubmission(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    const na::observe::HostWorkScope host;
    na::gputime::OnExecuted(q,n,lists);
    na::smallcover::OnExecuted(q,n,lists);
    na::dlss::OnExecuted(q,n,lists);
}
}
