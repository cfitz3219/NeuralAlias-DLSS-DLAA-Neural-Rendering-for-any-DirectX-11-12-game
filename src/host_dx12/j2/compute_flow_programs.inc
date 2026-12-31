// Shared pipeline construction adapted from j2_flow.cpp.
    const auto compile = [](const char* entry, ComPtr<ID3DBlob>& shader) {
        return compile_flow_shader(na::j2::kFlowShader, sizeof na::j2::kFlowShader - 1, "j2_flow", entry, shader);
    };
    ComPtr<ID3DBlob> cs_encode, cs_light, cs_accept, cs_measure, cs_cut_state, cs_cut_show, err;
    if (!compile("encode",cs_encode) || !compile("pair_light",cs_light) || !compile("accept",cs_accept))
        return false;
    // The camera-free programs. A failure here leaves the residual path above working: measured
    // motion is then unavailable and says so (Record, Frame::total).
    const bool camera_free =
        compile("measure",cs_measure) && compile("cut_state",cs_cut_state) && compile("cut_show",cs_cut_show);
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = kUav;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 4;
    ranges[1].OffsetInDescriptorsFromTableStart = kUav;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 2;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = sizeof(Constants)/4;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC smp{};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;
    smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd{};
    rd.NumParameters = 2;
    rd.pParameters = params;
    rd.NumStaticSamplers = 1;
    rd.pStaticSamplers = &smp;
    ComPtr<ID3DBlob> blob;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root))))
        return false;
    {   // Starts as many groups as a list asked for (flow_shaders.hpp ASK_ROW).
        D3D12_INDIRECT_ARGUMENT_DESC argument{};
        argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sd{};
        sd.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
        sd.NumArgumentDescs = 1;
        sd.pArgumentDescs = &argument;
        if (FAILED(g.device->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&g.start_asked)))) g.start_asked.Reset();
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g.root.Get();
    pd.CS = {cs_encode->GetBufferPointer(), cs_encode->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_encode)))) return false;
    pd.CS = {cs_light->GetBufferPointer(), cs_light->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_light)))) return false;
    pd.CS = {cs_accept->GetBufferPointer(), cs_accept->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_accept)))) return false;
    {
        // VARIANT: motion/residual-below-a-pixel. Without it the search's vector goes on as before.
        // All four programs or none.
        static const char* const entries[4] = {"refine_ask", "refine_tiles", "refine_join", "refine_settle"};
        ComPtr<ID3D12PipelineState>* const states[4] = {&g.pso_refine_ask, &g.pso_refine_tiles, &g.pso_refine_join, &g.pso_refine_settle};
        bool all = g.start_asked != nullptr;
        for (int i = 0; i < 4 && all; ++i) {
            ComPtr<ID3DBlob> cs;
            all = compile(entries[i], cs);
            if (all) {
                pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
                all = SUCCEEDED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(states[i]->ReleaseAndGetAddressOf())));
            }
        }
        if (!all) for (auto* state : states) state->Reset();
        // The finer residual written only where there is one (flow_shaders.hpp refine_hand): the residual picture is read
        // and written in one step, which a card must allow for its format. Both programs or neither; without them
        // accept writes every pixel as before (REFINE_WRITE).
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
        support.Format = DXGI_FORMAT_R32G32_FLOAT;
        bool hand = all && SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) &&
                    (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) && (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
        static const char* const hand_entries[2] = {"refine_hand_ask", "refine_hand"};
        ComPtr<ID3D12PipelineState>* const hand_states[2] = {&g.pso_refine_hand_ask, &g.pso_refine_hand};
        for (int k = 0; k < 2 && hand; ++k) {
            ComPtr<ID3DBlob> cs;
            hand = compile(hand_entries[k], cs);
            if (hand) {
                pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
                hand = SUCCEEDED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(hand_states[k]->ReleaseAndGetAddressOf())));
            }
        }
        if (!hand) for (auto* state : hand_states) state->Reset();
    }
    if (camera_free) {
        pd.CS = {cs_measure->GetBufferPointer(), cs_measure->GetBufferSize()};
        const bool a = SUCCEEDED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_measure)));
        pd.CS = {cs_cut_state->GetBufferPointer(), cs_cut_state->GetBufferSize()};
        const bool b = SUCCEEDED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_cut_state)));
        pd.CS = {cs_cut_show->GetBufferPointer(), cs_cut_show->GetBufferSize()};
        const bool c = SUCCEEDED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_cut_show)));
        if (!a || !b || !c) { g.pso_measure.Reset(); g.pso_cut_state.Reset(); g.pso_cut_show.Reset(); }
    }
    {
        // VARIANT: motion/still-means-still (flow_shaders.hpp same_sums, same_tiles, same_view, same_still). All or none: without them the
        // total field is handed on as measured.
        ComPtr<ID3DBlob> sums, tiles, view, still;
        if (g.pso_measure && compile("same_sums", sums) && compile("same_tiles", tiles) && compile("same_view", view) && compile("same_still", still)) {
            pd.CS = {sums->GetBufferPointer(), sums->GetBufferSize()};
            HRESULT made = g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_same_sums));
            pd.CS = {tiles->GetBufferPointer(), tiles->GetBufferSize()};
            if (SUCCEEDED(made)) made = g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_same_tiles));
            pd.CS = {view->GetBufferPointer(), view->GetBufferSize()};
            if (SUCCEEDED(made)) made = g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_same_view));
            if (SUCCEEDED(made)) {
                pd.CS = {still->GetBufferPointer(), still->GetBufferSize()};
                g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_same_still));
            }
        }
    }
    {
        ComPtr<ID3DBlob> tiles, regions;
        if (compile("still_tile", tiles) && compile("still_regions", regions)) {
            pd.CS = {tiles->GetBufferPointer(), tiles->GetBufferSize()};
            if (SUCCEEDED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_still_tile)))) {
                pd.CS = {regions->GetBufferPointer(), regions->GetBufferSize()};
                g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_still_regions));
            }
        }
    }
    {
        // VARIANT: motion/screen-fit (flow_shaders.hpp fit_sample / fit_accum / fit_solve). All three
        // programs or none: without them `measure` has no model to follow, and the j2screenfit line
        // says on=0.
        static const char* const entries[4] = {"fit_sample", "fit_accum", "fit_solve","fit_reduce"};
        ComPtr<ID3D12PipelineState>* const states[4] = {&g.pso_fit_sample, &g.pso_fit_accum, &g.pso_fit_solve,&g.pso_fit_reduce};
        bool all = camera_free && g.pso_measure;
        for (int i = 0; i < 4 && all; ++i) {
            ComPtr<ID3DBlob> cs;
            all = compile(entries[i],cs);
            if (all) {
                pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
                all = SUCCEEDED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(states[i]->ReleaseAndGetAddressOf())));
            }
        }
        if (!all) for (auto* state : states) state->Reset();
    }
    {
        // VARIANT: motion/neighbour-motion (flow_shaders.hpp nb_down / nb_anchor / nb_weight / nb_apply). All four
        // programs or none: without them the total field is what `measure` wrote, and the j2 line says nb=0.
        static const char* const entries[4] = {"nb_down", "nb_anchor", "nb_weight", "nb_apply"};
        ComPtr<ID3D12PipelineState>* const states[4] = {&g.pso_nb_down, &g.pso_nb_anchor, &g.pso_nb_weight, &g.pso_nb_apply};
        bool all = camera_free && g.pso_measure;
        for (int i = 0; i < 4 && all; ++i) {
            ComPtr<ID3DBlob> cs;
            all = compile(entries[i],cs);
            if (all) {
                pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
                all = SUCCEEDED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(states[i]->ReleaseAndGetAddressOf())));
            }
        }
        if (!all) for (auto* state : states) state->Reset();
    }
    {
        // VARIANT: flow/frame-candidates (flow_shaders.hpp kCandidateShader). All these programs or
        // none: without them the search's grid is used as it is, and the j2candidates line says on=0.
        static const char* const entries[9] = {"cand_clear", "cand_count", "cand_pick", "cand_ask", "cand_apply", "cand_settle_ask", "cand_settle", "cand_engine_in", "cand_engine_out"};
        ComPtr<ID3D12PipelineState>* const states[9] = {&g.pso_cand_clear, &g.pso_cand_count, &g.pso_cand_pick, &g.pso_cand_ask, &g.pso_cand_apply, &g.pso_cand_settle_ask, &g.pso_cand_settle, &g.pso_cand_engine_in, &g.pso_cand_engine_out};
        bool all = g.start_asked != nullptr;
        for (int i = 0; i < 9 && all; ++i) {
            ComPtr<ID3DBlob> cs;
            all = compile_flow_shader(na::j2::kCandidateShader, sizeof na::j2::kCandidateShader - 1, "j2_candidates", entries[i], cs);
            if (all) {
                pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
                all = SUCCEEDED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(states[i]->ReleaseAndGetAddressOf())));
            }
        }
        if (!all) for (auto* state : states) state->Reset();
    }
    return true;
