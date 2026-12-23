#include "stuttometer/internal/display_strings.hpp"
#include "stuttometer/internal/i18n.hpp"

namespace stuttometer::display {

namespace {

inline bool use_russian() noexcept {
    return i18n::current_language() == "ru";
}

struct DisplayMap {
    const char* raw;
    const char* canonical;
    const char* en;
    const char* ru;
};

constexpr DisplayMap kReasons[] = {
    {"STATIC_THRESHOLD", "Static Threshold", "Static Threshold", "Статический порог"},
    {"RELATIVE_SPIKE", "Relative Spike", "Relative Spike", "Относительный скачок"},
    {"STATISTICAL_OUTLIER", "Statistical Outlier", "Statistical Outlier", "Статистический выброс"},
    {"CADENCE_JUDDER", "Cadence Judder", "Cadence Judder", "Дрожание ритма"},
    {"AUDIO_BUFFER_UNDERRUN", "Audio Underrun", "Audio Underrun", "Недобор аудиобуфера"},
    {"DWM_COMPOSITOR_GLITCH", "DWM Compositor Glitch", "DWM Compositor Glitch", "Сбой композитора DWM"},
    {"NONE", "None", "None", "Нет"},
};

constexpr DisplayMap kSources[] = {
    {"DXGI_PRESENT_STUTTER", "DXGI Present", "DXGI Present", "DXGI Present"},
    {"AUDIO_GLITCH", "Audio Glitch", "Audio Glitch", "Сбой аудио"},
    {"MANUAL", "Manual", "Manual", "Вручную"},
    {"KERNEL_FRAME_STALL", "Kernel Frame Stall", "Kernel Frame Stall", "Задержка кадра ядром"},
    {"DWM_GLITCH", "DWM Glitch", "DWM Glitch", "Сбой DWM"},
    {"FRAME_PACING_JUDDER", "Pacing Judder", "Pacing Judder", "Дрожание темпа"},
    {"NONE", "None", "None", "Нет"},
};

constexpr DisplayMap kHypotheses[] = {
    {"dpc_isr_spike", nullptr, "DPC / ISR Execution Spike", "Всплеск выполнения DPC / ISR"},
    {"disk_io_stall", nullptr, "Disk I/O Latency Stall", "Задержка дискового ввода-вывода"},
    {"context_switch_interference", nullptr, "Thread Preemption & Scheduling Contention", "Вытеснение потоков и конкуренция планировщика"},
    {"gpu_pipeline_stall", nullptr, "GPU Pipeline / Shader Execution Stall", "Задержка конвейера GPU / выполнения шейдеров"},
    {"dwm_compositor_stall", nullptr, "Desktop Window Manager (DWM) Compositor Stall", "Задержка композитора Desktop Window Manager (DWM)"},
    {"page_fault_stall", nullptr, "Hard Page Fault Latency Stall", "Задержка из-за жёстких ошибок страниц"},
    {"thermal_throttle", nullptr, "Hardware Thermal Throttling", "Тепловое троттлингование оборудования"},
    {"antimalware_interference", nullptr, "Antimalware Real-Time Scan Contention", "Конкуренция с проверкой антивируса в реальном времени"},
    {"d3d12_shader_pso_compilation_stall", nullptr, "D3D12 Shader / PSO Compilation Stall", "Задержка компиляции шейдеров / PSO D3D12"},
    {"vram_exhaustion_paging_stall", nullptr, "VRAM Eviction & PCIe Paging Stall", "Вытеснение видеопамяти и задержка подкачки PCIe"},
    {"virtual_memory_allocation_stall", nullptr, "VirtualAlloc Allocation Latency Stall", "Задержка выделения памяти через VirtualAlloc"},
    {"low_memory_working_set_trim_stall", nullptr, "Low-Memory Working Set Trim Stall", "Задержка при сбросе рабочего набора из-за нехватки памяти"},
    {"physical_memory_allocation_latency", nullptr, "Contiguous Physical Memory Allocation Stall", "Задержка выделения непрерывной физической памяти"},
    {"frame_pacing_judder", nullptr, "Presentation Frame Pacing Judder", "Дрожание темпа представления кадров"},
    {"unprofiled_hardware_or_smi_stall", nullptr, "Unprofiled Hardware or Firmware SMI Stall", "Задержка непрофилируемого оборудования или прошивки (SMI)"},
    {"insufficient_evidence", nullptr, "Insufficient Diagnostic Evidence", "Недостаточно диагностических данных"},
    {"unattributed", nullptr, "Unattributed Anomaly", "Неатрибутированная аномалия"},
    {"none", nullptr, "None", "Нет"},
    {"Other", nullptr, "Other", "Другое"},
};

inline std::string_view lookup_reason(std::string_view raw) noexcept {
    for (const auto& entry : kReasons) {
        if (raw == entry.raw || raw == entry.canonical) {
            return use_russian() ? entry.ru : entry.en;
        }
    }
    if (raw.empty()) {
        return use_russian() ? "Нет" : "None";
    }
    return raw;
}

inline std::string_view lookup_source(std::string_view raw) noexcept {
    for (const auto& entry : kSources) {
        if (raw == entry.raw || raw == entry.canonical) {
            return use_russian() ? entry.ru : entry.en;
        }
    }
    if (raw.empty()) {
        return use_russian() ? "Нет" : "None";
    }
    return raw;
}

} // anonymous namespace

std::string_view trigger_reason_display(std::string_view raw) noexcept {
    return lookup_reason(raw);
}

std::string_view trigger_source_display(std::string_view raw) noexcept {
    return lookup_source(raw);
}

std::string_view hypothesis_display(std::string_view raw) noexcept {
    if (raw == "None") {
        return use_russian() ? "Нет" : "None";
    }
    if (raw.empty()) {
        return use_russian() ? "Нет" : "None";
    }
    for (const auto& entry : kHypotheses) {
        if (raw == entry.raw) {
            return use_russian() ? entry.ru : entry.en;
        }
    }
    return raw;
}

} // namespace stuttometer::display
