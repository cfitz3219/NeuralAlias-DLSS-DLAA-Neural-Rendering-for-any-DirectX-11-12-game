#include "test_support.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/capture/referee_route_a.hpp"
#include "host_dx12/overlay/glass/glass_bridge.hpp"
#include "host_dx12/adapters/mode_control.hpp"
#include "host_dx12/motion/live_flow.hpp"
#include "host_dx12/overlay/route_a_panel.hpp"
#include "host_dx12/overlay/menu.hpp"
#include "host_dx12/overlay/na_style.hpp"
#include "host_dx12/overlay/sharpness_preview.hpp"
#include "host_dx12/fg/preset_profile.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/observe/producers.hpp"
int main() {
    na::fg::preset::AnisoOverride af;
    af.available=true;af.start_known=true;af.start_selector=1;af.selector=0;af.level=1;
    CHECK(af.ForcedThisRun()&&!af.ForcedNow()&&!af.Limits(16));
    af.selector=1;CHECK(af.ForcedNow()&&af.Limits(16));
    af.selector=2;af.start_selector=2;CHECK(!af.ForcedNow()&&!af.ForcedThisRun());
    af.selector=1;af.available=false;CHECK(!af.ForcedNow()&&!af.Limits(16));
    na::mode::Request saved;
    CHECK(na::mode::BuildSavedRequest(2,13,3440,1440,saved));
    CHECK(saved.render_w==2000 && saved.render_h==840 && saved.unreal_percent==58.f);
    CHECK(na::mode::BuildSavedRequest(0,13,3440,1440,saved) && saved.render_w==3440 && saved.render_h==1440);
    CHECK(!na::mode::BuildSavedRequest(99,13,3440,1440,saved));
    auto& st=na::settings::Get();
    CHECK(!st.donut_tone && !st.donut_bloom && !st.xegtao_enabled);
    st.motion_enabled=0; st.nr_paper_white=200; st.dlss_mode=4; st.fg_preset=3;
    auto ms=na::motion::GetStats();
    std::printf("motion requested=0 observed=%u\n",ms.enabled);
    CHECK(ms.enabled==0);
    ImGui::CreateContext();
    auto& io=ImGui::GetIO(); io.DisplaySize={3440,1440}; io.DeltaTime=1.f/60;
    io.IniFilename=nullptr;
    na::ui::LoadFonts();
    const auto& faces = na::ui::Cfg();
    CHECK(faces.body && faces.display && faces.title);
    CHECK(strcmp(faces.body->GetDebugName(), "Poise Regular") == 0);
    CHECK(strcmp(faces.display->GetDebugName(), "Poise Light") == 0);
    CHECK(strcmp(faces.title->GetDebugName(), "Poise Medium") == 0);
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    na::ui::ApplyStyle();
    {
        na::ui::SharpnessPreview preview;
        int sharp = 45;
        auto frame = [&](float x, bool down, bool reopen = false) {
            io.AddMousePosEvent(x, 62);
            io.AddMouseButtonEvent(ImGuiMouseButton_Left, down);
            ImGui::NewFrame();
            preview.BeginFrame(reopen);
            ImGui::SetNextWindowPos({10, 10}); ImGui::SetNextWindowSize({500, 200});
            ImGui::Begin("Preview test", nullptr, ImGuiWindowFlags_NoTitleBar);
            ImGui::SetCursorScreenPos({50, 50});
            ImGui::SetNextItemWidth(240);
            ImGui::SliderInt("##sharp", &sharp, 0, 100);
            preview.ObserveSlider();
            na::ui::DrawSharpnessTrack(sharp, preview.opacity < .95f);
            ImGui::End(); ImGui::Render();
        };
        frame(100, false, true);
        for (int i = 0; i < 5; ++i) { frame(100, true); frame(100, false); }
        CHECK(preview.opacity == 1.f);
        frame(100, true);
        for (int i = 0; i < 35; ++i) frame(190, true);
        CHECK(preview.inspecting && preview.opacity < .01f && sharp > 50);
        const ImVec2 anchor = preview.lo;
        frame(190, false);
        for (int i = 0; i < 4; ++i) { frame(160, true); frame(160, false); }
        CHECK(preview.opacity < .01f && preview.lo.x == anchor.x && preview.lo.y == anchor.y);
        for (int i = 0; i < 12; ++i) frame(330, false);
        frame(160, false);
        CHECK(preview.inspecting);
        frame(330, true);
        CHECK(preview.dismiss_press && preview.opacity == 1.f);
        frame(330, false);
        CHECK(!preview.dismiss_press);
        frame(110, true);
        for (int i = 0; i < 35; ++i) frame(200, true);
        frame(200, false);
        for (int i = 0; i < 60; ++i) frame(350, false);
        CHECK(!preview.inspecting && preview.opacity == 1.f);
        frame(150, false, true);
        CHECK(!preview.inspecting && preview.pressed_at < 0);
    }
    na::overlay::RegisterRouteAMenu();
    CHECK(na::menu::kPageCount==5);
    CHECK(!strcmp(na::menu::PageName(na::menu::Page::Experimental),"Experimental"));
    int experimental=0;
    for(int i=0;i<na::menu::Count();++i){
        const auto* section=na::menu::At(i);
        if(!strcmp(section->title,"XeGTAO (Ambient Occlusion)") || !strcmp(section->title,"Lighting")){
            CHECK(na::menu::ResolvePage(*section)==(!strcmp(section->title,"XeGTAO (Ambient Occlusion)")?na::menu::Page::Enhancements:na::menu::Page::Experimental));++experimental;
        }
    }
    CHECK(experimental==2);
    // Draw the real DLAA enhancements too, including the large automatic total.
    na::j2::SetEnabled(true);na::observe::SetSamplerMipBiasLive(-1.f);
    for(auto page:na::menu::kPages) {
        na::menu::SetCurrentPage(page);CHECK(na::menu::CurrentPage()==page);
        std::printf("drawing page %s\n",na::menu::PageName(page)); std::fflush(stdout);
        ImGui::NewFrame(); ImGui::SetNextWindowSize({1400,800}); ImGui::Begin("NeuralAlias");
        na::menu::DrawPage(page,true);
        ImGui::End(); ImGui::Render();
    }
    // Live-DLAA-only games must expose the same pages without Route A registration.
    na::menu::Clear();na::overlay::RegisterLiveDlaaMenu();int effects=0;
    for(int i=0;i<na::menu::Count();++i){const auto* section=na::menu::At(i);
        if(!strcmp(section->title,"XeGTAO (Ambient Occlusion)")){CHECK(section->page==na::menu::Page::Enhancements);++effects;}
        if(!strcmp(section->title,"Lighting")||!strcmp(section->title,"GPU infrastructure")){CHECK(section->page==na::menu::Page::Experimental);++effects;}
    }
    CHECK(effects==3);
    na::j2::SetEnabled(false);
    {
        namespace native = na::referee::route_a;
        native::Configure(L"");
        st.j2_texture_detail_x100.store(na::settings::kTextureDetailAuto);
        CHECK(native::LodBiasX100({1920,1080,1920,1080}) == -100);
        CHECK(native::LodBiasX100({1280,720,1920,1080}) == -158);
        CHECK(native::LodBiasX100({960,540,1920,1080}) == -200);
        st.j2_texture_detail_x100.store(-50);
        CHECK(native::LodBiasX100({1280,720,1920,1080}) == -50);
        na::glass::Snapshot glass;
        CHECK(na::glass::Applies());
        na::glass::FillSnapshot(glass, "Native DLSS fixture");
        CHECK(glass.native_dlss && glass.levels.size() == 5);
        CHECK(glass.nr_offered && !glass.nr_can && !glass.lod_can);
        CHECK(glass.state == na::glass::StateKind::Preparing && !glass.levels[0].offered);
        na::glass::HostActions(nullptr, nullptr).set_enabled(false);
        na::glass::FillSnapshot(glass, "Native DLSS fixture");
        CHECK(!glass.enabled && glass.word == "Off");
        test::Device d;
        if (test::CreateDevice(d)) {
            test::ComPtr<ID3D12CommandAllocator> allocator;
            test::ComPtr<ID3D12GraphicsCommandList> list;
            test::ComPtr<ID3D12CommandQueue> queue;
            D3D12_COMMAND_QUEUE_DESC queue_desc{};
            REQUIRE(SUCCEEDED(d.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
            REQUIRE(SUCCEEDED(d.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
            REQUIRE(SUCCEEDED(d.device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))));
            auto color = test::CreateTexture(d.device.Get(), 320, 180, DXGI_FORMAT_R8G8B8A8_UNORM,
                                             D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
            auto output = test::CreateTexture(d.device.Get(), 640, 360, DXGI_FORMAT_R8G8B8A8_UNORM,
                                              D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
            REQUIRE(color && output);
            native::Evaluated eval;
            eval.feature = 1;
            eval.color = color.Get();
            eval.output = output.Get();
            eval.render_w = 320; eval.render_h = 180; eval.output_w = 640; eval.output_h = 360;
            int chain = 0;
            auto present = [&] {
                na::referee::gpu::Presentation receipt{0, &chain};
                native::OnPresent(receipt);
            };
            REQUIRE(SUCCEEDED(list->Close()));
            native::OnEvaluated(list.Get(), eval);
            present();
            CHECK(!native::LastPicture()); // recorded only
            native::OnEvaluated(list.Get(), eval);
            native::OnReset(list.Get());
            ID3D12CommandList* lists[] = {list.Get()};
            native::OnExecuted(queue.Get(), 1, lists);
            present();
            CHECK(!native::LastPicture()); // abandoned recording
            native::OnEvaluated(list.Get(), eval);
            queue->ExecuteCommandLists(1, lists);
            native::OnExecuted(queue.Get(), 1, lists);
            present();
            CHECK(native::LastPicture().output_w == 640 && native::LastPicture().render_w == 320);
            st.enabled.store(1);
            na::glass::FillSnapshot(glass, "Native DLSS fixture");
            CHECK(glass.word == "Upscaled" && glass.reason.find("320x180 to 640x360") != std::string::npos);
        }
    }
    na::observe::SetProcessExiting();
    ImGui::DestroyContext();
    return test::finish("route_a_menu_test");
}

