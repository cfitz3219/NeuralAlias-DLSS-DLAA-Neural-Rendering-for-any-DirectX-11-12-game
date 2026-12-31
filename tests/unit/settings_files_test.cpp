// Settings files saved by earlier versions, read by this one through the program's own loading and saving. Windows only.
// The files lie in a folder of their own (%LOCALAPPDATA%\NeuralAlias\unit-test-<pid>), which goes away afterwards.
#include "test_support.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/overlay/screen_sync.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
using namespace na::settings;
namespace fs = std::filesystem;

namespace {
void Write(const fs::path& p, const std::string& text) { std::ofstream(p, std::ios::binary) << text; }
std::string Read(const fs::path& p) { std::ifstream in(p, std::ios::binary); return {std::istreambuf_iterator<char>(in), {}}; }
Settings& Loaded(const std::string& file)
{
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, UserIniPath()); // Windows keeps ini files in memory
    Write(UserIniPath(), file);
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, UserIniPath());
    Load();
    BindFrameGenerationToGame(L"steam-1");
    return Get();
}
// As build d5ba565, the public 0.9.0 beta, writes it after a player changed something in the menu.
std::string Beta(const std::string& nr = "100")
{
    return "[dlss]\r\nenabled=1\r\nmode=2\r\nfollow_game_resolution=0\r\npreset=-1\r\nrr_preset=0\r\n"
           "[overlay]\r\ntext_bold=1\r\nwin_x=30\r\nwin_y=40\r\nwin_w=700\r\nwin_h=500\r\n[present]\r\nfill_screen=0\r\n"
           "[nr]\r\nenabled=1\r\nintensity=" + nr + "\r\nstructure=50\r\ntone=50\r\nskin=50\r\npaper_white=250\r\nhdr_mode=0\r\nmodel=1\r\nstyle=2\r\n"
           "[motion]\r\nenabled=0\r\ngrid=4\r\nperf=5\r\ndownscale=2\r\n"
           "[j2]\r\ncolor_contrast=0\r\nsharpen_v2=70\r\nsharpen=53\r\nhud_nis=50\r\njitter_sequence_v2=halton\r\nupscaler=1\r\ncamera=0\r\n"
           "preset_v2=K\r\npreset=K\r\nscale_mode=1\r\nmip_bias=-0.50\r\ntexture_detail=-1.00\r\n[latency]\r\nreflex=2\r\n"
           "[fg_games]\r\nsteam-1=3\r\nsteam-2=2\r\n[fg_steady_games]\r\nsteam-1=0\r\n[fg_model_games]\r\nsteam-1=3\r\n[native_fg]\r\nmode=0\r\nframes=0\r\n";
}
} // namespace

int main()
{
    const std::wstring scope = L"unit-test-" + std::to_wstring(GetCurrentProcessId());
    const fs::path defaults = fs::temp_directory_path() / (scope + L".ini");
    Write(defaults, "[settings]\r\nscope=" + fs::path(scope).string() + "\r\n");
    SetIniPath(defaults.c_str());
    const fs::path folder = fs::path(UserIniPath()).parent_path();
    if (folder.filename() != scope) { std::printf("FAIL the test would touch the player's own settings\n"); return 1; }
    for (const auto& e : fs::directory_iterator(folder)) fs::remove(e.path()); // a run that was cut short, same number

    const int failed = test::run({
        {"what a beta player chose is still chosen", [] {
            Settings& s = Loaded(Beta());
            CHECK(s.enabled == 1 && s.text_bold == 1 && s.win_x == 30 && s.win_h == 500);
            CHECK(s.j2_sharpness == 100 && s.j2_upscaler == 1 && s.j2_jitter_r2 == 0 && s.j2_camera == 0 && s.j2_scale_mode == 1);
            CHECK(s.nr_enabled == 1 && s.nr_style == 2 && s.nr_paper_white == 250 && s.nr_model == 1);
            CHECK(s.reflex_mode == 1); // Boost is gone and reads as On
            CHECK(s.fg_enabled == 1 && s.fg_multiplier == 3 && s.fg_steady == 0 && s.fg_model == 3);
            CHECK(na::present::ScreenSync()); // new since the beta: on
        }},
        {"Neural Rendering looks as strong as it did in the beta", [] {
            // In the beta 100 was NVIDIA's own look; that is 50 now, and 100 doubles the fine detail.
            CHECK(Loaded(Beta("100")).nr_intensity == 50);
            CHECK(Loaded(Beta("60")).nr_intensity == 30);
            CHECK(Loaded(Beta("1")).nr_intensity == 1); // 0 would switch it off
            CHECK(Loaded(Beta("0")).nr_intensity == 0);
        }},
        {"a strength saved between the beta and now already has today's meaning", [] {
            // Those versions wrote no [nr] scale. Each is known by a key the beta did not have.
            for (const char* key : {"[j2]\r\nsee_through=1\r\n", "[j2]\r\ngame_msaa_off=1\r\n", "[motion]\r\neffort=10\r\n"})
                CHECK(Loaded(std::string("[nr]\r\nenabled=1\r\nintensity=60\r\nmodel=1\r\n") + key).nr_intensity == 60);
        }},
        {"the faster model's strength looks as it did when its slider was stretched over 0 to 100", [] {
            CHECK(Loaded("[nr]\r\nenabled=1\r\nintensity=50\r\nscale=2\r\n").nr_intensity == 100);
            CHECK(Loaded("[nr]\r\nenabled=1\r\nintensity=30\r\nscale=2\r\nmodel=0\r\n").nr_intensity == 60);
            CHECK(Loaded("[nr]\r\nenabled=1\r\nintensity=80\r\nscale=2\r\n").nr_intensity == 100);
            CHECK(Loaded("[nr]\r\nenabled=1\r\nintensity=50\r\nscale=2\r\nmodel=1\r\n").nr_intensity == 50);
            CHECK(Loaded("[nr]\r\nenabled=1\r\nintensity=50\r\nscale=3\r\n").nr_intensity == 50);
            CHECK(Loaded(std::string()).nr_intensity == 100); // a new game on the faster model starts at NVIDIA's own look
        }},
        {"that move happens once, whether the player saves or not", [] {
            const std::string old = "[nr]\r\nenabled=1\r\nintensity=30\r\nscale=2\r\nmodel=0\r\n";
            for (int start = 0; start < 3; ++start) CHECK(Loaded(old).nr_intensity == 60); // never saved: the file still says 30
            for (int start = 0; start < 3; ++start) {
                CHECK(Save());
                CHECK(Loaded(Read(UserIniPath())).nr_intensity == 60);
            }
            CHECK(Loaded(Beta("60") + "[x]\r\n").nr_intensity == 30 && Save()); // Quality, saved: not moved now, nor later
            CHECK(Loaded(Read(UserIniPath())).nr_intensity == 30);
        }},
        {"that move leaves every other setting as it was", [] {
            const auto all = [](const Settings& s) {
                return std::vector<int64_t>{s.enabled, s.text_bold, s.fill_screen, s.win_x, s.win_y, s.win_w, s.win_h, s.nr_enabled, s.nr_style,
                    s.nr_structure, s.nr_tone, s.nr_skin, s.nr_paper_white, s.nr_hdr_mode, s.nr_model, s.motion_grid, s.motion_perf,
                    s.motion_downscale, s.j2_sharpness, s.j2_color_contrast, s.j2_hud_nis, s.game_msaa_off, s.j2_scale_mode, s.j2_preset,
                    s.j2_mip_bias_x100, s.j2_texture_detail_x100, s.j2_upscaler, s.j2_jitter_r2, s.j2_camera, s.reflex_mode, s.fg_enabled,
                    s.fg_mode, s.fg_preset, s.fg_multiplier, s.fg_target_fps, s.fg_model, s.fg_steady};
            };
            std::string file = Beta("40");
            file.replace(file.find("model=1"), 7, "model=0");
            const auto with = [&](const char* scale) { std::string f = file; return f.insert(f.find("intensity="), scale); };
            const auto today = all(Loaded(with("scale=3\r\n")));
            CHECK(Get().nr_intensity == 40);
            CHECK(all(Loaded(with("scale=2\r\n"))) == today);
            CHECK(Get().nr_intensity == 80);
            CHECK(Save());
            CHECK(all(Loaded(Read(UserIniPath()))) == today && Get().nr_intensity == 80);
        }},
        {"saving and loading again changes nothing, however often", [] {
            Loaded(Beta());
            for (int i = 0; i < 3; ++i) {
                CHECK(Save());
                Settings& s = Loaded(Read(UserIniPath()));
                CHECK(s.nr_intensity == 50 && s.j2_sharpness == 100 && s.fg_multiplier == 3 && s.fg_enabled == 1 && s.nr_style == 2 && s.j2_jitter_r2 == 0);
            }
            Get().nr_intensity.store(100); // chosen in this version, so it means this version's 100
            CHECK(Save());
            CHECK(Loaded(Read(UserIniPath())).nr_intensity == 100);
            CHECK(Read(UserIniPath()).find("steam-2=2") != std::string::npos); // another game's choice is left alone
        }},
        {"the sharpening of versions before the beta is carried over", [] {
            CHECK(Loaded("[j2]\r\nsharpen=53\r\n").j2_sharpness == SharpenSliderFromV2(SharpenSliderFromLegacy(53)));
            CHECK(Loaded("[j2]\r\nsharpness=100\r\n").j2_sharpness == SharpenSliderFromV2(SharpenSliderFromLegacy(50)));
        }},
        {"the sharpening slider ends at what 50 used to be, and nobody's look below that changes", [] {
            static_assert(SharpenStrength(0) == 0 && SharpenStrength(1) == 1 && SharpenStrength(kDefaultSharpenSlider) == 74 &&
                          SharpenStrength(100) == 75 && SharpenStrength(5000) == 75);
            for (uint32_t p = 1; p <= 100; ++p) CHECK(SharpenStrength(p) >= SharpenStrength(p - 1));
            for (uint32_t old = 0; old <= 100; ++old) {
                uint32_t was = old * 3 / 2; // the strength the old slider gave
                if ((old % 2) && (was % 2)) ++was;
                CHECK(SharpenStrength(SharpenSliderFromV2(old)) == (std::min)(was, 75u));
                const std::string v2 = "[j2]\r\nsharpen_v2=" + std::to_string(old) + "\r\nsharpen=" + std::to_string((was + 1) / 2) + "\r\n";
                CHECK(Loaded(v2).j2_sharpness == (std::min)(old * 2, 100u));
            }
        }},
        {"a sharpening choice of this version is kept, and one made since in an older version wins", [] {
            for (uint32_t p = 0; p <= 100; ++p) {
                Loaded(std::string()).j2_sharpness.store(p);
                CHECK(Save());
                CHECK(Loaded(Read(UserIniPath())).j2_sharpness == p);
            }
            CHECK(Loaded("[j2]\r\nsharpen_v3=80\r\nsharpen_v2=20\r\nsharpen=15\r\n").j2_sharpness == 40);
            CHECK(Loaded("[j2]\r\nsharpen_v3=80\r\nsharpen_v2=40\r\nsharpen=15\r\n").j2_sharpness == 40);
            CHECK(Loaded("[j2]\r\nsharpen_v3=80\r\n").j2_sharpness == 80);
        }},
        {"no file, an empty one and a ruined one give working values", [] {
            for (const std::string file : {std::string(), std::string("\xFF\xFE\0\0[[[", 7), std::string(70000, '='),
                                           std::string("[nr]\r\nintensity=-5\r\npaper_white=x\r\n[j2]\r\nsharpen_v2=99999\r\nmip_bias=nan\r\nscale_mode=77\r\n[motion]\r\ngrid=3\r\n"
                                                       "[fg_games]\r\nsteam-1=4000000000\r\n[latency]\r\nreflex=-9\r\n")}) {
                const Settings& s = Loaded(file);
                CHECK(s.enabled == 1 && s.nr_intensity <= 100 && s.j2_sharpness <= 100 && s.j2_scale_mode <= 4);
                CHECK(s.motion_grid == 4 && s.fg_multiplier >= 2 && s.fg_multiplier <= 6 && s.reflex_mode <= 1);
                CHECK(s.j2_mip_bias_x100 >= -400 && s.j2_mip_bias_x100 <= 0);
            }
        }},
    });
    std::error_code ignored;
    fs::remove(folder / "NeuralAliasSL.ini", ignored);
    fs::remove(folder, ignored); // only when nothing else is in it
    fs::remove(defaults, ignored);
    return failed;
}
