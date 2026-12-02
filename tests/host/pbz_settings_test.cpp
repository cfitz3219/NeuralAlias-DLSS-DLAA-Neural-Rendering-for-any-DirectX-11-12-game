#include "host_dx12/settings.hpp"
#include "test_support.hpp"
#include <filesystem>
int main() {
    wchar_t temp[MAX_PATH]{}; GetTempPathW(MAX_PATH,temp);
    wchar_t ini[MAX_PATH]{}; swprintf_s(ini,L"%sNA-settings-test-%lu.ini",temp,GetCurrentProcessId());
    wchar_t scope[64]{}; swprintf_s(scope,L"PBZ-test-%lu",GetCurrentProcessId());
    WritePrivateProfileStringW(L"settings",L"scope",scope,ini);
    WritePrivateProfileStringW(L"dlss",L"mode",L"4",ini);
    WritePrivateProfileStringW(L"dlss",L"follow_game_resolution",L"1",ini);
    WritePrivateProfileStringW(L"fg",L"preset",L"3",ini);
    WritePrivateProfileStringW(L"fg",L"profile_override",L"1",ini);
    WritePrivateProfileStringW(L"j2",L"flow_loosen",L"0",ini);
    na::settings::SetIniPath(ini); na::settings::Load();
    auto& s=na::settings::Get();
    for (unsigned old = 0; old <= 100; ++old)
        CHECK(na::settings::RcasStrength(na::settings::RcasSliderFromLegacy(old)) == 2 * (old > 75 ? 75 : old));
    CHECK(na::settings::RcasStrength(s.j2_sharpness) == 100);
    WritePrivateProfileStringW(L"j2", L"sharpen", L"90", ini);
    na::settings::Load();
    CHECK(s.j2_sharpness == 100);
    s.j2_sharpness = 53;
    CHECK(na::settings::Save());
    s.j2_sharpness = 0;
    na::settings::Load();
    CHECK(s.j2_sharpness == 53);
    // A rollback can edit the legacy key while the newer key remains on disk.
    WritePrivateProfileStringW(L"j2", L"sharpen", L"50", na::settings::UserIniPath());
    na::settings::Load();
    CHECK(na::settings::RcasStrength(s.j2_sharpness) == 100);
    CHECK(strstr(na::settings::EffectiveSummary(), "j2.flow_loosen=50(builtin)") != nullptr);
    CHECK(s.donut_tone==0&&s.donut_bloom==0&&s.donut_bias==800&&s.donut_white==3000);
    WritePrivateProfileStringW(L"experimental",L"nvrhi",L"1",na::settings::UserIniPath());
    s.donut_tone=1;s.donut_bloom=1;s.donut_bias=625;s.donut_curve=1;s.donut_bloom_sigma=24000;
    CHECK(na::settings::Save());s.donut_tone=0;s.donut_bloom=0;s.donut_bias=0;s.donut_curve=0;s.donut_bloom_sigma=4000;
    na::settings::Load();CHECK(GetPrivateProfileIntW(L"experimental",L"nvrhi",99,na::settings::UserIniPath())==99);CHECK(s.donut_tone==0&&s.donut_bloom==1&&s.donut_bias==625&&s.donut_curve==1&&s.donut_bloom_sigma==24000);
    s.donut_tone=0;s.donut_bloom=0;CHECK(na::settings::Save());
    CHECK(s.xegtao_enabled==0&&s.xegtao_quality==2&&s.xegtao_denoise==1);
    CHECK(s.xegtao_radius_x1000==500&&s.xegtao_radius_multiplier==1457&&s.xegtao_falloff==615);
    CHECK(s.xegtao_sample_distribution==2000&&s.xegtao_thin_occluder==0&&s.xegtao_final_power==2200&&s.xegtao_depth_mip_offset==3300);
    s.xegtao_enabled=1;s.xegtao_radius_x1000=1250;s.xegtao_denoise=3;s.xegtao_falloff=450;
    CHECK(s.dlss_mode==4 && s.fg_preset==3 && s.fg_profile_override==1);
    CHECK(s.follow_game_resolution==1);
    CHECK(wcsstr(na::settings::UserIniPath(),scope)!=nullptr);
    CHECK(na::settings::Save());
    WritePrivateProfileStringW(L"j2",L"flow_loosen",L"100",na::settings::UserIniPath());
    s.fg_preset=1; s.dlss_mode=0; s.follow_game_resolution=0; na::settings::Load();
    CHECK(strstr(na::settings::EffectiveSummary(), "j2.flow_loosen=50(builtin)") != nullptr);
    CHECK(s.follow_game_resolution==1);
    CHECK(s.fg_preset==3 && s.dlss_mode==4);
    CHECK(s.xegtao_enabled==1&&s.xegtao_radius_x1000==1250&&s.xegtao_denoise==3&&s.xegtao_falloff==450);
    // LOD bias: automatic by default and at every launch. A number picked in the menu lasts until the
    // level changes or the game closes, so a saved one is not taken up again; the old mip_bias key
    // chooses nothing. Automatic follows the level on screen.
    CHECK(s.j2_texture_detail_x100==na::settings::kTextureDetailAuto && na::settings::DlaaMipBiasX100(s)==-100);
    {wchar_t detail[32]{};GetPrivateProfileStringW(L"j2",L"texture_detail",L"",detail,32,na::settings::UserIniPath());CHECK(!wcscmp(detail,L"auto"));}
    s.j2_texture_detail_x100=-200;CHECK(na::settings::LodBiasX100(s)==-200);CHECK(na::settings::Save());
    WritePrivateProfileStringW(L"j2",L"mip_bias",L"0.00",na::settings::UserIniPath());
    na::settings::Load();CHECK(s.j2_texture_detail_x100==na::settings::kTextureDetailAuto && na::settings::DlaaMipBias(s)==-1.f);
    WritePrivateProfileStringW(L"j2",L"texture_detail",L"-1.58",na::settings::UserIniPath());
    na::settings::Load();CHECK(s.j2_texture_detail_x100==na::settings::kTextureDetailAuto);
    s.j2_level_shown=0;CHECK(na::settings::LodBiasX100(s)==-100);
    s.j2_level_shown=1;CHECK(na::settings::LodBiasX100(s)==-158);
    s.j2_level_shown=3;CHECK(na::settings::LodBiasX100(s)==-200);
    s.j2_level_shown=2;CHECK(na::settings::LodBiasX100(s)==-225 && na::settings::DlaaMipBiasX100(s)==-100);
    s.j2_texture_detail_x100=-50;CHECK(na::settings::LodBiasX100(s)==-50); // a hand pick holds at any level
    s.j2_texture_detail_x100=-900;CHECK(na::settings::LodBiasX100(s)==-300); // a hand-picked total stops at -3.00
    s.j2_level_shown=0;
    s.j2_texture_detail_x100=na::settings::kTextureDetailAuto;CHECK(na::settings::Save());
    WritePrivateProfileStringW(L"fg",L"preset",L"99",na::settings::UserIniPath());
    na::settings::Load(); CHECK(s.fg_preset==1);
    wchar_t marker[MAX_PATH]{};swprintf_s(marker,L"%s.session",ini);
    na::settings::BeginSession(marker);CHECK(!na::settings::SafeStart());
    na::settings::EndSession(0);CHECK(GetFileAttributesW(marker)==INVALID_FILE_ATTRIBUTES);
    na::settings::BeginSession(marker);na::settings::MarkSessionFailed("freeze");na::settings::EndSession(0);
    s.enabled=1;s.nr_enabled=1;s.motion_enabled=1;s.fg_enabled=1;s.reflex_mode=1;s.j2_mip_bias_x100=-75;
    CHECK(na::settings::Save());na::settings::BeginSession(marker);
    CHECK(na::settings::SafeStart() && !strcmp(na::settings::SafeStartReason(),"freeze"));
    CHECK(!s.enabled && !s.nr_enabled && !s.motion_enabled && !s.fg_enabled && !s.reflex_mode && !s.j2_mip_bias_x100);
    CHECK(na::settings::Save());
    CHECK(GetPrivateProfileIntW(L"nr",L"enabled",0,na::settings::UserIniPath())==1);
    CHECK(GetPrivateProfileIntW(L"dlss",L"enabled",0,na::settings::UserIniPath())==1);
    wchar_t bias[32]{};GetPrivateProfileStringW(L"j2",L"mip_bias",L"",bias,32,na::settings::UserIniPath());CHECK(!wcscmp(bias,L"-0.75"));
    na::settings::SetNrEnabled(true,na::settings::NrWriteSource::Overlay);CHECK(na::settings::Save());
    na::settings::SetNrEnabled(false,na::settings::NrWriteSource::Overlay);CHECK(na::settings::Save());
    CHECK(GetPrivateProfileIntW(L"nr",L"enabled",1,na::settings::UserIniPath())==0);
    na::settings::EndSession(0);CHECK(GetFileAttributesW(marker)==INVALID_FILE_ATTRIBUTES);
    na::settings::BeginSession(marker);na::settings::EndSession(1);na::settings::BeginSession(marker);
    CHECK(na::settings::SafeStart() && !strcmp(na::settings::SafeStartReason(),"unclean"));na::settings::EndSession(0);
    const wchar_t* saved = na::settings::UserIniPath();
    REQUIRE(WritePrivateProfileStringW(L"referee", L"enabled", L"0", ini));
    REQUIRE(WritePrivateProfileStringW(L"referee", L"enabled", L"0", saved));
    na::settings::ConfigureReferee(true, true);
    CHECK(na::settings::Get().referee_enabled.load() == 1);
    CHECK(na::settings::Save());
    na::settings::Load();
    CHECK(na::settings::Get().referee_enabled.load() == 1);
    CHECK(GetPrivateProfileIntW(L"referee", L"enabled", 99, saved) == 0);
    na::settings::ConfigureReferee(true, false);
    CHECK(na::settings::Get().referee_enabled.load() == 0);
    na::settings::ConfigureReferee(false, true);
    CHECK(na::settings::Get().referee_enabled.load() == 0);
    REQUIRE(WritePrivateProfileStringW(L"referee", L"enabled", L"1", saved));
    na::settings::ConfigureReferee(false, true);
    CHECK(na::settings::Get().referee_enabled.load() == 1);
    REQUIRE(WritePrivateProfileStringW(L"referee", L"enabled", nullptr, saved));
    DeleteFileW(na::settings::UserIniPath());
    std::filesystem::remove(std::filesystem::path(na::settings::UserIniPath()).parent_path());
    DeleteFileW(ini);
    return test::finish("pbz_settings_test");
}

