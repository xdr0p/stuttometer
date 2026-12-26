#include "test_common.hpp"
#include "stuttometer/i18n.hpp"
#include "stuttometer/gui_config.hpp"

#include <cstring>

using namespace stuttometer::i18n;

static void test_language_preference_parsing() {
    STUTTO_ASSERT(language_preference_from_string("auto") == LanguagePreference::Auto);
    STUTTO_ASSERT(language_preference_from_string("en") == LanguagePreference::English);
    STUTTO_ASSERT(language_preference_from_string("en-US") == LanguagePreference::English);
    STUTTO_ASSERT(language_preference_from_string("zh-CN") == LanguagePreference::SimplifiedChinese);
    STUTTO_ASSERT(language_preference_from_string("zh") == LanguagePreference::SimplifiedChinese);
    STUTTO_ASSERT(language_preference_from_string("ZH_cn") == LanguagePreference::SimplifiedChinese);
    STUTTO_ASSERT(language_preference_from_string("") == LanguagePreference::Auto);
    STUTTO_ASSERT(language_preference_from_string("fr") == LanguagePreference::Auto);
    STUTTO_ASSERT(language_preference_to_string(LanguagePreference::Auto) == "auto");
    STUTTO_ASSERT(language_preference_to_string(LanguagePreference::English) == "en");
    STUTTO_ASSERT(language_preference_to_string(LanguagePreference::SimplifiedChinese) == "zh-CN");
    STUTTO_ASSERT(resolve_language(LanguagePreference::English) == UiLanguage::English);
    STUTTO_ASSERT(resolve_language(LanguagePreference::SimplifiedChinese) == UiLanguage::SimplifiedChinese);
}

static void test_string_table_coverage() {
    set_ui_language(UiLanguage::English);
    STUTTO_ASSERT(std::wcscmp(tr(StringId::BtnStart), L"Start") == 0);
    for (size_t i = 0; i < static_cast<size_t>(StringId::Count); ++i) {
        const wchar_t* s = tr(static_cast<StringId>(i));
        STUTTO_ASSERT(s != nullptr && s[0] != L'\0');
    }
    set_ui_language(UiLanguage::SimplifiedChinese);
    STUTTO_ASSERT(std::wcscmp(tr(StringId::BtnStart), L"开始") == 0);
    for (size_t i = 0; i < static_cast<size_t>(StringId::Count); ++i) {
        const wchar_t* s = tr(static_cast<StringId>(i));
        STUTTO_ASSERT(s != nullptr && s[0] != L'\0');
    }
    STUTTO_ASSERT(tr(StringId::Count)[0] == L'\0');
    set_ui_language(UiLanguage::English);
}

static void test_localized_display_names() {
    set_ui_language(UiLanguage::English);
    STUTTO_ASSERT(hypothesis_display_localized("gpu_pipeline_stall") ==
                  "GPU Pipeline / Shader Execution Stall");
    STUTTO_ASSERT(trigger_source_display_localized("DXGI_PRESENT_STUTTER") == "DXGI Present");
    STUTTO_ASSERT(trigger_reason_display_localized("RELATIVE_SPIKE") == "Relative Spike");

    set_ui_language(UiLanguage::SimplifiedChinese);
    STUTTO_ASSERT(hypothesis_display_localized("gpu_pipeline_stall") ==
                  "GPU 管线 / 着色器执行停滞");
    STUTTO_ASSERT(trigger_source_display_localized("DXGI_PRESENT_STUTTER") == "DXGI 帧呈现");
    STUTTO_ASSERT(trigger_reason_display_localized("RELATIVE_SPIKE") == "相对尖峰");
    // Unknown keys fall back to the raw key, matching display_strings.
    STUTTO_ASSERT(hypothesis_display_localized("custom_unknown_hyp_xyz") ==
                  "custom_unknown_hyp_xyz");
    set_ui_language(UiLanguage::English);
}

static void test_language_setting_roundtrip() {
    stuttometer::GuiConfig cfg;
    cfg.language = "zh-CN";
    const nlohmann::json j = stuttometer::serialize_gui_settings_to_json(cfg, 0, 0, false);
    STUTTO_ASSERT(j.contains("language"));
    STUTTO_ASSERT(j["language"] == "zh-CN");

    stuttometer::GuiConfig out;
    uint32_t vk = 0, mods = 0;
    bool sound = false, advanced = false;
    std::string last_target, browsed;
    stuttometer::deserialize_gui_settings_from_json(
        j, out, vk, mods, sound, advanced, last_target, browsed);
    STUTTO_ASSERT(out.language == "zh-CN");

    // Older settings files without the key default to auto.
    nlohmann::json legacy = j;
    legacy.erase("language");
    stuttometer::GuiConfig out_legacy;
    out_legacy.language = "en";
    stuttometer::deserialize_gui_settings_from_json(
        legacy, out_legacy, vk, mods, sound, advanced, last_target, browsed);
    STUTTO_ASSERT(out_legacy.language == "auto");
}

int main() {
    test_language_preference_parsing();
    test_string_table_coverage();
    test_localized_display_names();
    test_language_setting_roundtrip();
    return 0;
}
