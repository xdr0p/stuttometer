#pragma once
#include <string_view>

#ifdef STUTTO_GUI_ZH_CN
#define STUTTO_TEXT(en, zh) zh
namespace stuttometer::gui_display {
inline std::string_view category(std::string_view raw) noexcept {
    if (raw == "GAME_ENGINE") return "游戏引擎";
    if (raw == "DWM_COMPOSITION") return "DWM 合成";
    if (raw == "EXTERNAL_CONTENTION") return "外部争用";
    if (raw == "UNKNOWN") return "未知";
    if (raw == "GAMEPLAY") return "游戏中";
    if (raw == "LOADING_SCREEN") return "加载画面";
    if (raw == "STATE_TRANSITION") return "状态切换";
    if (raw == "UNCLASSIFIED") return "未分类";
    return raw;
}


inline std::string_view trigger_reason_display(std::string_view raw) noexcept {
    if (raw == "STATIC_THRESHOLD" || raw == "Static Threshold")           return "固定阈值";
    if (raw == "RELATIVE_SPIKE" || raw == "Relative Spike")               return "相对峰值";
    if (raw == "STATISTICAL_OUTLIER" || raw == "Statistical Outlier")     return "统计异常值";
    if (raw == "CADENCE_JUDDER" || raw == "Cadence Judder")               return "帧节奏抖动";
    if (raw == "AUDIO_BUFFER_UNDERRUN" || raw == "Audio Underrun")        return "音频欠载";
    if (raw == "DWM_COMPOSITOR_GLITCH" || raw == "DWM Compositor Glitch") return "DWM 合成异常";
    if (raw == "NONE" || raw == "None" || raw.empty())                    return "无";
    return raw;
}

inline std::string_view trigger_source_display(std::string_view raw) noexcept {
    if (raw == "DXGI_PRESENT_STUTTER" || raw == "DXGI Present") return "DXGI 呈现";
    if (raw == "AUDIO_GLITCH" || raw == "Audio Glitch")         return "音频异常";
    if (raw == "MANUAL" || raw == "Manual")                     return "手动";
    if (raw == "KERNEL_FRAME_STALL" || raw == "Kernel Frame Stall") return "内核帧停顿";
    if (raw == "DWM_GLITCH" || raw == "DWM Glitch")             return "DWM 异常";
    if (raw == "FRAME_PACING_JUDDER" || raw == "Pacing Judder") return "帧间隔抖动";
    if (raw == "NONE" || raw == "None" || raw.empty())          return "无";
    return raw;
}

inline std::string_view hypothesis_display(std::string_view raw) noexcept {
    if (raw == "dpc_isr_spike")                      return "DPC / ISR 执行峰值";
    if (raw == "disk_io_stall")                      return "磁盘 I/O 延迟";
    if (raw == "context_switch_interference")        return "线程抢占与调度争用";
    if (raw == "gpu_pipeline_stall")                 return "GPU 流水线或着色器执行停顿";
    if (raw == "dwm_compositor_stall")               return "桌面窗口管理器（DWM）合成停顿";
    if (raw == "page_fault_stall")                   return "硬缺页延迟";
    if (raw == "thermal_throttle")                   return "硬件过热降频";
    if (raw == "antimalware_interference")           return "防病毒实时扫描争用";
    if (raw == "d3d12_shader_pso_compilation_stall") return "D3D12 着色器或 PSO 编译停顿";
    if (raw == "vram_exhaustion_paging_stall")       return "显存驱逐与 PCIe 换页停顿";
    if (raw == "virtual_memory_allocation_stall")    return "VirtualAlloc 分配延迟";
    if (raw == "low_memory_working_set_trim_stall")  return "低内存导致工作集缩减";
    if (raw == "physical_memory_allocation_latency") return "连续物理内存分配停顿";
    if (raw == "frame_pacing_judder")                return "帧呈现节奏抖动";
    if (raw == "unprofiled_hardware_or_smi_stall")   return "未跟踪的硬件或固件 SMI 停顿";
    if (raw == "insufficient_evidence")              return "诊断证据不足";
    if (raw == "unattributed")                       return "原因未明";
    if (raw == "none" || raw == "None" || raw.empty()) return "无";
    if (raw == "Other")                              return "其他";
    return raw;
}

}
#else
#define STUTTO_TEXT(en, zh) en
#include "stuttometer/internal/display_strings.hpp"
namespace stuttometer::gui_display {
using display::hypothesis_display;
using display::trigger_reason_display;
using display::trigger_source_display;
inline std::string_view category(std::string_view raw) noexcept { return raw; }
}
#endif
