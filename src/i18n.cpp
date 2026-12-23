#include "stuttometer/internal/i18n.hpp"

#include <array>
#include <atomic>
#include <unordered_map>
#include <windows.h>

namespace stuttometer::i18n {

namespace {

struct StringEntry {
    std::wstring en;
    std::wstring ru;
};

const std::unordered_map<std::string, StringEntry>& strings() {
    static const std::unordered_map<std::string, StringEntry> table = {
        // ---------------------------------------------------------------
        // Main window / status bar
        // ---------------------------------------------------------------
        {"status.idle", {L"IDLE (Ready to monitor)", L"ОЖИДАНИЕ (Готов к мониторингу)"}},
        {"sev_tooltip.intro", {L"Filters which captured reports are displayed in the list. ", L"Фильтруются отображаемые отчёты о захвате. "}},
        {"sev_tooltip.preset_control", {L"Detection sensitivity and minor-event capture are controlled by the Detection Preset in Settings.", L"Чувствительность обнаружения и захват малозначимых событий управляются предустановкой обнаружения в Настройках."}},
        {"sev_tooltip.gated_severe", {L"events below Severe", L"события ниже уровня Серьёзный"}},
        {"sev_tooltip.gated_noticeable", {L"events below Noticeable", L"события ниже уровня Заметный"}},
        {"sev_tooltip.gates_out", {L"\nNote: The active preset gates out ", L"\nПримечание: активная предустановка фильтрует "}},
        {"sev_tooltip.switch_forensic", {L" before reporting; switch to Forensic in Settings to capture all events.", L" перед отчётом; переключитесь на Криминалистическое в Настройках для захвата всех событий."}},
        {"card.title.monitoring", {L"Actively Monitoring for Stutters...", L"Активный мониторинг провисаний..."}},
        {"card.subtitle.monitoring", {L"Trace buffers recording. Stutter events and root-cause diagnoses will appear here when detected.", L"Буферы трассировки записываются. События провисаний и анализ причин появятся здесь при обнаружении."}},
        {"card.title.starting", {L"Starting Trace Sessions...", L"Запуск сессий трассировки..."}},
        {"card.subtitle.starting", {L"Initializing kernel and user ETW event providers...", L"Инициализация поставщиков событий ETW ядра и пользовательского режима..."}},
        {"card.title.stopping", {L"Stopping Trace Sessions...", L"Остановка сессий трассировки..."}},
        {"card.subtitle.stopping", {L"Flushing in-flight buffers and stopping trace sessions...", L"Сброс буферов в полёте и остановка сессий трассировки..."}},
        {"card.title.no_events", {L"No Stutter Events Detected", L"Провисаний не обнаружено"}},
        {"card.subtitle.no_events", {L"Click 'Start' or press {hotkey} to monitor frame drops and ETW telemetry.", L"Нажмите 'Пуск' или {hotkey} для мониторинга потери кадров и телеметрии ETW."}},

        // ---------------------------------------------------------------
        // Trigger mode / detection preset
        // ---------------------------------------------------------------
        {"trigger.mode.static_auto", {L"Trigger Mode: Static (Auto Floor)", L"Режим триггера: Статический (Авто-порог)"}},
        {"trigger.mode.static_fps", {L"Trigger Mode: Static ({fps} FPS Floor)", L"Режим триггера: Статический (порог {fps} FPS)"}},
        {"detection.balanced", {L"Detection: Balanced", L"Обнаружение: Сбалансированный"}},
        {"detection.competitive", {L"Detection: Competitive", L"Обнаружение: Соревновательный"}},
        {"detection.conservative", {L"Detection: Conservative", L"Обнаружение: Консервативный"}},
        {"detection.forensic", {L"Detection: Forensic", L"Обнаружение: Криминалистический"}},
        {"detection.custom", {L"Detection: Custom", L"Обнаружение: Пользовательский"}},

        // ---------------------------------------------------------------
        // Inspector / report view
        // ---------------------------------------------------------------
        {"inspector.no_selection", {L"\r\n  No stutter event selected.\r\n\r\n", L"\r\n  Событие провисания не выбрано.\r\n\r\n"}},
        {"inspector.select_hint", {L"  Select an entry from the list above to inspect root-cause analysis, confidence factors, and supporting evidence timeline.\r\n", L"  Выберите запись из списка выше для просмотра анализа причин, коэффициентов достоверности и временной шкалы подтверждающих доказательств.\r\n"}},
        {"inspector.engine_logs_header", {L"  ------------------------------------------------------------------------------\r\n   ENGINE LOGS & DIAGNOSTIC MESSAGES:\r\n  ------------------------------------------------------------------------------\r\n", L"  ------------------------------------------------------------------------------\r\n   ЖУРНАЛЫ ДВИЖКА И ДИАГНОСТИЧЕСКИЕ СООБЩЕНИЯ:\r\n  ------------------------------------------------------------------------------\r\n"}},
        {"inspector.divider", {L"  ==============================================================================\r\n", L"  ==============================================================================\r\n"}},
        {"inspector.header", {L"   [DIAGNOSTIC REPORT INSPECTOR] Event #{id} | {timestamp}\r\n", L"   [ИНСПЕКТОР ДИАГНОСТИЧЕСКОГО ОТЧЁТА] Событие #{id} | {timestamp}\r\n"}},
        {"inspector.target_redacted", {L"  TARGET PROCESS:      [REDACTED] (PID: 0, TID: 0)\r\n", L"  ЦЕЛЕВОЙ ПРОЦЕСС:     [СКРЫТО] (PID: 0, TID: 0)\r\n"}},
        {"inspector.target_system", {L"  TARGET PROCESS:      System-Wide (Monitor All)\r\n", L"  ЦЕЛЕВОЙ ПРОЦЕСС:     Вся система (мониторинг всех)\r\n"}},
        {"inspector.target_named", {L"  TARGET PROCESS:      {process} (PID: {pid}, TID: {tid})\r\n", L"  ЦЕЛЕВОЙ ПРОЦЕСС:     {process} (PID: {pid}, TID: {tid})\r\n"}},
        {"inspector.audio_origin", {L"  AUDIO ORIGIN:        PID {pid}\r\n", L"  ИСТОЧНИК АУДИО:      PID {pid}\r\n"}},
        {"inspector.attribution", {L"  ATTRIBUTION:         {tag}", L"  АТРИБУЦИЯ:           {tag}"}},
        {"inspector.attribution_label", {L"  ATTRIBUTION:         ", L"  АТРИБУЦИЯ:           "}},
        {"inspector.attribution_redacted", {L" (REDACTED)\r\n", L" (СКРЫТО)\r\n"}},
        {"inspector.attribution_pid", {L" ({process} PID {pid})\r\n", L" ({process} PID {pid})\r\n"}},
        {"inspector.attribution_plain", {L" ({process})\r\n", L" ({process})\r\n"}},
        {"inspector.retained_frames", {L"  RETAINED FRAMES:     {count}\r\n", L"  СОХРАНЁННЫХ КАДРОВ:  {count}\r\n"}},
        {"inspector.trigger_cause", {L"  TRIGGER CAUSE:       {source} ({reason})\r\n", L"  ПРИЧИНА ТРИГГЕРА:    {source} ({reason})\r\n"}},
        {"inspector.baseline_delivery", {L"  BASELINE DELIVERY:   {fps} FPS ({ms} ms/frame, {ratio}x spike)\r\n", L"  БАЗОВАЯ ДОСТАВКА:    {fps} FPS ({ms} мс/кадр, {ratio}x скачок)\r\n"}},
        {"inspector.judder_span", {L"  JUDDER EPISODE SPAN: {ms} ms", L"  ДЛИТЕЛЬНОСТЬ ЭПИЗОДА ПРОВИСАНИЯ: {ms} мс"}},
        {"inspector.judder_alternations", {L" ({count} alternations", L" ({count} чередований"}},
        {"inspector.judder_swing", {L", peak swing {swing}%", L", пик размаха {swing}%"}},
        {"judder.alternations", {L"{alt} alternations · {swing}% swing", L"{alt} чередований · {swing}% размаха"}},
        {"inspector.judder_close", {L")\r\n", L")\r\n"}},
        {"inspector.audio_glitch", {L"  AUDIO GLITCH:        x{count} buffer underrun(s)\r\n", L"  СБОЙ АУДИО:          x{count} выпадений буфера\r\n"}},
        {"inspector.stutter_duration", {L"  STUTTER DURATION:    {ms} ms (Nominal: {nominal} ms, Effective: {effective} ms)\r\n", L"  ДЛИТЕЛЬНОСТЬ ПРОВИСАНИЯ: {ms} мс (Номинал: {nominal} мс, Эффективный: {effective} мс)\r\n"}},
        {"inspector.capture_window", {L"  CAPTURE WINDOW:      {pre} ms pre-trigger / {post} ms post-trigger\r\n", L"  ОКНО ЗАХВАТА:        {pre} мс до триггера / {post} мс после триггера\r\n"}},
        {"inspector.provider_tier", {L"  PROVIDER TIER:       {tier}\r\n", L"  УРОВЕНЬ ПОСТАВЩИКА:  {tier}\r\n"}},
        {"inspector.degraded_kernel", {L"[DEGRADED: Kernel ETW inactive]", L"[ОГРАНИЧЕНО: ETW ядра неактивно]"}},
        {"inspector.event_context", {L"  EVENT CONTEXT:       {context}\r\n", L"  КОНТЕКСТ СОБЫТИЯ:    {context}\r\n"}},
        {"inspector.context_conf", {L"{pct}% conf", L"уверенность {pct}%"}},
        {"inspector.context_present_shift", {L", present-mode shift", L", сдвиг режима вывода кадров"}},
        {"inspector.context_suppressed", {L", suppressed", L", подавлено"}},
        {"inspector.no_anomalies", {L"  ROOT-CAUSE DIAGNOSIS: No anomalies detected exceeding thresholds.\r\n", L"  АНАЛИЗ ПРИЧИН: Аномалий, превышающих пороги, не обнаружено.\r\n"}},
        {"inspector.ranked_header", {L"  RANKED ROOT-CAUSE DIAGNOSES:\r\n", L"  РАНЖИРОВАННЫЕ ВЕРСИИ ПРИЧИН:\r\n"}},
        {"inspector.rank_item", {L"  Rank #{rank} [{id}] ({hypothesis}) - {pct}% confidence\r\n", L"  Ранг #{rank} [{id}] ({hypothesis}) - достоверность {pct}%\r\n"}},
        {"inspector.confidence", {L"    Confidence: {pct}%\r\n", L"    Достоверность: {pct}%\r\n"}},
        {"inspector.summary", {L"    Summary: ", L"    Сводка: "}},
        {"inspector.timeline_header", {L"    Supporting Evidence Timeline ({count} items):\r\n", L"    Временная шкала подтверждений ({count} записей):\r\n"}},
        {"inspector.evidence_item", {L"      [{idx}] {offset} | {desc}\r\n", L"      [{idx}] {offset} | {desc}\r\n"}},
        {"inspector.module_suffix", {L" | Module: ", L" | Модуль: "}},
        {"inspector.duration_suffix", {L" | Duration: ", L" | Длительность: "}},
        {"inspector.ms_suffix", {L" ms", L" мс"}},
        {"inspector.core_suffix", {L" | Core: ", L" | Ядро: "}},
        {"inspector.offset_suffix", {L" | Offset: ", L" | Смещение: "}},
        {"inspector.metrics_header", {L"  FLIGHT RECORDER METRICS:\r\n", L"  МЕТРИКИ РЕГИСТРАТОРА СОБЫТИЙ:\r\n"}},
        {"inspector.metrics_total_events", {L"    Total Events: {count}\r\n", L"    Всего событий: {count}\r\n"}},
        {"inspector.metrics_inactive", {L"    (inactive)\r\n", L"    (неактивно)\r\n"}},
        {"inspector.metrics_dpc", {L"    DPC: {count}\r\n", L"    DPC: {count}\r\n"}},
        {"inspector.metrics_isr", {L"    ISR: {count}\r\n", L"    ISR: {count}\r\n"}},
        {"inspector.metrics_disk", {L"    Disk I/O: {count}\r\n", L"    Диск I/O: {count}\r\n"}},
        {"inspector.metrics_cswitch", {L"    CSwitch: {count}\r\n", L"    CSwitch: {count}\r\n"}},
        {"inspector.metrics_dxgi", {L"    DXGI Present: {count}\r\n", L"    DXGI Present: {count}\r\n"}},
        {"inspector.metrics_audio", {L"    Audio: {count}\r\n", L"    Аудио: {count}\r\n"}},
        {"inspector.metrics_buffer_drops", {L"    Buffer Drops: {count}\r\n", L"    Потери буфера: {count}\r\n"}},
        {"inspector.metrics_upstream_lost", {L"    Upstream Lost: {count}\r\n", L"    Потери выше по потоку: {count}\r\n"}},
        {"inspector.metrics_evictions", {L"    Evictions: {count}\r\n", L"    Вытеснения: {count}\r\n"}},
        {"inspector.metrics_ins_failures", {L"    Ins Failures: {count}\r\n", L"    Сбои инструментирования: {count}\r\n"}},
        {"inspector.title", {L"Diagnostic Report Inspector", L"Инспектор диагностического отчёта"}},
        {"inspector.redacted_short", {L"[REDACTED]", L"[СКРЫТО]"}},

        // ---------------------------------------------------------------
        // Settings dialog
        // ---------------------------------------------------------------
        {"settings.chk.sound", {L"Enable Sound Cues", L"Включить звуковые сигналы"}},
        {"settings.chk.redact", {L"Redact Personal Info (usernames & paths)", L"Скрывать личные данные (имена и пути)"}},
        {"settings.chk.audio", {L"Enable Audio Glitch Trigger", L"Включить триггер сбоев аудио"}},
        {"settings.chk.auto_save", {L"Auto-save Reports", L"Автосохранение отчётов"}},
        {"settings.chk.osd", {L"Enable In-Game OSD Toast", L"Включить экранное уведомление в игре"}},
        {"settings.chk.advanced", {L"Unlock Advanced Settings", L"Разблокировать расширенные настройки"}},
        {"settings.chk.judder", {L"Enable Presentation Judder Detection", L"Включить обнаружение провисаний кадра"}},
        {"settings.chk.transition_salience", {L"Suppress Loading / Transition Stutters (OSD & Benchmark)", L"Подавлять провисания при загрузке/переходах (OSD и бенчмарк)"}},
        {"settings.hotkey_placeholder", {L"Ctrl/Alt + ...", L"Ctrl/Alt + ..."}},
        {"settings.hotkey_ctrl", {L"Ctrl + ...", L"Ctrl + ..."}},
        {"settings.hotkey_alt", {L"Alt + ...", L"Alt + ..."}},
        {"settings.hotkey_shift", {L"Shift + ...", L"Shift + ..."}},
        {"settings.hotkey_invalid_key", {L"Ctrl/Alt + [Key]", L"Ctrl/Alt + [Клавиша]"}},
        {"settings.hint_static_only", {L"(N/A in Static Only mode)", L"(Недоступно в режиме Только статический)"}},
        {"settings.hint_custom_locked", {L"Custom profile active - click 'Unlock Advanced Settings' below to edit", L"Активен профиль пользователя - нажмите 'Разблокировать расширенные настройки' ниже для редактирования"}},
        {"settings.hint_preset_locked", {L"Preset locked - select Custom to edit (manual edits demote preset to Custom)", L"Предустановка заблокирована - выберите Пользовательскую для редактирования (ручные правки понижают предустановку до Пользовательской)"}},
        {"settings.advanced_warning_title", {L"Advanced Settings Safeguard", L"Защита расширенных настроек"}},
        {"settings.advanced_warning_body", {L"Modifying ETW provider tiers, buffer capacities, frame pacing triggers, or anomaly thresholds can impact diagnostic accuracy, memory consumption, or ETW tracing overhead.\n\nAre you sure you want to unlock advanced settings?", L"Изменение уровней поставщиков ETW, объёмов буферов, триггеров темпа кадров или порогов аномалий может повлиять на точность диагностики, потребление памяти или накладные расходы трассировки ETW.\n\nВы уверены, что хотите разблокировать расширенные настройки?"}},
        {"settings.label.ui_language", {L"UI Language", L"Язык интерфейса"}},
        {"settings.cue.auto_save_dir", {L"Default: %LOCALAPPDATA%\\Stuttometer\\Reports", L"По умолчанию: %LOCALAPPDATA%\\Stuttometer\\Reports"}},

        // Card headings
        {"settings.card.general", {L"General Preferences", L"Общие настройки"}},
        {"settings.card.advanced", {L"Advanced Engine & Buffer Tuning", L"Расширенная настройка движка и буферов"}},
        {"settings.card.pacing", {L"Frame Pacing & Judder Triggers", L"Триггеры синхронизации кадров и провисаний"}},
        {"settings.card.kernel", {L"Kernel & System Anomaly Thresholds", L"Пороги аномалий ядра и системы"}},

        // Card labels
        {"settings.lbl.format", {L"Format:", L"Формат:"}},
        {"settings.lbl.output_folder", {L"Output Folder:", L"Папка вывода:"}},
        {"settings.lbl.position", {L"Position:", L"Позиция:"}},
        {"settings.lbl.event_capture_windows", {L"Event Capture Windows", L"Окна захвата событий"}},
        {"settings.lbl.pre_event_unit", {L"50.0 \u2013 1000.0 ms", L"50.0 \u2013 1000.0 мс"}},
        {"settings.lbl.post_event_unit", {L"0.0 \u2013 200.0 ms", L"0.0 \u2013 200.0 мс"}},
        {"settings.lbl.trigger_cooldown_unit", {L"100 \u2013 10000 ms", L"100 \u2013 10000 мс"}},
        {"settings.lbl.spike_multiplier_unit", {L"1.2\u201310x", L"1.2\u201310x"}},
        {"settings.lbl.min_spike_delta_unit", {L"1\u201350ms", L"1\u201350мс"}},
        {"settings.lbl.min_alt_unit", {L"1\u201350", L"1\u201350"}},

        // Card 4 labels
        {"settings.lbl.cpu_gpu_pipeline", {L"CPU & GPU Pipeline", L"Конвейер CPU и GPU"}},
        {"settings.lbl.memory_storage", {L"Memory & Storage", L"Память и хранение"}},
        {"settings.lbl.dpc_spike", {L"Driver DPC Spike:", L"Всплеск DPC драйвера:"}},
        {"settings.lbl.isr_spike", {L"Driver ISR Spike:", L"Всплеск ISR драйвера:"}},
        {"settings.lbl.cswitch_preempt", {L"CSwitch Preempt:", L"Вытеснение при переключении контекста:"}},
        {"settings.lbl.smi_gap", {L"Hardware SMI Gap:", L"Интервал SMI:"}},
        {"settings.lbl.d3d12_pso", {L"D3D12 PSO Compile:", L"Компиляция PSO D3D12:"}},
        {"settings.lbl.disk_latency", {L"Disk Latency Stall:", L"Задержка диска:"}},
        {"settings.lbl.virtualalloc_stall", {L"VirtualAlloc Stall:", L"Задержка VirtualAlloc:"}},
        {"settings.lbl.working_set_trim", {L"WorkingSet Trim:", L"Обрезка рабочего набора:"}},
        {"settings.lbl.physical_mdl_stall", {L"Physical MDL Stall:", L"Задержка физического MDL:"}},
        {"settings.lbl.vram_demoted", {L"VRAM Demoted Limit:", L"Лимит вытеснённой VRAM:"}},

        // Message titles
        {"settings.msg.invalid_setting_title", {L"Invalid Setting", L"Некорректная настройка"}},

        // Tooltips
        {"settings.tooltip.buffer", {L"Number of event slots in the flight recorder ring. Higher = more history retained, more RAM used.", L"Количество слотов событий в буфере событий. Выше = больше истории, больше ОЗУ."}},
        {"settings.tooltip.tier", {L"Standard covers DPC/ISR/Disk I/O. Full adds Context Switch. Minimal is DXGI Present only.", L"Стандартный покрывает DPC/ISR/Диск I/O. Полный добавляет переключение контекста. Минимальный: только DXGI Present."}},
        {"settings.tooltip.dpc", {L"Duration above which a driver DPC routine is flagged as an anomaly.", L"Длительность выше которой процедура DPC драйвера помечается как аномалия."}},
        {"settings.tooltip.isr", {L"Duration above which a driver ISR routine is flagged as an anomaly.", L"Длительность выше которой процедура ISR драйвера помечается как аномалия."}},
        {"settings.tooltip.disk", {L"Duration above which a disk I/O request is flagged as an anomaly stall.", L"Длительность выше которой запрос дискового ввода-вывода помечается как аномальная задержка."}},
        {"settings.tooltip.cswitch", {L"Duration above which thread preemption is flagged as scheduling contention.", L"Длительность выше которой вытеснение потока помечается как конкуренция планировщика."}},
        {"settings.tooltip.smi", {L"Execution gap above which firmware System Management Interrupts (SMI) are flagged.", L"Пауза выполнения выше которой прерывания управления системой (SMI) прошивки помечаются."}},
        {"settings.tooltip.mem_alloc", {L"Minimum VirtualAlloc size that flags an allocation stall (MB).", L"Минимальный размер VirtualAlloc, при котором выделение памяти помечается как задержка (МБ)."}},
        {"settings.tooltip.mem_trim", {L"Minimum working set trim size that flags an OS memory pressure stall (MB).", L"Минимальный размер обрезки рабочего набора, при котором задержка давления памяти ОС помечается (МБ)."}},
        {"settings.tooltip.mem_phys", {L"Duration above which physical memory locking is flagged as high latency.", L"Длительность выше которой блокировка физической памяти помечается как высокая задержка."}},
        {"settings.tooltip.d3d12_pso", {L"Duration above which runtime D3D12 pipeline state object (PSO) compilation is flagged.", L"Длительность выше которой компиляция объекта состояния конвейера D3D12 (PSO) во время выполнения помечается."}},
        {"settings.tooltip.vram_demoted", {L"Amount of VRAM demoted to system RAM that flags a paging stall (MB).", L"Количество видеопамяти, перемещённой в системную ОЗУ, при котором задержка подкачки помечается (МБ)."}},
        {"settings.tooltip.spike_mult", {L"Frame time ratio relative to rolling baseline that flags a pacing spike.", L"Отношение времени кадра к скользящему базовому значению, при котором помечается скачок темпа."}},
        {"settings.tooltip.min_delta", {L"Minimum absolute millisecond spike difference required above baseline.", L"Минимальная абсолютная разница в миллисекундах скачка над базовым значением."}},
        {"settings.tooltip.jud_min_alt", {L"Minimum consecutive short/long frame alternations to constitute a judder episode.", L"Минимальное количество подряд идущих чередований коротких/длинных кадров для эпизодов провисаний."}},
        {"settings.tooltip.sound", {L"Plays audible synthesized cue when capture starts or stops.", L"Воспроизводит слышимый синтезированный сигнал при начале или остановке захвата."}},
        {"settings.tooltip.redact", {L"Redacts user paths and identifiable details in exported reports.", L"Замаскировывает пользовательские пути и идентифицирующие детали в экспортированных отчётах."}},
        {"settings.tooltip.audio", {L"Enables audio buffer underrun glitch capture and correlation.", L"Включает захват и корреляцию сбоев недозагрузки буфера аудио."}},
        {"settings.tooltip.osd", {L"Displays in-game toast notifications when stutters occur. May be suppressed by some games in exclusive fullscreen (borderless windowed mode ensures visibility).", L"Отображает уведомления в игре при возникновении провисаний. Некоторые игры в режиме exclusive fullscreen могут подавлять их (режим без рамок гарантирует видимость)."}},

        // Format units
        {"fmt.microseconds", {L"\u00B5s", L"мкс"}},
        {"fmt.megabytes", {L"MB", L"МБ"}},
        {"settings.lbl.hotkey", {L"Capture Hotkey:", L"Горячая клавиша захвата:"}},
        {"settings.lbl.scale", {L"Scale:", L"Масштаб:"}},
        {"settings.lbl.provider_tier", {L"Provider Tier:", L"Уровень поставщика:"}},
        {"settings.lbl.buffer_capacity", {L"Buffer Capacity:", L"Ёмкость буфера:"}},
        {"settings.lbl.pre_event_window", {L"Pre-Event Window:", L"Окно до события:"}},
        {"settings.lbl.pre_event_unit", {L"50.0 \u2013 1000.0 ms", L"50.0 \u2013 1000.0 мс"}},
        {"settings.lbl.post_event_window", {L"Post-Event Window:", L"Окно после события:"}},
        {"settings.lbl.post_event_unit", {L"0.0 \u2013 200.0 ms", L"0.0 \u2013 200.0 мс"}},
        {"settings.lbl.trigger_cooldown", {L"Trigger Cooldown:", L"Задержка триггера:"}},
        {"settings.lbl.trigger_cooldown_unit", {L"100 \u2013 10000 ms", L"100 \u2013 10000 мс"}},
        {"settings.lbl.detection_preset", {L"Detection Preset:", L"Предустановка обнаружения:"}},
        {"settings.lbl.trigger_mode", {L"Trigger Mode:", L"Режим триггера:"}},
        {"settings.lbl.sensitivity_profile", {L"Sensitivity Profile:", L"Профиль чувствительности:"}},
        {"settings.lbl.target_fps_floor", {L"Target FPS Floor:", L"Нижний порог FPS:"}},
        {"settings.lbl.target_fps_auto_hint_target", {L"Auto (Target display: %d Hz)", L"Авто (дисплей цели: %d Гц)"}},
        {"settings.lbl.target_fps_auto_hint_primary", {L"Auto (Primary display: %d Hz)", L"Авто (первичный дисплей: %d Гц)"}},
        {"settings.lbl.target_fps_range_high", {L"10 \u2013 500 FPS (High floor: high sensitivity)", L"10 \u2013 500 FPS (Высокий порог: высокая чувствительность)"}},
        {"settings.lbl.target_fps_range_manual", {L"10 \u2013 500 FPS (Manual floor)", L"10 \u2013 500 FPS (Ручной порог)"}},
        {"settings.lbl.spike_multiplier", {L"Spike Multiplier:", L"Множитель скачка:"}},
        {"settings.lbl.spike_multiplier_unit", {L"1.2\u201310x", L"1.2\u201310x"}},
        {"settings.lbl.min_spike_delta", {L"Min Spike Delta:", L"Мин. дельта скачка:"}},
        {"settings.lbl.min_spike_delta_unit", {L"1\u201350ms", L"1\u201350мс"}},
        {"settings.lbl.min_alt", {L"Min Alternations:", L"Мин. чередований:"}},
        {"settings.lbl.min_alt_unit", {L"1\u201350", L"1\u201350"}},
        {"settings.btn.reset_defaults", {L"Reset Defaults", L"Сброс по умолчанию"}},
        {"settings.btn.cancel", {L"Cancel", L"Отмена"}},
        {"settings.btn.save_apply", {L"Save & Apply", L"Сохранить и применить"}},
        {"settings.btn.browse", {L"Browse", L"Обзор"}},
        {"settings.dlg.title", {L"Stuttometer Settings", L"Настройки Stuttometer"}},
        {"settings.dlg.auto_save_title", {L"Select Stuttometer Auto-Save Reports Folder", L"Выберите папку автосохранения отчётов Stuttometer"}},
        {"settings.msg.invalid_fps", {L"Please enter a valid Target FPS Floor between 10 and 500, or 'Auto'.", L"Введите корректный нижний порог FPS от 10 до 500 или 'Авто'."}},
        {"settings.msg.invalid_spike_mult", {L"Please enter a valid Spike Multiplier between 1.2 and 10.0.", L"Введите корректный множитель скачка от 1.2 до 10.0."}},
        {"settings.msg.invalid_min_delta", {L"Please enter a valid Min Spike Delta between 1.0 and 50.0 ms.", L"Введите корректное значение мин. дельты скачка от 1.0 до 50.0 мс."}},
        {"settings.msg.invalid_judder_alt", {L"Please enter a valid Judder Min Alternations integer between 1 and 50.", L"Введите корректное целое число мин. чередований от 1 до 50."}},
        {"settings.msg.hotkey_conflict_title", {L"Hotkey Conflict", L"Конфликт горячей клавиши"}},
        {"settings.msg.hotkey_conflict_body", {L"Warning: The shortcut {hotkey} is currently in use by another application. Shortcut toggle capture will not be active until a different key is selected.", L"Предупреждение: комбинация {hotkey} уже используется другим приложением. Переключение захвата по ярлыку не будет активным, пока не будет выбрана другая клавиша."}},

        // ---------------------------------------------------------------
        // Settings combo / dropdown items
        // ---------------------------------------------------------------
        {"settings.scale.small", {L"Small (100%)", L"Маленький (100%)"}},
        {"settings.scale.medium", {L"Medium (125%)", L"Средний (125%)"}},
        {"settings.scale.large", {L"Large (150%)", L"Большой (150%)"}},
        {"settings.autosave.per_trigger", {L"Per-Trigger (JSON+CSV)", L"По срабатыванию (JSON+CSV)"}},
        {"settings.autosave.session_bundle", {L"Session Bundle (JSONL)", L"Пакет сессии (JSONL)"}},
        {"settings.osd.pos.top_right", {L"Top-Right", L"Справа вверху"}},
        {"settings.osd.pos.bottom_right", {L"Bottom-Right", L"Справа внизу"}},
        {"settings.osd.pos.top_left", {L"Top-Left", L"Слева вверху"}},
        {"settings.osd.pos.bottom_left", {L"Bottom-Left", L"Слева внизу"}},
        {"settings.tier.standard", {L"Standard (Recommended)", L"Стандартный (рекомендуется)"}},
        {"settings.tier.full", {L"Full (adds Context Switch)", L"Полный (добавляет переключение контекста)"}},
        {"settings.tier.minimal", {L"Minimal (DXGI Present only)", L"Минимальный (только DXGI Present)"}},
        {"settings.buffer.65536", {L"65,536 slots (~4 MB RAM)", L"65 536 слотов (~4 МБ ОЗУ)"}},
        {"settings.buffer.131072", {L"131,072 slots (~8 MB RAM)", L"131 072 слота (~8 МБ ОЗУ)"}},
        {"settings.buffer.262144", {L"262,144 slots (~16 MB RAM) [Default]", L"262 144 слота (~16 МБ ОЗУ) [по умолчанию]"}},
        {"settings.buffer.524288", {L"524,288 slots (~33 MB RAM)", L"524 288 слотов (~33 МБ ОЗУ)"}},
        {"settings.buffer.1048576", {L"1,048,576 slots (~67 MB RAM)", L"1 048 576 слотов (~67 МБ ОЗУ)"}},
        {"settings.preset.balanced", {L"Balanced (General Gaming)", L"Сбалансированный (общий гейминг)"}},
        {"settings.preset.competitive", {L"Competitive (High Refresh / Esports)", L"Соревновательный (высокая частота / киберспорт)"}},
        {"settings.preset.conservative", {L"Conservative (High Floor / Minimal Alerts)", L"Консервативный (высокий порог / минимум оповещений)"}},
        {"settings.preset.forensic", {L"Forensic (Full Micro-Stutter Analysis)", L"Криминалистический (полный анализ микропровисаний)"}},
        {"settings.preset.custom", {L"Custom", L"Пользовательский"}},
        {"settings.trigger.hybrid", {L"Hybrid (Relative + Judder) [Default]", L"Гибридный (относительный + провисаний) [по умолчанию]"}},
        {"settings.trigger.dynamic_only", {L"Dynamic Only (Relative & Judder)", L"Только динамический (относительный и провисаний)"}},
        {"settings.trigger.static_fps_only", {L"Static FPS Floor Only", L"Только статический порог FPS"}},
        {"settings.pacing.auto_adaptive", {L"Auto-Adaptive (Dynamic Baseline)", L"Авто-адаптивный (динамическая база)"}},
        {"settings.pacing.high_refresh", {L"High-Refresh / Low-Latency (%.1fx / %.1fms)", L"Высокая частота / низкая задержка (%.1fx / %.1fмс)"}},
        {"settings.pacing.conservative", {L"Standard Presentation (Console Parity: %.1fx / %.1fms)", L"Стандартный режим вывода (как на консолях: %.1fx / %.1fмс)"}},
        {"settings.pacing.custom", {L"Custom", L"Пользовательский"}},

        // ---------------------------------------------------------------
        // Attribution tags
        // ---------------------------------------------------------------
        {"attr.game_engine", {L"Game Engine", L"Игровой движок"}},
        {"attr.dwm_composition", {L"DWM Composition", L"Композиция DWM"}},
        {"attr.external_contention", {L"External Contention", L"Внешние конфликты"}},
        {"attr.unknown", {L"Unknown", L"Неизвестно"}},

        // ---------------------------------------------------------------
        // Time / duration formatting
        // ---------------------------------------------------------------
        {"fmt.seconds", {L" s", L" с"}},
        {"fmt.milliseconds", {L" ms", L" мс"}},
        {"fmt.ms_plain", {L"{ms} ms", L"{ms} мс"}},

        // ---------------------------------------------------------------
        // Benchmark view
        // ---------------------------------------------------------------
        {"benchmark.copy_summary", {L"Copy Summary", L"Копировать сводку"}},
        {"benchmark.export_json", {L"Export JSON", L"Экспорт JSON"}},
        {"benchmark.reset", {L"Reset", L"Сбросить"}},
        {"benchmark.close", {L"Close", L"Закрыть"}},
        {"benchmark.reset_title", {L"Reset Session Benchmark", L"Сбросить бенчмарк сессии"}},
        {"benchmark.reset_body", {L"This will permanently clear all session benchmark data, including frame pacing statistics and cumulative root-cause attribution.\n\nContinue?", L"Это безвозвратно очистит все данные бенчмарка сессии, включая статистику темпа кадров и накопленную атрибуцию причин.\n\nПродолжить?"}},
        {"benchmark.window_title", {L"Session Summary", L"Сводка сессии"}},
        {"benchmark.all_processes_monitor_all", {L"All Processes (Monitor All)", L"Все процессы (мониторинг всех)"}},
        {"benchmark.no_active_session", {L"No Active Capture Session", L"Нет активной сессии захвата"}},
        {"benchmark.pid_suffix", {L" (PID: {pid})", L" (PID: {pid})"}},
        {"benchmark.pid_prefix", {L"PID: {pid}", L"PID: {pid}"}},
        {"benchmark.monitor_all_stutters_audio", {L"Monitor-All  |  Stutters: {stutters}  |  Audio: {audio}", L"Все процессы  |  Провисания: {stutters}  |  Аудио: {audio}"}},
        {"benchmark.monitor_all_stutters", {L"Monitor-All  |  Stutters Detected: {stutters}", L"Все процессы  |  Обнаружено провисаний: {stutters}"}},
        {"benchmark.waiting_for_proc", {L"Waiting for {proc}...", L"Ожидание {proc}..."}},
        {"benchmark.session_active_system", {L"Session active - monitoring system-wide", L"Сессия активна - мониторинг всей системы"}},
        {"benchmark.session_active_waiting", {L"Session active - waiting for frames...", L"Сессия активна - ожидание кадров..."}},
        {"benchmark.session_idle", {L"Session idle - click Start to begin monitoring", L"Сессия неактивна - нажмите Пуск для начала мониторинга"}},
        {"benchmark.duration_stats_audio", {L"Duration: {duration}  |  Total Frames: {frames}  |  Stutters: {stutters}  |  Audio: {audio}", L"Длительность: {duration}  |  Всего кадров: {frames}  |  Провисания: {stutters}  |  Аудио: {audio}"}},
        {"benchmark.duration_stats", {L"Duration: {duration}  |  Total Frames: {frames}  |  Stutters Detected: {stutters}", L"Длительность: {duration}  |  Всего кадров: {frames}  |  Обнаружено провисаний: {stutters}"}},
        {"benchmark.kpi.avg_fps", {L"Avg FPS", L"Средний FPS"}},
        {"benchmark.kpi.low_1", {L"1% Low", L"1% низких"}},
        {"benchmark.kpi.low_01", {L"0.1% Low", L"0.1% низких"}},
        {"benchmark.kpi.total_stall", {L"Total Stall", L"Общая задержка"}},
        {"benchmark.kpi.worst_stutter", {L"Worst Stutter", L"Худшее провисание"}},
        {"benchmark.kpi.minor_filtered", {L"Minor (Filtered)", L"Мелкие (отфильтровано)"}},
        {"benchmark.cadence.title", {L"Presentation Cadence", L"Ритм смены кадров"}},
        {"benchmark.cadence.select_target", {L"Select a target process on the main dashboard to track presentation cadence.", L"Выберите целевой процесс на главной панели для отслеживания темпа смены кадров."}},
        {"benchmark.cadence.monitor_all", {L"Cadence telemetry is tracked per-process (select a target process for pacing analysis).", L"Телеметрия темпа смены кадров отслеживается для каждого процесса отдельно (выберите целевой процесс для анализа темпа)."}},
        {"benchmark.cadence.waiting", {L"Waiting for frame telemetry (\u22658 frames required for baseline)...", L"Ожидание телеметрии кадров (для базовой линии нужно \u22658 кадров)..."}},
        {"benchmark.pending_warmup", {L"Pending warmup (\u22658 frames)", L"Ожидание прогрева (\u22658 кадров)"}},
        {"benchmark.dyn_trigger_ratio", {L"\u2265 {ms} ms ({ratio}\u00D7)", L"\u2265 {ms} мс ({ratio}\u00D7)"}},
        {"benchmark.dyn_trigger", {L"\u2265 {ms} ms", L"\u2265 {ms} мс"}},
        {"benchmark.bind_floor_dynamic", {L"\u2265 {ms} ms (Dynamic)", L"\u2265 {ms} мс (динамический)"}},
        {"benchmark.bind_floor_static", {L"\u2265 {ms} ms (Static)", L"\u2265 {ms} мс (статический)"}},
        {"benchmark.static_threshold_value", {L"\u2265 {static} ms ({base} ms + 5% margin)", L"\u2265 {static} мс ({base} мс + запас 5%)"}},
        {"benchmark.lbl.baseline", {L"Baseline Cadence", L"Базовый темп"}},
        {"benchmark.lbl.dynamic_trigger", {L"Dynamic Trigger", L"Динамический триггер"}},
        {"benchmark.lbl.static_threshold", {L"Static Threshold", L"Статический порог"}},
        {"benchmark.lbl.active_profile", {L"Active Profile", L"Активный профиль"}},
        {"benchmark.lbl.binding_floor", {L"Binding Floor", L"Динамический порог"}},
        {"benchmark.lbl.unfocused_skip", {L"Unfocused Skip", L"Пропуск без фокуса"}},
        {"benchmark.unfocused_frames", {L"{count} frames", L"{count} кадров"}},
        {"benchmark.top_causes", {L"Top Stutter Causes", L"Основные причины провисаний"}},
        {"benchmark.meta.judder_periodic", {L"Judder: {ep} ep ({ms} ms)  |  Periodic: {matched}/{total} every ~{interval}s (\u00B1{jitter}s)", L"Провисание: {ep} эпизодов ({ms} мс)  |  Периодичность: {matched}/{total} каждые ~{interval} с (\u00B1{jitter} с)"}},
        {"benchmark.meta.judder", {L"Judder: {ep} episode(s), {ms} ms total span (worst {worst} ms)", L"Провисание: {ep} эпизод(ов), общий размах {ms} мс (худший {worst} мс)"}},
        {"benchmark.meta.periodic", {L"Periodic: {matched}/{total} every ~{interval}s (\u00B1{jitter}s)", L"Периодичность: {matched}/{total} каждые ~{interval} с (\u00B1{jitter} с)"}},
        {"benchmark.col.hypothesis", {L"HYPOTHESIS", L"ГИПОТЕЗА"}},
        {"benchmark.col.top_driver", {L"TOP DRIVER", L"ОСНОВНОЙ ДРАЙВЕР"}},
        {"benchmark.col.count", {L"COUNT", L"КОЛ-ВО"}},
        {"benchmark.col.total_stall", {L"TOTAL STALL", L"ОБЩАЯ ЗАДЕРЖКА"}},
        {"benchmark.col.stall_pct", {L"STALL %", L"ДОЛЯ ЗАДЕРЖКИ"}},
        {"benchmark.empty.no_data", {L"No session telemetry recorded yet.", L"Телеметрия сессии ещё не записана."}},
        {"benchmark.empty.no_stutters", {L"No stutters recorded in current session. Frame pacing is smooth.", L"В текущей сессии провисаний не зарегистрировано. Ритм смены кадров плавный."}},

        // ---------------------------------------------------------------
        // Shared
        // ---------------------------------------------------------------
        {"common.none", {L"None", L"Нет"}},

        // ---------------------------------------------------------------
        // Pacing profiles
        // ---------------------------------------------------------------
        {"pacing.auto_adaptive", {L"Auto-Adaptive", L"Авто-адаптивный"}},
        {"pacing.high_refresh", {L"High-Refresh / Low-Latency", L"Высокая частота / низкая задержка"}},
        {"pacing.conservative", {L"Standard Presentation (Console Parity)", L"Стандартный режим вывода (как на консолях)"}},
        {"pacing.custom", {L"Custom", L"Пользовательский"}},

        // ---------------------------------------------------------------
        // Export / file dialogs
        // ---------------------------------------------------------------
        {"export.copied", {L"Copied \u2713", L"Скопировано \u2713"}},
        {"export.failed", {L"Failed \u2715", L"Ошибка \u2715"}},
        {"export.exported", {L"Exported \u2713", L"Экспортировано \u2713"}},
        {"export.filter.json", {L"JSON Files (*.json)|*.json|All Files (*.*)|*.*", L"Файлы JSON (*.json)|*.json|Все файлы (*.*)|*.*"}},
        {"export.filter.png", {L"PNG Image (*.png)|*.png|All Files (*.*)|*.*", L"Изображение PNG (*.png)|*.png|Все файлы (*.*)|*.*"}},

        // ---------------------------------------------------------------
        // OSD toast
        // ---------------------------------------------------------------
        {"osd.audio_glitch", {L"AUDIO GLITCH (x{count})", L"СБОЙ АУДИО (x{count})"}},
        {"osd.stutter_ms", {L"{ms} ms STUTTER", L"{ms} мс ПРОВИСАНИЕ"}},
        {"osd.confidence", {L"{pct}% CONF", L"{pct}% ДОВЕРИЕ"}},
        {"osd.culprit_sep", {L": ", L": "}},
        {"osd.no_hypothesis", {L"No diagnosis hypothesis", L"Нет гипотезы диагноза"}},
        {"osd.class_name", {L"StuttometerOSDToast", L"StuttometerOSDToast"}},

        // ---------------------------------------------------------------
        // Language
        // ---------------------------------------------------------------
        {"lang.english", {L"English", L"Английский"}},
        {"lang.russian", {L"Russian", L"Русский"}},
        {"lang.label", {L"UI Language", L"Язык интерфейса"}},

        // ---------------------------------------------------------------
        // Config notices
        // ---------------------------------------------------------------
        {"config.threshold_notice", {
            L"[CONFIG] Notice: Configured stutter threshold ({threshold} ms) is >2.0x the detected display refresh interval ({interval} ms, {hz} Hz). Stutters under {threshold} ms will not be reported.",
            L"[КОНФИГ] Примечание: Настроенный порог провисания ({threshold} мс) превышает интервал обновления дисплея более чем в 2.0 раза ({interval} мс, {hz} Гц). Провисания короче {threshold} мс не будут зарегистрированы."
        }},

        // ---------------------------------------------------------------
        // Main window buttons & labels
        // ---------------------------------------------------------------
        {"btn.settings", {L"Settings", L"Настройки"}},
        {"btn.session_summary", {L"Session Summary", L"Сводка сессии"}},
        {"btn.browse", {L"Browse", L"Обзор"}},
        {"btn.start", {L"Start", L"Пуск"}},
        {"btn.stop", {L"Stop", L"Стоп"}},
        {"btn.clear", {L"Clear", L"Очистить"}},
        {"btn.copy_card", {L"Copy Card", L"Копировать карточку"}},
        {"btn.export_card", {L"Export Card", L"Экспортировать карточку"}},
        {"btn.copy_json", {L"Copy JSON", L"Копировать JSON"}},
        {"btn.export_json", {L"Export JSON", L"Экспортировать JSON"}},
        {"lbl.target", {L"Target:", L"Цель:"}},
        {"lbl.show", {L"Show:", L"Показывать:"}},

        // ---------------------------------------------------------------
        // Messages / dialogs
        // ---------------------------------------------------------------
        {"msg.capture_already_active", {L"Capture session is already active or starting.", L"Сессия захвата уже активна или запускается."}},
        {"msg.capture_notice_title", {L"Capture Notice", L"Уведомление о захвате"}},
        {"msg.select_target_executable", {L"Select Target Executable", L"Выберите целевой исполняемый файл"}},
        {"msg.error_window_class", {L"Failed to register window class.", L"Не удалось зарегистрировать класс окна."}},
        {"msg.error_window_create", {L"Failed to create main application window.", L"Не удалось создать главное окно приложения."}},
        {"msg.error_title", {L"Error", L"Ошибка"}},
        {"msg.main_window_title", {L"Stuttometer - Real-Time ETW Stutter & Glitch Diagnostic Utility", L"Stuttometer - утилита диагностики провисаний и сбоев в реальном времени через ETW Windows"}},

        // ---------------------------------------------------------------
        // Severity filter combobox
        // ---------------------------------------------------------------
        {"sev.all", {L"All Events", L"Все события"}},
        {"sev.noticeable_severe", {L"Noticeable & Severe", L"Заметные и серьёзные"}},
        {"sev.severe_only", {L"Severe Only", L"Только серьёзные"}},

        // ---------------------------------------------------------------
        // Process names
        // ---------------------------------------------------------------
        {"proc.all_processes", {L"All Processes (System-Wide)", L"Все процессы (вся система)"}},
        {"proc.target", {L"Target", L"Цель"}},
        {"proc.redacted", {L"Process_REDACTED", L"Процесс [СКРЫТО]"}},
        {"proc.system_audio", {L"System Audio", L"Системное аудио"}},
        {"proc.desktop_dwm", {L"Desktop (DWM)", L"Рабочий стол (DWM)"}},
        {"proc.system_wide", {L"System-Wide", L"Вся система"}},

        // ---------------------------------------------------------------
        // ListView column headers
        // ---------------------------------------------------------------
        {"col.id", {L"#", L"#"}},
        {"col.time_utc", {L"Time (UTC)", L"Время (UTC)"}},
        {"col.target_process", {L"Target Process", L"Целевой процесс"}},
        {"col.trigger_reason", {L"Trigger Reason", L"Причина триггера"}},
        {"col.duration", {L"Duration", L"Длительность"}},
        {"col.culprit_hypothesis", {L"Primary Culprit / Hypothesis", L"Основная причина / гипотеза"}},
        {"col.confidence", {L"Confidence", L"Достоверность"}},

        // ---------------------------------------------------------------
        // Status bar / session states
        // ---------------------------------------------------------------
        {"status.capturing", {L"CAPTURING (Kernel + User Active)", L"ЗАХВАТ (ядро + пользовательский режим)"}},
        {"status.degraded_user_only", {L"DEGRADED (User-Only - No Kernel ETW)", L"ОГРАНИЧЕНО (Только пользовательский режим - нет ETW ядра)"}},
        {"status.degraded_kernel_only", {L"DEGRADED (Kernel-Only - No User ETW)", L"ОГРАНИЧЕНО (Только ядро - нет пользовательского ETW)"}},
        {"status.waiting_armed", {L"WAITING (Armed for {target})", L"ОЖИДАНИЕ (Цель: {target})"}},
        {"status.degraded_suffix", {L" [DEGRADED]", L" [ОГРАНИЧЕНО]"}},
        {"status.idle_session_complete", {L"IDLE (Session Complete)", L"ОЖИДАНИЕ (Сессия завершена)"}},
        {"status.idle_session_complete_degraded", {L"IDLE (Session Complete - Degraded)", L"ОЖИДАНИЕ (Сессия завершена - с ограничениями)"}},
        {"status.idle_ready_degraded", {L"IDLE (Ready - Last session degraded)", L"ОЖИДАНИЕ (Готов - последняя сессия с ограничениями)"}},
        {"status.idle_ready", {L"IDLE (Ready to monitor)", L"ОЖИДАНИЕ (Готов к мониторингу)"}},

        // ---------------------------------------------------------------
        // ETW error messages
        // ---------------------------------------------------------------
        {"etw.access_denied", {L"Error 5: Access denied - run as Administrator", L"Ошибка 5: Доступ запрещён - запустите от имени администратора"}},
        {"etw.session_owned", {L"Error 183: Session owned by another tool, e.g. WPA/PresentMon/AV", L"Ошибка 183: Сессия принадлежит другому инструменту, например WPA/PresentMon/AV"}},
        {"etw.resource_limit", {L"Error 1450: ETW session or system logger slot limit reached", L"Ошибка 1450: Достигнут лимит слотов сеанса ETW или системного логгера"}},
        {"etw.provider_not_found", {L"Error 1168: Required ETW provider or schema not found", L"Ошибка 1168: Требуемый поставщик ETW или схема не найдены"}},

        // ---------------------------------------------------------------
        // Degraded banner
        // ---------------------------------------------------------------
        {"banner.kernel_inactive", {L"Kernel ETW inactive", L"ETW ядра неактивно"}},
        {"banner.user_inactive", {L"User ETW inactive", L"Пользовательский ETW неактивен"}},
        {"banner.consumer_stopped", {L"consumer stopped unexpectedly", L"потребитель неожиданно остановился"}},
        {"banner.disabled_full", {L"DPC/ISR, Disk, CSwitch, Page Fault disabled.", L"DPC/ISR, Диск, Переключение контекста, Ошибки страниц отключены."}},
        {"banner.disabled_partial", {L"DPC/ISR, Disk, Page Fault disabled.", L"DPC/ISR, Диск, Ошибки страниц отключены."}},
        {"banner.dxgi_disabled", {L"DXGI Present, Audio, DxgKrnl, DWM disabled.", L"DXGI Present, Аудио, DxgKrnl, DWM отключены."}},

        // ---------------------------------------------------------------
        // Hotkey warning
        // ---------------------------------------------------------------
        {"warn.hotkey_in_use", {L"[WARN] Hotkey {hotkey} is in use by another application.", L"[ПРЕДУПРЕЖДЕНИЕ] Горячая клавиша {hotkey} занята другим приложением."}},

        // ---------------------------------------------------------------
        // Card renderer strings
        // ---------------------------------------------------------------
        {"card.footer.stuttometer", {L"Stuttometer - Real-Time Windows ETW Stutter & Glitch Diagnostic Utility", L"Stuttometer - Утилита диагностики провисаний и сбоев в реальном времени через ETW Windows"}},
        {"card.footer.github", {L"github.com/xdr0p/stuttometer", L"github.com/xdr0p/stuttometer"}},
        {"card.graph.audio_timeline", {L"Audio Underrun Timeline", L"Временная шкала сбоя буфера аудио"}},
        {"card.graph.frame_pacing_timeline", {L"Frame Pacing Timeline", L"Временная шкала темпа кадров"}},
        {"card.graph.no_frames", {L"No frame timeline points recorded in retained window", L"В удерживаемом окне не записано точек временной шкалы кадров"}},
        {"card.audio_msg", {L"Audio buffer underrun captured via Microsoft-Windows-Audio", L"Сбой буфера аудио, захваченный через Microsoft-Windows-Audio"}},

        // KPI titles
        {"kpi.judder_span", {L"Judder Span", L"Размах провисания"}},
        {"kpi.stall_duration", {L"Stall Duration", L"Длительность задержки"}},
        {"kpi.effective_framerate", {L"Effective Framerate", L"Эффективный FPS"}},
        {"kpi.trigger", {L"Trigger", L"Триггер"}},
        {"kpi.execution_thread", {L"Execution Thread", L"Поток выполнения"}},

        // Audio glitch labels
        {"audio.glitch_x", {L"Glitch (x{count})", L"Сбой (x{count})"}},
        {"audio.buffer_underrun", {L"Audio buffer underrun", L"Сбой буфера аудио"}},

        // FPS labels
        {"fps.n_a", {L"N/A", L"Н/Д"}},
        {"fps.audio_only", {L"Audio-only event", L"Только аудио-событие"}},
        {"fps.no_samples", {L"No frame timeline samples", L"Нет образцов временной шкалы кадров"}},
        {"fps.zero_duration", {L"Zero frame duration", L"Нулевая длительность кадра"}},
        {"fps.baseline_unavailable", {L"Baseline framerate unavailable", L"Базовая частота кадров недоступна"}},
        {"fps.within_baseline", {L"Within baseline", L"В пределах базового значения"}},
        {"fps.single_frame_stall", {L"Single-frame stall", L"Задержка одного кадра"}},
        {"fps.na_arrow", {L"N/A \u2192 {fps} FPS", L"Н/Д \u2192 {fps} FPS"}},
        {"fps.arrow", {L"{base} \u2192 {stall} FPS", L"{base} \u2192 {stall} FPS"}},

        // Confidence
        {"conf.unconfirmed", {L"Unconfirmed", L"Неподтверждённо"}},
        {"conf.pct", {L"{pct}% Confidence", L"{pct}% достоверности"}},

        // Degraded warnings
        {"warn.degraded_kernel_loss", {L"[!] Degraded Capture: Kernel ETW inactive | Telemetry Loss: %llu event(s)", L"[!] Ограниченный захват: ETW ядра неактивно | Потеря телеметрии: %llu (события)"}},
        {"warn.degraded_telemetry_loss", {L"[!] Telemetry Loss: %llu event(s) dropped upstream", L"[!] Потеря телеметрии: %llu (события пропущены выше по потоку)"}},
        {"warn.degraded_kernel_full", {L"[!] Degraded Capture: Kernel ETW inactive (DPC/ISR, Disk, CSwitch, Page Fault unavailable)", L"[!] Ограниченный захват: ETW ядра неактивно (DPC/ISR, Диск, Переключение контекста, Ошибки страниц недоступны)"}},
        {"warn.degraded_kernel_partial", {L"[!] Degraded Capture: Kernel ETW inactive (DPC/ISR, Disk, Page Fault unavailable)", L"[!] Ограниченный захват: ETW ядра неактивно (DPC/ISR, Диск, Ошибки страниц недоступны)"}},

        // Diagnosis
        {"diag.no_conclusive", {L"No conclusive diagnosis available for this event.", L"Для этого события нет доступного окончательного диагноза."}},
        {"diag.unattributed", {L"Unattributed Anomaly", L"Неатрибутированная аномалия"}},

        // Thread / CPU
        {"cpu.core", {L"CPU Core {index}", L"Ядро CPU {index}"}},
        {"tid.redacted", {L"TID [REDACTED]", L"TID [СКРЫТО]"}},
        {"tid.na", {L"TID N/A", L"TID Н/Д"}},
        {"tid.tid", {L"TID {tid}", L"TID {tid}"}},

        // Event context
        {"ctx.loading_screen", {L"Loading Screen", L"Экран загрузки"}},
        {"ctx.state_transition", {L"State Transition", L"Переход состояния"}},

        {"frame.singular", {L"{count} frame", L"{count} кадр"}},
        {"frame.plural", {L"{count} frames", L"{count} кадров"}},

        {"timeline.window", {L" \u00B7 {span} window", L" \u00B7 окно {span}"}},
        {"timeline.avg_ms", {L" \u00B7 avg {ms} ms", L" \u00B7 ср. {ms} мс"}},
        {"timeline.range_ms", {L" \u00B7 0\u2013{max} ms", L" \u00B7 0\u2013{max} мс"}},

        {"ratio.over_baseline", {L"%.2fx over %.1f ms baseline", L"%.2fx над базой %.1f мс"}},
        {"ratio.spike", {L"%.2fx spike ratio", L"%.2fx коэффициент скачка"}},

        {"fps.drop_pct", {L"-%.1f%% drop during stall", L"-%.1f%% падение во время задержки"}},

        // Hotkey display
        {"hk.ctrl", {L"Ctrl+", L"Ctrl+"}},
        {"hk.shift", {L"Shift+", L"Shift+"}},
        {"hk.alt", {L"Alt+", L"Alt+"}},
        {"hk.win", {L"Win+", L"Win+"}},
        {"hk.pause", {L"Pause", L"Пауза"}},
        {"hk.scrolllock", {L"ScrollLock", L"ScrollLock"}},
        {"hk.insert", {L"Insert", L"Insert"}},
        {"hk.delete", {L"Delete", L"Delete"}},
        {"hk.home", {L"Home", L"Home"}},
        {"hk.end", {L"End", L"End"}},
        {"hk.pageup", {L"PageUp", L"PageUp"}},
        {"hk.pagedown", {L"PageDown", L"PageDown"}},
        {"hk.key", {L"Key{key}", L"Клавиша {key}"}},
        {"hk.none", {L"None", L"Нет"}},

        // ---------------------------------------------------------------
        // Metrics
        // ---------------------------------------------------------------
        {"metrics.time", {L"Time: {time}  |  Stutters: {stutters}  |  Audio: {audio}", L"Время: {time}  |  Провисания: {stutters}  |  Аудио: {audio}"}},
        {"metrics.time_no_audio", {L"Time: {time}  |  Stutters: {stutters}", L"Время: {time}  |  Провисания: {stutters}"}},

        // ---------------------------------------------------------------
        // Display-string tables (UTF-8, consumed by display_strings.cpp)
        // ---------------------------------------------------------------
        {"display.reason.static_threshold", {L"Static Threshold", L"Статический порог"}},
        {"display.reason.relative_spike", {L"Relative Spike", L"Относительный скачок"}},
        {"display.reason.statistical_outlier", {L"Statistical Outlier", L"Статистический выброс"}},
        {"display.reason.cadence_judder", {L"Cadence Judder", L"Дрожание ритма"}},
        {"display.reason.audio_underrun", {L"Audio Underrun", L"Недобор аудиобуфера"}},
        {"display.reason.dwm_glitch", {L"DWM Compositor Glitch", L"Сбой композитора DWM"}},
        {"display.reason.none", {L"None", L"Нет"}},

        {"display.source.dxgi", {L"DXGI Present", L"DXGI Present"}},
        {"display.source.audio", {L"Audio Glitch", L"Сбой аудио"}},
        {"display.source.manual", {L"Manual", L"Вручную"}},
        {"display.source.kernel", {L"Kernel Frame Stall", L"Задержка кадра ядром"}},
        {"display.source.dwm", {L"DWM Glitch", L"Сбой DWM"}},
        {"display.source.pacing", {L"Pacing Judder", L"Дрожание темпа"}},
        {"display.source.none", {L"None", L"Нет"}},

        {"display.hyp.dpc_isr", {L"DPC / ISR Execution Spike", L"Всплеск выполнения DPC / ISR"}},
        {"display.hyp.disk_io", {L"Disk I/O Latency Stall", L"Задержка дискового ввода-вывода"}},
        {"display.hyp.context_switch", {L"Thread Preemption & Scheduling Contention", L"Вытеснение потоков и конкуренция планировщика"}},
        {"display.hyp.gpu_pipeline", {L"GPU Pipeline / Shader Execution Stall", L"Задержка конвейера GPU / выполнения шейдеров"}},
        {"display.hyp.dwm_compositor", {L"Desktop Window Manager (DWM) Compositor Stall", L"Задержка композитора Desktop Window Manager (DWM)"}},
        {"display.hyp.page_fault", {L"Hard Page Fault Latency Stall", L"Задержка из-за жёстких ошибок страниц"}},
        {"display.hyp.thermal", {L"Hardware Thermal Throttling", L"Тепловое троттлингование оборудования"}},
        {"display.hyp.antimalware", {L"Antimalware Real-Time Scan Contention", L"Конкуренция с проверкой антивируса в реальном времени"}},
        {"display.hyp.d3d12_pso", {L"D3D12 Shader / PSO Compilation Stall", L"Задержка компиляции шейдеров / PSO D3D12"}},
        {"display.hyp.vram", {L"VRAM Eviction & PCIe Paging Stall", L"Вытеснение видеопамяти и задержка подкачки PCIe"}},
        {"display.hyp.virtual_alloc", {L"VirtualAlloc Allocation Latency Stall", L"Задержка выделения памяти через VirtualAlloc"}},
        {"display.hyp.working_set_trim", {L"Low-Memory Working Set Trim Stall", L"Задержка при сбросе рабочего набора из-за нехватки памяти"}},
        {"display.hyp.physical_alloc", {L"Contiguous Physical Memory Allocation Stall", L"Задержка выделения непрерывной физической памяти"}},
        {"display.hyp.frame_pacing", {L"Presentation Frame Pacing Judder", L"Провисание при синхронизации кадров"}},
        {"display.hyp.unprofiled_hw", {L"Unprofiled Hardware or Firmware SMI Stall", L"Задержка непрофилируемого оборудования или прошивки (SMI)"}},
        {"display.hyp.insufficient", {L"Insufficient Diagnostic Evidence", L"Недостаточно диагностических данных"}},
        {"display.hyp.unattributed", {L"Unattributed Anomaly", L"Неатрибутированная аномалия"}},
        {"display.hyp.none", {L"None", L"Нет"}},
        {"display.hyp.other", {L"Other", L"Другое"}},
    };
    return table;
}

std::atomic<int> g_lang_index{0};
constexpr std::array<std::string_view, 2> kLanguageCodes = { "en", "ru" };

} // anonymous namespace

// Detect system UI language via Win32 GetUserDefaultUILanguage.
// Returns "ru" for Russian, "en" for everything else (safe fallback).
std::string detect_system_language() noexcept {
    LANGID lid = GetUserDefaultUILanguage();
    LANGID primary = PRIMARYLANGID(lid);
    if (primary == LANG_RUSSIAN) {
        return "ru";
    }
    return "en";
}

bool set_language(std::string_view lang) {
    if (lang == "en") {
        g_lang_index.store(0, std::memory_order_release);
        return true;
    }
    if (lang == "ru") {
        g_lang_index.store(1, std::memory_order_release);
        return true;
    }
    return false;
}

std::string_view current_language() noexcept {
    return kLanguageCodes[static_cast<size_t>(g_lang_index.load(std::memory_order_acquire))];
}

std::wstring t(std::string_view key) {
    const auto& table = strings();
    auto it = table.find(std::string(key));
    if (it == table.end()) {
        return std::wstring(key.begin(), key.end());
    }

    const StringEntry& entry = it->second;
    if (g_lang_index.load(std::memory_order_acquire) == 1 && !entry.ru.empty()) {
        return entry.ru;
    }
    if (!entry.en.empty()) {
        return entry.en;
    }
    return std::wstring(key.begin(), key.end());
}

std::vector<std::string> supported_languages() {
    return {"en", "ru"};
}

} // namespace stuttometer::i18n



