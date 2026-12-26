#include "stuttometer/i18n.hpp"
#include "stuttometer/internal/display_strings.hpp"

#include <array>
#include <atomic>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace stuttometer::i18n {

namespace {

std::atomic<UiLanguage> g_ui_language{UiLanguage::English};

struct StringEntry {
    const wchar_t* en;
    const wchar_t* zh;
};

// Indexed by StringId. Keep in the same order as the enum in i18n.hpp;
// the static_assert below guards the entry count.
constexpr std::array<StringEntry, static_cast<size_t>(StringId::Count)> kStrings{{
    {L"Stuttometer - Real-Time ETW Stutter & Glitch Diagnostic Utility",
     L"Stuttometer - 实时 ETW 卡顿与异常诊断工具"},
    {L"Settings", L"设置"},
    {L"Session Summary", L"会话总结"},
    {L"Target:", L"目标："},
    {L"Browse", L"浏览"},
    {L"Start", L"开始"},
    {L"Stop", L"停止"},
    {L"Clear", L"清除"},
    {L"Show:", L"显示："},
    {L"All Events", L"全部事件"},
    {L"Noticeable & Severe", L"明显及严重"},
    {L"Severe Only", L"仅严重"},
    {L"Copy Card", L"复制卡片"},
    {L"Export Card", L"导出卡片"},
    {L"Copy JSON", L"复制 JSON"},
    {L"Export JSON", L"导出 JSON"},
    {L"All Processes (System-Wide)", L"全部进程（全系统）"},
    {L"Time (UTC)", L"时间 (UTC)"},
    {L"Target Process", L"目标进程"},
    {L"Trigger Reason", L"触发原因"},
    {L"Duration", L"持续时间"},
    {L"Primary Culprit / Hypothesis", L"主要嫌疑 / 诊断结论"},
    {L"Confidence", L"置信度"},
    {L"Diagnostic Report Inspector", L"诊断报告详情"},
    {L"Event #", L"事件 #"},
    {L"Conf", L"置信度"},
    {L"Frames", L"帧"},
    {L"Detection: Balanced", L"检测：均衡"},
    {L"Detection: Competitive", L"检测：竞技"},
    {L"Detection: Conservative", L"检测：保守"},
    {L"Detection: Forensic", L"检测：取证"},
    {L"Detection: Custom", L"检测：自定义"},
    {L"Trigger Mode: Static (Auto Floor)", L"触发模式：静态（自动下限）"},
    {L"Trigger Mode: Static (", L"触发模式：静态（"},
    {L" FPS Floor)", L" FPS 下限）"},
    {L"Filters which captured reports are displayed in the list. "
     L"Detection sensitivity and minor-event capture are controlled by the Detection Preset in Settings.",
     L"筛选列表中显示的捕获报告。检测灵敏度和轻微事件捕获由设置中的检测预设控制。"},
    {L"Note: The active preset gates out events below Severe", L"注意：当前预设会过滤掉严重级别以下的事件"},
    {L"Note: The active preset gates out events below Noticeable", L"注意：当前预设会过滤掉明显级别以下的事件"},
    {L" before reporting; switch to Forensic in Settings to capture all events.",
     L"；如需捕获全部事件，请在设置中切换到取证预设。"},
    {L"IDLE (Ready to monitor)", L"空闲（准备监测）"},
    {L"IDLE (Session Complete)", L"空闲（会话完成）"},
    {L"IDLE (Session Complete - Degraded)", L"空闲（会话完成 - 已降级）"},
    {L"IDLE (Ready - Last session degraded)", L"空闲（就绪 - 上次会话已降级）"},
    {L"Starting Trace Sessions...", L"正在启动追踪会话..."},
    {L"Stopping Trace Sessions...", L"正在停止追踪会话..."},
    {L"CAPTURING (Kernel + User Active)", L"捕获中（内核 + 用户态已启用）"},
    {L"DEGRADED (User-Only - No Kernel ETW)", L"已降级（仅用户态 - 无内核 ETW）"},
    {L"DEGRADED (Kernel-Only - No User ETW)", L"已降级（仅内核 - 无用户态 ETW）"},
    {L"WAITING (Armed for ", L"等待中（已锁定 "},
    {L")", L"）"},
    {L" [DEGRADED]", L" [已降级]"},
    {L"Time: ", L"时长："},
    {L"  |  Events: ", L"  |  事件："},
    {L"  |  Audio: ", L"  |  音频："},
    {L"No stutter event selected.", L"未选中卡顿事件。"},
    {L"Select an entry from the list above to inspect root-cause analysis, confidence factors, and supporting evidence timeline.",
     L"从上方列表选择一条记录，查看根因分析、置信度因素和证据时间线。"},
    {L"ENGINE LOGS & DIAGNOSTIC MESSAGES:", L"引擎日志与诊断消息："},
    {L"[DIAGNOSTIC REPORT INSPECTOR] Event #", L"[诊断报告详情] 事件 #"},
    {L"TARGET PROCESS:", L"目标进程："},
    {L"AUDIO ORIGIN:", L"音频来源："},
    {L"ATTRIBUTION:", L"归因："},
    {L"RETAINED FRAMES:", L"保留帧数："},
    {L"TRIGGER CAUSE:", L"触发原因："},
    {L"BASELINE DELIVERY:", L"基线帧交付："},
    {L"JUDDER EPISODE SPAN:", L"抖动时段跨度："},
    {L"AUDIO GLITCH:", L"音频异常："},
    {L"STUTTER DURATION:", L"卡顿时长："},
    {L"CAPTURE WINDOW:", L"捕获窗口："},
    {L"PROVIDER TIER:", L"提供方级别："},
    {L"EVENT CONTEXT:", L"事件上下文："},
    {L"[REDACTED]", L"[已脱敏]"},
    {L"System-Wide (Monitor All)", L"全系统（监测全部）"},
    {L" [DEGRADED: Kernel ETW inactive]", L" [已降级：内核 ETW 未启用]"},
    {L"ROOT-CAUSE DIAGNOSIS: No anomalies detected exceeding thresholds.",
     L"根因诊断：未检测到超过阈值的异常。"},
    {L"RANKED ROOT-CAUSE DIAGNOSES:", L"根因诊断排名："},
    {L"Rank #", L"排名 #"},
    {L"Confidence:", L"置信度："},
    {L"Summary:", L"摘要："},
    {L"Supporting Evidence Timeline (", L"支持证据时间线（"},
    {L" items):", L" 项）："},
    {L"Module:", L"模块："},
    {L"Duration:", L"时长："},
    {L"Core:", L"核心："},
    {L"Offset:", L"偏移："},
    {L"FLIGHT RECORDER METRICS:", L"飞行记录指标："},
    {L"Total Events:", L"事件总数："},
    {L"(inactive)", L"（未启用）"},
    {L"Buffer Drops:", L"缓冲区丢弃："},
    {L"Upstream Lost:", L"上游丢失："},
    {L"Evictions:", L"驱逐："},
    {L"Ins Failures:", L"插入失败："},
    {L"Glitch (x", L"异常 (x"},
    {L"Capture session is already active or starting.", L"捕获会话已在运行或正在启动。"},
    {L"Capture Notice", L"捕获提示"},
    {L"Error", L"错误"},
    {L"Failed to register window class.", L"注册窗口类失败。"},
    {L"Failed to create main application window.", L"创建主窗口失败。"},
    {L"Select Target Executable", L"选择目标可执行文件"},
    {L"Executable files (*.exe)", L"可执行文件 (*.exe)"},
    {L"All files (*.*)", L"全部文件 (*.*)"},
}};

static_assert(kStrings.size() == static_cast<size_t>(StringId::Count),
              "kStrings must have one entry per StringId");

bool starts_with_ci(std::string_view s, std::string_view prefix) noexcept {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        char a = s[i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

} // namespace

std::string_view language_preference_to_string(LanguagePreference p) noexcept {
    switch (p) {
        case LanguagePreference::English:           return "en";
        case LanguagePreference::SimplifiedChinese: return "zh-CN";
        case LanguagePreference::Auto:              return "auto";
    }
    return "auto";
}

LanguagePreference language_preference_from_string(std::string_view s) noexcept {
    if (starts_with_ci(s, "zh")) return LanguagePreference::SimplifiedChinese;
    if (starts_with_ci(s, "en")) return LanguagePreference::English;
    return LanguagePreference::Auto;
}

UiLanguage detect_system_language() noexcept {
#if defined(_WIN32)
    // LANGID primary language id for Chinese is 0x04; sublanguage ids for
    // Simplified variants: SUBLANG_CHINESE_SIMPLIFIED (0x02, zh-CN),
    // SUBLANG_CHINESE_SINGAPORE (0x04, zh-SG). Traditional variants
    // (zh-TW 0x01, zh-HK 0x03, zh-MO 0x05) intentionally fall back to
    // English until a Traditional translation exists.
    const LANGID langid = GetUserDefaultUILanguage();
    if (PRIMARYLANGID(langid) == LANG_CHINESE) {
        const WORD sub = SUBLANGID(langid);
        if (sub == SUBLANG_CHINESE_SIMPLIFIED || sub == SUBLANG_CHINESE_SINGAPORE) {
            return UiLanguage::SimplifiedChinese;
        }
    }
    return UiLanguage::English;
#else
    return UiLanguage::English;
#endif
}

UiLanguage resolve_language(LanguagePreference p) noexcept {
    switch (p) {
        case LanguagePreference::English:           return UiLanguage::English;
        case LanguagePreference::SimplifiedChinese: return UiLanguage::SimplifiedChinese;
        case LanguagePreference::Auto:              return detect_system_language();
    }
    return UiLanguage::English;
}

void set_ui_language(UiLanguage lang) noexcept {
    g_ui_language.store(lang, std::memory_order_relaxed);
}

UiLanguage ui_language() noexcept {
    return g_ui_language.load(std::memory_order_relaxed);
}

const wchar_t* tr(StringId id) noexcept {
    const size_t idx = static_cast<size_t>(id);
    if (idx >= kStrings.size()) return L"";
    const StringEntry& entry = kStrings[idx];
    return (ui_language() == UiLanguage::SimplifiedChinese) ? entry.zh : entry.en;
}

std::string_view hypothesis_display_localized(std::string_view raw) noexcept {
    if (ui_language() != UiLanguage::SimplifiedChinese) {
        return display::hypothesis_display(raw);
    }
    if (raw == "dpc_isr_spike")                      return "DPC / ISR 执行尖峰";
    if (raw == "disk_io_stall")                      return "磁盘 I/O 延迟卡顿";
    if (raw == "context_switch_interference")        return "线程抢占与调度竞争";
    if (raw == "gpu_pipeline_stall")                 return "GPU 管线 / 着色器执行停滞";
    if (raw == "dwm_compositor_stall")               return "桌面窗口管理器 (DWM) 合成器停滞";
    if (raw == "page_fault_stall")                   return "硬页错误延迟卡顿";
    if (raw == "thermal_throttle")                   return "硬件温度降频";
    if (raw == "antimalware_interference")           return "杀毒软件实时扫描竞争";
    if (raw == "d3d12_shader_pso_compilation_stall") return "D3D12 着色器 / PSO 编译停滞";
    if (raw == "vram_exhaustion_paging_stall")       return "显存驱逐与 PCIe 分页停滞";
    if (raw == "virtual_memory_allocation_stall")    return "VirtualAlloc 分配延迟停滞";
    if (raw == "low_memory_working_set_trim_stall")  return "低内存工作集修剪停滞";
    if (raw == "physical_memory_allocation_latency") return "连续物理内存分配停滞";
    if (raw == "frame_pacing_judder")                return "帧呈现节奏抖动";
    if (raw == "unprofiled_hardware_or_smi_stall")   return "未归因硬件或固件 SMI 停滞";
    if (raw == "insufficient_evidence")              return "诊断证据不足";
    if (raw == "unattributed")                       return "未归因异常";
    if (raw == "none" || raw == "None" || raw.empty()) return "无";
    if (raw == "Other")                              return "其他";
    return display::hypothesis_display(raw);
}

std::string_view trigger_source_display_localized(std::string_view raw) noexcept {
    if (ui_language() != UiLanguage::SimplifiedChinese) {
        return display::trigger_source_display(raw);
    }
    if (raw == "DXGI_PRESENT_STUTTER" || raw == "DXGI Present") return "DXGI 帧呈现";
    if (raw == "AUDIO_GLITCH" || raw == "Audio Glitch")         return "音频异常";
    if (raw == "MANUAL" || raw == "Manual")                     return "手动";
    if (raw == "KERNEL_FRAME_STALL" || raw == "Kernel Frame Stall") return "内核帧停滞";
    if (raw == "DWM_GLITCH" || raw == "DWM Glitch")             return "DWM 异常";
    if (raw == "FRAME_PACING_JUDDER" || raw == "Pacing Judder") return "帧节奏抖动";
    if (raw == "NONE" || raw == "None" || raw.empty())          return "无";
    return display::trigger_source_display(raw);
}

std::string_view trigger_reason_display_localized(std::string_view raw) noexcept {
    if (ui_language() != UiLanguage::SimplifiedChinese) {
        return display::trigger_reason_display(raw);
    }
    if (raw == "STATIC_THRESHOLD" || raw == "Static Threshold")           return "静态阈值";
    if (raw == "RELATIVE_SPIKE" || raw == "Relative Spike")               return "相对尖峰";
    if (raw == "STATISTICAL_OUTLIER" || raw == "Statistical Outlier")     return "统计离群";
    if (raw == "CADENCE_JUDDER" || raw == "Cadence Judder")               return "节奏抖动";
    if (raw == "AUDIO_BUFFER_UNDERRUN" || raw == "Audio Underrun")        return "音频缓冲欠载";
    if (raw == "DWM_COMPOSITOR_GLITCH" || raw == "DWM Compositor Glitch") return "DWM 合成器异常";
    if (raw == "NONE" || raw == "None" || raw.empty())                    return "无";
    return display::trigger_reason_display(raw);
}

} // namespace stuttometer::i18n
