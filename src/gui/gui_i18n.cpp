#include "gui_i18n.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <string>
#include <string_view>

namespace stuttometer::gui::i18n {

namespace {

// Statically defaults to EN. Never auto-detects during static init or first tr() call.
std::atomic<uint8_t> g_active_lang{static_cast<uint8_t>(UiLanguage::EN)};

using Row = std::array<std::wstring_view, kLangCount>;

constexpr Row make_row(std::wstring_view en, std::wstring_view ru, std::wstring_view zh) noexcept {
    return Row{en, ru, zh};
}

constexpr std::array<Row, kStrCount> kTable = {{
    // General / Common
    /* AppTitle */                     make_row(L"Stuttometer", L"Stuttometer", L"Stuttometer"),
    /* Ok */                           make_row(L"OK", L"ОК", L"确定"),
    /* Cancel */                       make_row(L"Cancel", L"Отмена", L"取消"),
    /* Save */                         make_row(L"Save", L"Сохранить", L"保存"),
    /* Close */                        make_row(L"Close", L"Закрыть", L"关闭"),
    /* Apply */                        make_row(L"Apply", L"Применить", L"应用"),
    /* ResetDefaults */                make_row(L"Reset Defaults", L"Сбросить", L"恢复默认"),
    /* Browse */                       make_row(L"Browse", L"Обзор", L"浏览"),
    /* Copy */                         make_row(L"Copy", L"Копировать", L"复制"),
    /* Export */                       make_row(L"Export", L"Экспорт", L"导出"),
    /* Yes */                          make_row(L"Yes", L"Да", L"是"),
    /* No */                           make_row(L"No", L"Нет", L"否"),
    /* None */                         make_row(L"None", L"Нет", L"无"),
    /* Unknown */                      make_row(L"Unknown", L"Неизвестно", L"未知"),
    /* Other */                        make_row(L"Other", L"Другое", L"其他"),
    /* AutoDetect */                   make_row(L"Auto", L"Авто", L"自动"),
    /* Enabled */                      make_row(L"Enabled", L"Включено", L"已启用"),
    /* Disabled */                     make_row(L"Disabled", L"Отключено", L"已禁用"),

    // Language Names
    /* LangAuto */                     make_row(L"Auto (System)", L"Авто (Система)", L"自动（跟随系统）"),
    /* LangEn */                       make_row(L"English", L"English", L"English"),
    /* LangRu */                       make_row(L"Русский", L"Русский", L"Русский"),
    /* LangZhCn */                     make_row(L"简体中文", L"简体中文", L"简体中文"),

    // Main Window - Header & Controls
    /* BtnStart */                     make_row(L"Start", L"Старт", L"开始"),
    /* BtnStop */                      make_row(L"Stop", L"Стоп", L"停止"),
    /* BtnStarting */                  make_row(L"Starting...", L"Запуск...", L"正在启动..."),
    /* BtnStopping */                  make_row(L"Stopping...", L"Остановка...", L"正在停止..."),
    /* BtnSettings */                  make_row(L"Settings", L"Настройки", L"设置"),
    /* BtnBenchmark */                 make_row(L"Session Summary", L"Сводка сеанса", L"会话汇总"),
    /* BtnExportJson */                make_row(L"Export JSON", L"Экспорт JSON", L"导出 JSON"),
    /* BtnCopyJson */                  make_row(L"Copy JSON", L"Коп. JSON", L"复制 JSON"),
    /* BtnExportCsv */                 make_row(L"Export CSV", L"Экспорт CSV", L"导出 CSV"),
    /* BtnExportCard */                make_row(L"Export Card", L"Сохр. карточку", L"导出卡片"),
    /* BtnClear */                     make_row(L"Clear", L"Очистить", L"清空"),
    /* BtnOpenReports */               make_row(L"Open Reports", L"Открыть отчеты", L"打开报告目录"),
    /* LblTargetProcess */             make_row(L"Target:", L"Процесс:", L"目标进程:"),
    /* LblSeverityFilter */            make_row(L"Filter:", L"Фильтр:", L"筛选:"),
    /* ProcessAllSystemWide */         make_row(L"All Processes (System-Wide)", L"Все процессы (вся система)", L"所有进程（全局监控）"),
    /* ProcessWaitingSuffix */         make_row(L" (Waiting)", L" (Ожидание)", L"（等待中）"),
    /* FilterAll */                    make_row(L"All Events", L"Все события", L"所有事件"),
    /* FilterWarningDanger */          make_row(L"Noticeable & Severe", L"Заметные и серьезные", L"警告与严重"),
    /* FilterDangerOnly */             make_row(L"Severe Only", L"Только серьезные", L"仅严重"),
    /* TooltipStart */                 make_row(L"Start ETW stutter capture", L"Начать захват статтеров через ETW", L"开始 ETW 卡顿捕获"),
    /* TooltipStop */                  make_row(L"Stop the active capture session", L"Остановить текущий сеанс захвата", L"停止当前捕获会话"),
    /* TooltipSettings */              make_row(L"Open capture and UI settings", L"Открыть настройки захвата и интерфейса", L"打开捕获与界面设置"),
    /* TooltipBenchmark */             make_row(L"Open session benchmark summary", L"Открыть сводку бенчмарка сеанса", L"打开会话性能汇总"),
    /* TooltipRefreshProcesses */      make_row(L"Refresh running process list", L"Обновить список запущенных процессов", L"刷新运行中的进程列表"),
    /* TooltipSeverityFilter */        make_row(L"Filter captured events by severity", L"Фильтровать события по серьезности", L"按严重程度筛选已捕获事件"),
    /* TooltipTargetProcess */         make_row(L"Choose a specific process or monitor system-wide", L"Выберите процесс или отслеживайте всю систему", L"选择特定进程或全局监控"),
    /* TooltipClear */                 make_row(L"Clear captured events from the list", L"Очистить список захваченных событий", L"清空列表中的已捕获事件"),
    /* TooltipExportCard */            make_row(L"Save selected event as PNG card", L"Сохранить выбранное событие как PNG-карточку", L"将选中事件保存为 PNG 卡片"),
    /* TooltipExportJson */            make_row(L"Export selected event to JSON", L"Экспортировать выбранное событие в JSON", L"将选中事件导出为 JSON"),
    /* TooltipExportCsv */             make_row(L"Export captured events to CSV", L"Экспортировать события в CSV", L"将已捕获事件导出为 CSV"),

    // Main Window - Status / Metrics / Banners
    /* StatusIdle */                   make_row(L"Idle", L"Ожидание", L"空闲"),
    /* StatusStarting */               make_row(L"Starting ETW session...", L"Запуск сеанса ETW...", L"正在启动 ETW 会话..."),
    /* StatusRunning */                make_row(L"Capturing", L"Запись", L"正在捕获"),
    /* StatusDegradedUserOnly */       make_row(L"Capturing (User ETW only)", L"Запись (только User ETW)", L"正在捕获（仅用户态 ETW）"),
    /* StatusDegradedKernelOnly */     make_row(L"Capturing (Kernel ETW only)", L"Запись (только Kernel ETW)", L"正在捕获（仅内核态 ETW）"),
    /* StatusStopping */               make_row(L"Stopping...", L"Остановка...", L"正在停止..."),
    /* StatusNoTarget */               make_row(L"All processes", L"Все процессы", L"所有进程"),
    /* StatusWaitingTarget */          make_row(L"Waiting for target...", L"Ожидание цели...", L"等待目标启动..."),
    /* StatusAttachedTarget */         make_row(L"Attached", L"Подключено", L"已附加"),
    /* MetricsSummaryFmt */            make_row(L"Time: {0}  |  Events: {1}  |  Audio: {2}", L"Время: {0}  |  События: {1}  |  Аудио: {2}", L"时长: {0}  |  事件: {1}  |  音频: {2}"),
    /* BannerCaptureFailedFmt */       make_row(L"Capture failed to start ({0})", L"Не удалось запустить захват ({0})", L"捕获启动失败（{0}）"),
    /* BannerPrewarmUnavailableFmt */  make_row(L"ETW pre-warm unavailable ({0})", L"Предпрогрев ETW недоступен ({0})", L"ETW 预热不可用（{0}）"),
    /* BannerKernelInactiveFmt */      make_row(L"Kernel ETW inactive ({0})", L"Kernel ETW неактивен ({0})", L"内核态 ETW 未激活（{0}）"),
    /* BannerUserInactiveFmt */        make_row(L"User ETW inactive ({0})", L"User ETW неактивен ({0})", L"用户态 ETW 未激活（{0}）"),
    /* BannerDriverHintFmt */          make_row(L" [Driver: {0}]", L" [Драйвер: {0}]", L" [驱动: {0}]"),
    /* BannerStartBeforeGameHint */    make_row(L" Try starting capture before launching the game.", L" Попробуйте запустить запись до запуска игры.", L" 请尝试在启动游戏前开启捕获。"),
    /* TagLoading */                   make_row(L" [Loading]", L" [Загрузка]", L" [加载中]"),
    /* TagTransition */                make_row(L" [Transition]", L" [Переход]", L" [场景切换]"),
    /* TagMinor */                     make_row(L" [Minor]", L" [Мелкий]", L" [轻微]"),

    // Main Window - ListView Columns
    /* ColTime */                      make_row(L"Time", L"Время", L"时间"),
    /* ColProcess */                   make_row(L"Target Process", L"Целевой процесс", L"目标进程"),
    /* ColSeverity */                  make_row(L"Severity", L"Уровень", L"级别"),
    /* ColDuration */                  make_row(L"Duration", L"Длительность", L"持续时间"),
    /* ColAttribution */               make_row(L"Attribution", L"Источник", L"归因"),
    /* ColReason */                    make_row(L"Trigger Reason", L"Причина триггера", L"触发原因"),
    /* ColHypothesis */                make_row(L"Primary Culprit / Hypothesis", L"Основная причина / гипотеза", L"主要原因 / 假设"),
    /* ColConfidence */                make_row(L"Confidence", L"Уверенность", L"置信度"),

    // Main Window - Inspector
    /* InspectorTitle */               make_row(L"Event Inspector", L"Инспектор события", L"事件详情"),
    /* InspectorEmptyPrompt */         make_row(L"Select a stutter event to inspect diagnostics.", L"Выберите событие статтера для просмотра деталей.", L"选择一个卡顿事件以查看诊断详情。"),
    /* InspectorProcess */             make_row(L"Process", L"Процесс", L"进程"),
    /* InspectorTrigger */             make_row(L"Trigger", L"Триггер", L"触发"),
    /* InspectorDuration */            make_row(L"Duration", L"Длительность", L"持续时间"),
    /* InspectorAttribution */         make_row(L"Attribution", L"Атрибуция", L"归因"),
    /* InspectorConfidence */          make_row(L"Confidence", L"Уверенность", L"置信度"),
    /* InspectorHypothesis */          make_row(L"Hypothesis", L"Гипотеза", L"假设"),
    /* InspectorDetails */             make_row(L"Details", L"Подробности", L"详情"),
    /* InspectorEvidence */            make_row(L"Evidence", L"Свидетельства", L"证据"),
    /* InspectorFrameTimeline */       make_row(L"Frame Timeline", L"Таймлайн кадров", L"帧时间轴"),
    /* InspectorRawEvents */           make_row(L"Raw Events", L"Сырые события", L"原始事件"),
    /* InspectorCulprit */             make_row(L"Culprit", L"Виновник", L"责任模块"),
    /* InspectorDurationBreakdown */   make_row(L"Duration Breakdown", L"Разбивка длительности", L"耗时分布"),
    /* InspectorDroppedEvents */       make_row(L"Dropped ETW events", L"Потеряно событий ETW", L"丢弃的 ETW 事件"),

    // Main Window - Dialogs / Messages
    /* MsgNoStutterSelected */         make_row(L"No stutter event is selected.", L"Событие статтера не выбрано.", L"未选择任何卡顿事件。"),
    /* MsgExportSuccessFmt */          make_row(L"Saved to {0}", L"Сохранено в {0}", L"已保存至 {0}"),
    /* MsgExportFailedFmt */           make_row(L"Failed to save file: {0}", L"Не удалось сохранить файл: {0}", L"保存文件失败: {0}"),
    /* MsgCopiedToClipboard */         make_row(L"Copied to clipboard.", L"Скопировано в буфер обмена.", L"已复制到剪贴板。"),
    /* MsgConfirmClearTitle */         make_row(L"Clear Events", L"Очистить события", L"清空事件"),
    /* MsgConfirmClearBody */          make_row(L"Clear all captured stutter events from the current view?", L"Очистить все захваченные события из текущего списка?", L"是否清空当前视图中的所有已捕获卡顿事件？"),
    /* MsgBenchmarkUnavailable */      make_row(L"No active benchmark data yet.", L"Данных бенчмарка пока нет.", L"暂无可用的汇总数据。"),

    // Attribution Tags
    /* AttrGameEngine */               make_row(L"GAME ENGINE", L"ИГРОВОЙ ДВИЖОК", L"游戏引擎"),
    /* AttrDwmComposition */           make_row(L"DWM COMPOSITION", L"КОМПОЗИТОР DWM", L"DWM 合成"),
    /* AttrExternalContention */       make_row(L"EXTERNAL CONTENTION", L"ВНЕШНЕЕ ВЛИЯНИЕ", L"外部资源争用"),
    /* AttrUnknown */                  make_row(L"UNKNOWN", L"НЕИЗВЕСТНО", L"未知"),

    // Severity Levels
    /* SevNormal */                    make_row(L"Normal", L"Норма", L"正常"),
    /* SevWarning */                   make_row(L"Warning", L"Предупреждение", L"警告"),
    /* SevDanger */                    make_row(L"Danger", L"Критично", L"严重"),

    // Display Reasons
    /* ReasonStaticThreshold */        make_row(L"Static Threshold", L"Статический порог", L"静态阈值"),
    /* ReasonRelativeSpike */          make_row(L"Relative Spike", L"Относительный скачок", L"相对尖峰"),
    /* ReasonStatisticalOutlier */     make_row(L"Statistical Outlier", L"Статистический выброс", L"统计异常值"),
    /* ReasonCadenceJudder */          make_row(L"Cadence Judder", L"Рывки кадрового темпа", L"帧节奏抖动"),
    /* ReasonAudioUnderrun */          make_row(L"Audio Underrun", L"Опустошение аудиобуфера", L"音频缓冲区欠载"),
    /* ReasonDwmCompositorGlitch */    make_row(L"DWM Compositor Glitch", L"Сбой композитора DWM", L"DWM 合成器异常"),

    // Display Sources
    /* SourceDxgiPresent */            make_row(L"DXGI Present", L"DXGI Present", L"DXGI 呈现"),
    /* SourceAudioGlitch */            make_row(L"Audio Glitch", L"Аудио сбой", L"音频异常"),
    /* SourceManual */                 make_row(L"Manual", L"Вручную", L"手动"),
    /* SourceKernelFrameStall */       make_row(L"Kernel Frame Stall", L"Задержка кадра ядра", L"内核帧停顿"),
    /* SourceDwmGlitch */              make_row(L"DWM Glitch", L"Сбой DWM", L"DWM 异常"),
    /* SourcePacingJudder */           make_row(L"Pacing Judder", L"Джиттер пейсинга", L"帧节奏抖动"),

    // Display Hypotheses
    /* HypDpcIsrSpike */               make_row(L"DPC / ISR Execution Spike", L"Скачок выполнения DPC / ISR", L"DPC / ISR 执行尖峰"),
    /* HypDiskIoStall */               make_row(L"Disk I/O Latency Stall", L"Задержка дискового ввода-вывода", L"磁盘 I/O 延迟停顿"),
    /* HypContextSwitchInterference */ make_row(L"Thread Preemption & Scheduling Contention", L"Вытеснение потоков и конкуренция планировщика", L"线程抢占与调度争用"),
    /* HypGpuPipelineStall */          make_row(L"GPU Pipeline / Shader Execution Stall", L"Задержка конвейера GPU / шейдеров", L"GPU 管线 / 着色器执行停顿"),
    /* HypDwmCompositorStall */        make_row(L"Desktop Window Manager (DWM) Compositor Stall", L"Задержка композитора окон DWM", L"桌面窗口管理器 (DWM) 合成器停顿"),
    /* HypPageFaultStall */            make_row(L"Hard Page Fault Latency Stall", L"Задержка жестких ошибок страниц памяти", L"硬页面错误延迟停顿"),
    /* HypThermalThrottle */           make_row(L"Hardware Thermal Throttling", L"Аппаратный троттлинг по температуре", L"硬件过热降频"),
    /* HypAntimalwareInterference */   make_row(L"Antimalware Real-Time Scan Contention", L"Конкуренция сканера антивируса в реальном времени", L"安全软件实时扫描争用"),
    /* HypD3d12ShaderCompile */        make_row(L"D3D12 Shader / PSO Compilation Stall", L"Задержка компиляции шейдеров / PSO D3D12", L"D3D12 着色器 / PSO 编译停顿"),
    /* HypVramExhaustion */            make_row(L"VRAM Eviction & PCIe Paging Stall", L"Выгрузка VRAM и пейджинг по PCIe", L"显存换出与 PCIe 分页停顿"),
    /* HypVirtualAllocStall */         make_row(L"VirtualAlloc Allocation Latency Stall", L"Задержка выделения памяти VirtualAlloc", L"VirtualAlloc 内存分配延迟停顿"),
    /* HypWorkingSetTrimStall */       make_row(L"Low-Memory Working Set Trim Stall", L"Сжатие рабочего набора при нехватке памяти", L"内存不足时工作集修剪停顿"),
    /* HypPhysicalAllocStall */        make_row(L"Contiguous Physical Memory Allocation Stall", L"Задержка выделения непрерывной физической памяти", L"连续物理内存分配停顿"),
    /* HypFramePacingJudder */         make_row(L"Presentation Frame Pacing Judder", L"Неравномерность темпа вывода кадров", L"画面呈现帧节奏抖动"),
    /* HypUnprofiledHardwareSmi */     make_row(L"Unprofiled Hardware or Firmware SMI Stall", L"Непрофилируемая задержка железа или SMI", L"未分析的硬件或固件 SMI 停顿"),
    /* HypInsufficientEvidence */      make_row(L"Insufficient Diagnostic Evidence", L"Недостаточно диагностических данных", L"诊断证据不足"),
    /* HypUnattributed */              make_row(L"Unattributed Anomaly", L"Неатрибутированная аномалия", L"未归因异常"),

    // Synthetic Process Names
    /* ProcSystemAudio */              make_row(L"System Audio", L"Системное аудио", L"系统音频"),
    /* ProcDesktopDwm */               make_row(L"Desktop (DWM)", L"Рабочий стол (DWM)", L"桌面 (DWM)"),
    /* ProcSystemWide */               make_row(L"System-Wide", L"Вся система", L"全局"),

    // ETW Errors
    /* EtwErrSuccess */                make_row(L"Success", L"Успешно", L"成功"),
    /* EtwErrAccessDeniedElevated */   make_row(L"Error 5: Access denied (already elevated; ETW session blocked by kernel anti-cheat such as EA AntiCheat / Javelin or security policy. Try starting capture before launching the game)", L"Ошибка 5: Доступ запрещен (права администратора получены; сеанс ETW заблокирован античитом уровня ядра, например EA AntiCheat / Javelin, или политикой безопасности. Попробуйте запустить запись до старта игры)", L"错误 5: 拒绝访问（已是管理员权限；ETW 会话可能被 EA AntiCheat / Javelin 等内核级反作弊或安全策略阻止。请尝试在启动游戏前开启捕获）"),
    /* EtwErrAccessDeniedNotElevated */make_row(L"Error 5: Access denied (run as Administrator with SeSystemProfilePrivilege)", L"Ошибка 5: Доступ запрещен (запустите от имени администратора с SeSystemProfilePrivilege)", L"错误 5: 拒绝访问（请以具有 SeSystemProfilePrivilege 权限的管理员身份运行）"),
    /* EtwErrInvalidParam */           make_row(L"Error 87: Invalid ETW session parameter", L"Ошибка 87: Неверный параметр сеанса ETW", L"错误 87: 无效的 ETW 会话参数"),
    /* EtwErrAlreadyExists */          make_row(L"Error 183: Trace session already owned by another tool (e.g. WPA, xperf, PresentMon, or Antivirus)", L"Ошибка 183: Сеанс трассировки уже занят другой программой (WPA, xperf, PresentMon или антивирусом)", L"错误 183: 跟踪会话已被其他工具占用（如 WPA、xperf、PresentMon 或杀毒软件）"),
    /* EtwErrNoSystemResources */      make_row(L"Error 1450: Insufficient system resources for ETW session (active ETW session or system logger slot limit reached)", L"Ошибка 1450: Недостаточно системных ресурсов для сеанса ETW (достигнут лимит активных сеансов)", L"错误 1450: ETW 会话系统资源不足（已达活动会话或系统记录器槽位上限）"),
    /* EtwErrNotFound */               make_row(L"Error 1168: Required ETW provider or schema not found", L"Ошибка 1168: Необходимый провайдер или схема ETW не найдены", L"错误 1168: 未找到所需的 ETW 提供程序或架构"),
    /* EtwErrGenericFmt */             make_row(L"Error {0}", L"Ошибка {0}", L"错误 {0}"),

    // Settings Dialog
    /* SettingsTitle */                make_row(L"Settings", L"Настройки", L"设置"),
    /* SettingsTabGeneral */           make_row(L"General Preferences", L"Общие настройки", L"常规设置"),
    /* SettingsTabDetection */         make_row(L"Kernel & System Anomaly Thresholds", L"Пороги аномалий ядра и системы", L"内核与系统异常阈值"),
    /* SettingsTabPacing */            make_row(L"Frame Pacing & Judder Triggers", L"Темп кадров и триггеры джиттера", L"帧节奏与抖动触发器"),
    /* SettingsTabAlerts */            make_row(L"Alerts", L"Оповещения", L"提醒"),
    /* SettingsTabCapture */           make_row(L"Capture", L"Захват", L"捕获"),
    /* SettingsTabAdvanced */          make_row(L"Advanced Engine & Buffer Tuning", L"Движок и настройка буфера", L"高级引擎与缓冲区设置"),
    /* SettingsLanguage */             make_row(L"Language:", L"Язык:", L"语言:"),
    /* SettingsLanguageHint */         make_row(L"Applies immediately without restart.", L"Применяется сразу без перезапуска.", L"立即生效，无需重启。"),
    /* SettingsUiScale */              make_row(L"UI Scale", L"Масштаб интерфейса", L"界面缩放"),
    /* SettingsAutoStart */            make_row(L"Auto-start capture", L"Автозапуск записи", L"自动开始捕获"),
    /* SettingsMinimizeToTray */       make_row(L"Minimize to tray", L"Сворачивать в трей", L"最小化到托盘"),
    /* SettingsStartMinimized */       make_row(L"Start minimized", L"Запускать свернутым", L"启动时最小化"),
    /* SettingsPrewarmEtw */           make_row(L"Pre-warm ETW sessions on launch", L"Предпрогрев сеансов ETW при запуске", L"启动时预热 ETW 会话"),
    /* SettingsPrewarmEtwHint */       make_row(L"Keeps idle ETW sessions ready so anti-cheat games do not block capture.", L"Держит пустые сеансы ETW готовыми, чтобы античиты не блокировали запись.", L"保持空闲 ETW 会话就绪，避免反作弊游戏阻止启动捕获。"),
    /* SettingsPreset */               make_row(L"Detection Preset", L"Пресет детекции", L"检测预设"),
    /* SettingsProviderTier */         make_row(L"Provider Tier", L"Уровень провайдеров", L"ETW 提供者级别"),
    /* SettingsMinFps */               make_row(L"Min FPS Threshold", L"Мин. порог FPS", L"最低 FPS 阈值"),
    /* SettingsCooldownSec */          make_row(L"Trigger Cooldown (s)", L"Кулдаун триггера (с)", L"触发冷却时间 (秒)"),
    /* SettingsMinSeverity */          make_row(L"Min Severity to Report", L"Мин. уровень отчета", L"最小报告级别"),
    /* SettingsSuppressTransitions */  make_row(L"Suppress loading/transition stutters", L"Скрывать статтеры загрузок и переходов", L"忽略加载与场景切换卡顿"),
    /* SettingsPacingProfile */        make_row(L"Pacing Profile", L"Профиль пейсинга", L"帧节奏配置"),
    /* SettingsSpikeMultiplier */      make_row(L"Spike Multiplier", L"Множитель скачка", L"尖峰倍率"),
    /* SettingsMinDeltaMs */           make_row(L"Min Delta (ms)", L"Мин. дельта (мс)", L"最小增量 (毫秒)"),
    /* SettingsMinMissedVblanks */     make_row(L"Min Missed VBlanks", L"Мин. пропущенных VBlank", L"最少丢失的 VBlank 数"),
    /* SettingsAudioAlerts */          make_row(L"Audio Alert Cues", L"Звуковые сигналы", L"声音提示"),
    /* SettingsOsdEnabled */           make_row(L"Show OSD Toast", L"Показывать OSD-уведомления", L"显示 OSD 悬浮通知"),
    /* SettingsOsdDurationMs */        make_row(L"OSD Duration (ms)", L"Длительность OSD (мс)", L"OSD 显示时长 (毫秒)"),
    /* SettingsOsdPosition */          make_row(L"OSD Position", L"Позиция OSD", L"OSD 位置"),
    /* SettingsReportsDir */           make_row(L"Reports Directory", L"Папка отчетов", L"报告目录"),
    /* SettingsAutoExportJson */       make_row(L"Auto-export JSON reports", L"Автоэкспорт отчетов JSON", L"自动导出 JSON 报告"),
    /* SettingsRedactIds */            make_row(L"Redact PID/TID and paths", L"Скрывать PID/TID и пути", L"隐藏 PID/TID 与路径"),
    /* SettingsRedactAddresses */      make_row(L"Redact routine addresses", L"Скрывать адреса функций", L"隐藏函数地址"),
    /* SettingsNdjsonDump */           make_row(L"Enable NDJSON raw dump", L"Включить сырой дамп NDJSON", L"启用 NDJSON 原始转储"),
    /* SettingsSavedNotice */          make_row(L"Settings saved.", L"Настройки сохранены.", L"设置已保存。"),
    /* SettingsRestartRequiredNotice */make_row(L"Some changes apply to the next capture session.", L"Часть изменений применится к следующему сеансу записи.", L"部分更改将在下次捕获会话生效。"),
    /* SettingsInvalidValueTitle */    make_row(L"Invalid Setting", L"Неверное значение", L"无效设置"),

    // Benchmark View
    /* BenchTitle */                   make_row(L"Session Benchmark", L"Бенчмарк сеанса", L"会话性能汇总"),
    /* BenchNoData */                  make_row(L"No benchmark data recorded yet.", L"Данные бенчмарка еще не записаны.", L"尚未记录汇总数据。"),
    /* BenchDuration */                make_row(L"Duration", L"Длительность", L"持续时间"),
    /* BenchTotalTriggers */           make_row(L"Total Triggers", L"Всего триггеров", L"触发总数"),
    /* BenchStuttersDetected */        make_row(L"Stutters Detected", L"Обнаружено статтеров", L"检测到卡顿"),
    /* BenchMinorStutters */           make_row(L"Minor Stutters", L"Мелкие статтеры", L"轻微卡顿"),
    /* BenchSuppressedTransitions */   make_row(L"Suppressed Transitions", L"Скрытые переходы", L"已忽略切换"),
    /* BenchAvgFrametime */            make_row(L"Avg Frametime", L"Среднее время кадра", L"平均帧时间"),
    /* BenchMaxFrametime */            make_row(L"Max Frametime", L"Макс. время кадра", L"最大帧时间"),
    /* BenchP99Frametime */            make_row(L"P99 Frametime", L"P99 время кадра", L"P99 帧时间"),
    /* BenchFgMultiplier */            make_row(L"Frame Gen Detected", L"Генерация кадров", L"检测到帧生成"),
    /* BenchTopHypotheses */           make_row(L"Top Stutter Causes", L"Основные причины статтеров", L"主要卡顿原因"),
    /* BenchTopCulprits */             make_row(L"Top Culprits", L"Основные виновники", L"主要责任模块"),
    /* BenchExportJson */              make_row(L"Export JSON", L"Экспорт JSON", L"导出 JSON"),
    /* BenchExportCsv */               make_row(L"Export CSV", L"Экспорт CSV", L"导出 CSV"),
    /* BenchCopySummary */             make_row(L"Copy Summary", L"Копировать сводку", L"复制汇总"),
    /* BenchRedactToggle */            make_row(L"Redact sensitive data", L"Скрыть личные данные", L"隐藏敏感数据"),
    /* BenchRefresh */                 make_row(L"Refresh", L"Обновить", L"刷新"),

    // Card Renderer
    /* CardTitlePrefix */              make_row(L"STUTTER REPORT", L"ОТЧЕТ О СТАТТЕРЕ", L"卡顿报告"),
    /* CardDurationLabel */            make_row(L"DURATION", L"ДЛИТЕЛЬНОСТЬ", L"持续时间"),
    /* CardThresholdLabel */           make_row(L"THRESHOLD", L"ПОРОГ", L"阈值"),
    /* CardVblankLabel */              make_row(L"VBLANK", L"VBLANK", L"VBLANK"),
    /* CardConfidenceLabel */          make_row(L"CONFIDENCE", L"УВЕРЕННОСТЬ", L"置信度"),
    /* CardCulpritLabel */             make_row(L"CULPRIT", L"ВИНОВНИК", L"责任模块"),
    /* CardSourceLabel */              make_row(L"SOURCE", L"ИСТОЧНИК", L"来源"),
    /* CardReasonLabel */              make_row(L"TRIGGER", L"ПРИЧИНА", L"触发原因"),
    /* CardHypothesisLabel */          make_row(L"DIAGNOSIS", L"ДИАГНОЗ", L"诊断"),
    /* CardTimelineTitle */            make_row(L"FRAME TIMELINE", L"ТАЙМЛАЙН КАДРОВ", L"帧时间轴"),
    /* CardTriggerFrame */             make_row(L"Trigger", L"Триггер", L"触发帧"),
    /* CardPreWindow */                make_row(L"Pre", L"До", L"前窗口"),
    /* CardPostWindow */               make_row(L"Post", L"После", L"后窗口"),
    /* CardDroppedWarningFmt */        make_row(L"Dropped: {0} events", L"Потеряно: {0} соб.", L"丢弃: {0} 事件"),
    /* CardFooterBrand */              make_row(L"Generated by Stuttometer", L"Создано в Stuttometer", L"由 Stuttometer 生成"),
    /* CardEvidenceTitle */            make_row(L"TOP EVIDENCE", L"КЛЮЧЕВЫЕ ДАННЫЕ", L"关键证据"),

    // OSD Toast
    /* OsdStutterDetected */           make_row(L"STUTTER", L"СТАТТЕР", L"卡顿"),
    /* OsdGlitchCountFmt */            make_row(L"{0} glitches", L"Сбоев: {0}", L"{0} 次异常"),
    /* OsdConfidenceFmt */             make_row(L"{0}% CONF", L"{0}% УВЕР.", L"置信度 {0}%"),
    /* OsdCulpritFmt */                make_row(L"Culprit: {0}", L"Виновник: {0}", L"责任模块: {0}"),
    /* OsdSourceLabel */               make_row(L"Source", L"Источник", L"来源"),

    // Export Utils
    /* ExportFilterJson */             make_row(L"JSON Files (*.json)\0*.json\0All Files (*.*)\0*.*\0", L"Файлы JSON (*.json)\0*.json\0Все файлы (*.*)\0*.*\0", L"JSON 文件 (*.json)\0*.json\0所有文件 (*.*)\0*.*\0"),
    /* ExportFilterCsv */              make_row(L"CSV Files (*.csv)\0*.csv\0All Files (*.*)\0*.*\0", L"Файлы CSV (*.csv)\0*.csv\0Все файлы (*.*)\0*.*\0", L"CSV 文件 (*.csv)\0*.csv\0所有文件 (*.*)\0*.*\0"),
    /* ExportFilterPng */              make_row(L"PNG Images (*.png)\0*.png\0All Files (*.*)\0*.*\0", L"Изображения PNG (*.png)\0*.png\0Все файлы (*.*)\0*.*\0", L"PNG 图片 (*.png)\0*.png\0所有文件 (*.*)\0*.*\0"),
    /* ExportTitleJson */              make_row(L"Export JSON Report", L"Экспорт отчета JSON", L"导出 JSON 报告"),
    /* ExportTitleCsv */               make_row(L"Export CSV Report", L"Экспорт отчета CSV", L"导出 CSV 报告"),
    /* ExportTitlePng */               make_row(L"Save Diagnostic Card", L"Сохранить диагностическую карточку", L"保存诊断卡片"),

    // Controller / Log messages
    /* LogNotElevatedWarning */        make_row(L"Warning: Process is not elevated. Kernel ETW tracing may fail with Error 5.", L"Предупреждение: процесс не запущен от имени администратора. Kernel ETW может завершиться с ошибкой 5.", L"警告: 当前进程未以管理员身份运行，内核态 ETW 跟踪可能会返回错误 5。"),
    /* LogPrewarmStarted */            make_row(L"ETW sessions pre-warmed.", L"Сеансы ETW предпрогреты.", L"ETW 会话已预热。"),
    /* LogPrewarmFailedFmt */          make_row(L"ETW pre-warm failed: {0}", L"Не удалось предпрогреть ETW: {0}", L"ETW 预热失败: {0}"),
    /* LogSessionStarted */            make_row(L"Capture session started.", L"Сеанс записи запущен.", L"捕获会话已启动。"),
    /* LogSessionStopped */            make_row(L"Capture session stopped.", L"Сеанс записи остановлен.", L"捕获会话已停止。"),
    /* LogSessionStartFailedFmt */     make_row(L"Failed to start capture session: {0}", L"Не удалось запустить сеанс записи: {0}", L"启动捕获会话失败: {0}"),
    /* LogTargetAttachedFmt */         make_row(L"Attached to target PID {0}.", L"Подключено к процессу PID {0}.", L"已附加到目标进程 PID {0}。"),
    /* LogTargetDetachedFmt */         make_row(L"Target PID {0} exited.", L"Процесс PID {0} завершился.", L"目标进程 PID {0} 已退出。"),
    /* LogKernelDegraded */            make_row(L"Kernel ETW inactive; continuing with User ETW.", L"Kernel ETW неактивен; продолжение с User ETW.", L"内核态 ETW 未激活；继续使用用户态 ETW。"),
    /* LogUserDegraded */              make_row(L"User ETW inactive; continuing with Kernel ETW.", L"User ETW неактивен; продолжение с Kernel ETW.", L"用户态 ETW 未激活；继续使用内核态 ETW。"),
    /* LogConsumerFailed */            make_row(L"ETW consumer thread stopped unexpectedly.", L"Поток обработки ETW неожиданно остановился.", L"ETW 消费线程意外停止。"),

    // Additional UI feedback & cadence labels
    /* FeedbackCopied */               make_row(L"Copied \u2713", L"Скопировано \u2713", L"已复制 \u2713"),
    /* FeedbackExported */             make_row(L"Exported \u2713", L"Экспортировано \u2713", L"已导出 \u2713"),
    /* FeedbackFailed */               make_row(L"Failed \u2715", L"Ошибка \u2715", L"失败 \u2715"),
    /* BtnCopyCard */                  make_row(L"Copy Card", L"Коп. карточку", L"复制卡片"),
    /* BtnBrowseShort */               make_row(L"Browse", L"Обзор", L"浏览"),
    /* BenchNoActiveSession */         make_row(L"No Active Capture Session", L"Нет активного сеанса записи", L"无活动捕获会话"),
    /* BenchCadenceTitle */            make_row(L"Presentation Cadence", L"Темп вывода кадров", L"画面呈现节奏"),
    /* BenchCadenceNoTarget */         make_row(L"Select a target process on the main dashboard to track presentation cadence.", L"Выберите процесс на главном экране для анализа темпа кадров.", L"请在主界面选择目标进程以跟踪画面呈现节奏。"),
    /* BenchCadenceMonitorAll */       make_row(L"Cadence telemetry is tracked per-process (select a target process for pacing analysis).", L"Темп кадров отслеживается по процессу (выберите цель для анализа).", L"帧节奏按进程统计（请选择目标进程进行分析）。"),
    /* BenchCadenceWaiting */          make_row(L"Waiting for frame telemetry (\u22658 frames required for baseline)...", L"Ожидание телеметрии кадров (нужно \u22658 кадров для базы)...", L"等待帧数据（基线至少需要 \u22658 帧）..."),
    /* BenchCadenceWaitingTarget */    make_row(L"Waiting for target process to launch...", L"Ожидание запуска целевого процесса...", L"等待目标进程启动..."),
    /* MetricsSummaryNoAudioFmt */     make_row(L"Time: {0}  |  Events: {1}", L"Время: {0}  |  События: {1}", L"时长: {0}  |  事件: {1}"),
    /* OsdAudioGlitchFmt */            make_row(L"AUDIO GLITCH (x{0})", L"АУДИО СБОЙ (x{0})", L"音频异常 (x{0})"),
    /* GlitchCountFmt */               make_row(L"Glitch (x{0})", L"Сбой (x{0})", L"异常 (x{0})"),
    /* EmptyActiveTitle */             make_row(L"Actively Monitoring for Stutters...", L"Активный мониторинг статтеров...", L"正在主动监测卡顿..."),
    /* EmptyActiveSub */               make_row(L"Trace buffers recording. Stutter events and root-cause diagnoses will appear here when detected.", L"Буферы трассировки активны. Обнаруженные статтеры и их причины появятся здесь.", L"跟踪缓冲区正在记录。检测到卡顿事件及其根因诊断后将显示在此处。"),
    /* EmptyStartingTitle */           make_row(L"Starting Trace Sessions...", L"Запуск сеансов трассировки...", L"正在启动跟踪会话..."),
    /* EmptyStartingSub */             make_row(L"Initializing kernel and user ETW event providers...", L"Инициализация провайдеров ETW уровня ядра и пользователя...", L"正在初始化内核与用户态 ETW 事件提供程序..."),
    /* EmptyStoppingTitle */           make_row(L"Stopping Trace Sessions...", L"Остановка сеансов трассировки...", L"正在停止跟踪会话..."),
    /* EmptyStoppingSub */             make_row(L"Flushing in-flight buffers and stopping trace sessions...", L"Сброс буферов и завершение сеансов трассировки...", L"正在刷新缓冲区并停止跟踪会话..."),
    /* EmptyIdleTitle */               make_row(L"No Stutter Events Detected", L"Статтеры не обнаружены", L"未检测到卡顿事件"),
    /* EmptyIdleSubFmt */              make_row(L"Click 'Start' or press {0} to monitor frame drops and ETW telemetry.", L"Нажмите «Старт» или {0}, чтобы начать мониторинг кадров и телеметрии ETW.", L"点击“开始”或按 {0} 以监测帧率下降与 ETW 数据。"),
    /* AttrTitleGameEngine */          make_row(L"Game Engine", L"Игровой движок", L"游戏引擎"),
    /* AttrTitleDwmComposition */      make_row(L"DWM Composition", L"Композитор DWM", L"DWM 合成"),
    /* AttrTitleExternalContention */  make_row(L"External Contention", L"Внешнее влияние", L"外部资源争用"),
    /* AttrTitleUnknown */             make_row(L"Unknown", L"Неизвестно", L"未知"),

    // Phase R3A: Main Window status, modes, tooltips, Inspector & dialogs
    /* StatusIdleReady */              make_row(L"IDLE", L"ОЖИДАНИЕ", L"空闲"),
    /* StatusIdleComplete */           make_row(L"IDLE (Session Complete)", L"ОЖИДАНИЕ (Сеанс завершен)", L"空闲（会话已完成）"),
    /* StatusIdleCompleteDegraded */   make_row(L"IDLE (Session Complete - Degraded)", L"ОЖИДАНИЕ (Завершен - Ограничен)", L"空闲（已完成 - 降级模式）"),
    /* StatusIdleReadyDegraded */      make_row(L"IDLE (Ready - Last session degraded)", L"ОЖИДАНИЕ (Прошлый сеанс ограничен)", L"空闲（上次会话为降级模式）"),
    /* StatusIdleStartFailed */        make_row(L"IDLE (Start Failed)", L"ОЖИДАНИЕ (Ошибка запуска)", L"空闲（启动失败）"),
    /* StatusWaitingArmedFmt */        make_row(L"WAITING (Armed for {0})", L"ОЖИДАНИЕ (Цель: {0})", L"等待中（目标: {0}）"),
    /* StatusWaitingArmedDegradedFmt */make_row(L"WAITING (Armed for {0}) [DEGRADED]", L"ОЖИДАНИЕ (Цель: {0}) [ОГРАНИЧЕН]", L"等待中（目标: {0}）[降级]"),
    /* ModeStaticAuto */               make_row(L"Trigger Mode: Static (Auto Floor)", L"Режим: Статический (Авто)", L"触发模式: 静态（自动下限）"),
    /* ModeStaticFpsFmt */             make_row(L"Trigger Mode: Static ({0} FPS Floor)", L"Режим: Статический ({0} FPS)", L"触发模式: 静态（{0} FPS 下限）"),
    /* ModeDetBalanced */              make_row(L"Detection: Balanced", L"Детекция: Сбаланс.", L"检测: 均衡"),
    /* ModeDetCompetitive */           make_row(L"Detection: Competitive", L"Детекция: Киберспорт", L"检测: 竞技"),
    /* ModeDetConservative */          make_row(L"Detection: Conservative", L"Детекция: Консерв.", L"检测: 保守"),
    /* ModeDetForensic */              make_row(L"Detection: Forensic", L"Детекция: Детальный", L"检测: 深度"),
    /* ModeDetCustom */                make_row(L"Detection: Custom", L"Детекция: Пользов.", L"检测: 自定义"),
    /* SevTooltipBase */               make_row(L"Filters which captured reports are displayed in the list. Detection sensitivity and minor-event capture are controlled by the Detection Preset in Settings.", L"Фильтрует отображаемые в списке отчеты. Чувствительность детекции и захват мелких событий задаются пресетом в Настройках.", L"筛选列表中显示的已捕获报告。检测灵敏度与轻微事件捕获由“设置”中的检测预设控制。"),
    /* SevTooltipNoteFmt */            make_row(L"\nNote: The active preset gates out {0} before reporting; switch to Forensic in Settings to capture all events.", L"\nПримечание: активный пресет отсекает {0} до создания отчета; выберите «Детальный» в Настройках для захвата всех событий.", L"\n注意: 当前预设会在报告前过滤掉{0}；请在“设置”中切换至“深度”以捕获所有事件。"),
    /* SevTooltipBelowSevere */        make_row(L"events below Severe", L"события ниже «Серьезных»", L"低于“严重”的事件"),
    /* SevTooltipBelowNoticeable */    make_row(L"events below Noticeable", L"события ниже «Заметных»", L"低于“警告”的事件"),
    /* InspectorHeaderTitle */         make_row(L"Diagnostic Report Inspector", L"Инспектор диагностического отчета", L"诊断报告查看器"),
    /* InspectorEventTitleFmt */       make_row(L"Event #{0} - {1}", L"Событие #{0} - {1}", L"事件 #{0} - {1}"),
    /* InspectorConfBadgeFmt */        make_row(L"{0}% Conf", L"{0}% увер.", L"置信度 {0}%"),
    /* InspectorFramesBadgeFmt */      make_row(L"{0} Frames", L"{0} кадр.", L"{0} 帧"),
    /* InspectorNoSelection */         make_row(L"No stutter event selected.", L"Событие статтера не выбрано.", L"未选择任何卡顿事件。"),
    /* InspectorSelectHint */          make_row(L"Select an entry from the list above to inspect root-cause analysis, confidence factors, and supporting evidence timeline.", L"Выберите запись в списке выше для просмотра анализа причин, факторов уверенности и таймлайна свидетельств.", L"请从上方列表选择一条记录以查看根因分析、置信度因子及证据时间轴。"),
    /* InspectorLogsHeader */          make_row(L"ENGINE LOGS & DIAGNOSTIC MESSAGES:", L"ЖУРНАЛ ДВИЖКА И ДИАГНОСТИЧЕСКИЕ СООБЩЕНИЯ:", L"引擎日志与诊断消息:"),
    /* InspectorBannerFmt */           make_row(L"[DIAGNOSTIC REPORT INSPECTOR] Event #{0} | {1}", L"[ИНСПЕКТОР ОТЧЕТА] Событие #{0} | {1}", L"[诊断报告查看器] 事件 #{0} | {1}"),
    /* InspectorLblTargetProcess */    make_row(L"TARGET PROCESS:", L"ЦЕЛЕВОЙ ПРОЦЕСС:", L"目标进程:"),
    /* InspectorLblAudioOrigin */      make_row(L"AUDIO ORIGIN:", L"ИСТОЧНИК АУДИО:", L"音频来源:"),
    /* InspectorLblAttribution */      make_row(L"ATTRIBUTION:", L"АТРИБУЦИЯ:", L"归因:"),
    /* InspectorLblRetainedFrames */   make_row(L"RETAINED FRAMES:", L"СОХРАНЕНО КАДРОВ:", L"保留帧数:"),
    /* InspectorLblTriggerCause */     make_row(L"TRIGGER CAUSE:", L"ПРИЧИНА ТРИГГЕРА:", L"触发原因:"),
    /* InspectorLblBaselineDelivery */ make_row(L"BASELINE DELIVERY:", L"БАЗОВЫЙ ТЕМП:", L"基线帧率:"),
    /* InspectorLblJudderSpan */       make_row(L"JUDDER EPISODE SPAN:", L"ДЛИТЕЛЬНОСТЬ ДЖИТТЕРА:", L"抖动区间时长:"),
    /* InspectorLblAudioGlitch */      make_row(L"AUDIO GLITCH:", L"АУДИО СБОЙ:", L"音频异常:"),
    /* InspectorLblStutterDuration */  make_row(L"STUTTER DURATION:", L"ДЛИТЕЛЬНОСТЬ СТАТТЕРА:", L"卡顿持续时间:"),
    /* InspectorLblCaptureWindow */    make_row(L"CAPTURE WINDOW:", L"ОКНО ЗАХВАТА:", L"捕获窗口:"),
    /* InspectorLblProviderTier */     make_row(L"PROVIDER TIER:", L"УРОВЕНЬ ПРОВАЙДЕРОВ:", L"ETW 提供者级别:"),
    /* InspectorLblEventContext */     make_row(L"EVENT CONTEXT:", L"КОНТЕКСТ СОБЫТИЯ:", L"事件上下文:"),
    /* InspectorNoAnomalies */         make_row(L"ROOT-CAUSE DIAGNOSIS: No anomalies detected exceeding thresholds.", L"ДИАГНОЗ ПРИЧИН: Аномалий, превышающих пороги, не обнаружено.", L"根因诊断: 未检测到超出阈值的异常。"),
    /* InspectorRankedDiagnoses */     make_row(L"RANKED ROOT-CAUSE DIAGNOSES:", L"РАНЖИРОВАННЫЕ ГИПОТЕЗЫ ПРИЧИН:", L"根因诊断排序:"),
    /* InspectorRankFmt */             make_row(L"Rank #{0}: {1}", L"Ранг #{0}: {1}", L"排名 #{0}: {1}"),
    /* InspectorConfidenceFmt */       make_row(L"Confidence: {0}%", L"Уверенность: {0}%", L"置信度: {0}%"),
    /* InspectorSummaryLbl */          make_row(L"Summary:", L"Сводка:", L"摘要:"),
    /* InspectorEvidenceHeaderFmt */   make_row(L"Supporting Evidence Timeline ({0} items):", L"Таймлайн свидетельств ({0} шт.):", L"支持证据时间轴（{0} 项）:"),
    /* InspectorMetricsHeader */       make_row(L"FLIGHT RECORDER METRICS:", L"МЕТРИКИ ЧЕРНОГО ЯЩИКА:", L"详细指标:"),
    /* InspectorTotalEventsFmt */      make_row(L"Total Events: {0}", L"Всего событий: {0}", L"总事件数: {0}"),
    /* InspectorInactiveTag */         make_row(L"(inactive)", L"(неакт.)", L"（未激活）"),
    /* MsgCaptureAlreadyActive */      make_row(L"Capture session is already active or starting.", L"Сеанс записи уже активен или запускается.", L"捕获会话已在运行或正在启动。"),
    /* MsgCaptureNoticeTitle */        make_row(L"Capture Notice", L"Уведомление записи", L"捕获提示"),
    /* BrowseExeFilter */              make_row(L"Executable files (*.exe)", L"Исполняемые файлы (*.exe)", L"可执行文件 (*.exe)"),
    /* BrowseAllFilter */              make_row(L"All files (*.*)", L"Все файлы (*.*)", L"所有文件 (*.*)"),
    /* BrowseTargetTitle */            make_row(L"Select Target Executable", L"Выберите целевой файл", L"选择目标可执行文件"),

    // Phase R3A: Card Renderer & OSD Toast
    /* CardStallDuration */            make_row(L"Stall Duration", L"Длительность задержки", L"停顿持续时间"),
    /* CardJudderSpan */               make_row(L"Judder Span", L"Длительность джиттера", L"抖动持续区间"),
    /* CardEffectiveFramerate */       make_row(L"Effective Framerate", L"Эффективный FPS", L"有效帧率"),
    /* CardTriggerLabel */             make_row(L"Trigger", L"Триггер", L"触发器"),
    /* CardExecutionThread */          make_row(L"Execution Thread", L"Поток выполнения", L"执行线程"),
    /* CardUnconfirmed */              make_row(L"Unconfirmed", L"Не подтверждено", L"未确认"),
    /* CardConfidencePctFmt */         make_row(L"{0}% Confidence", L"{0}% уверенность", L"置信度 {0}%"),
    /* CardNoConclusiveDiag */         make_row(L"No conclusive diagnosis available for this event.", L"Точный диагноз для этого события недоступен.", L"此事件暂无确切诊断结论。"),
    /* CardWarnDegradedAndLossFmt */   make_row(L"[!] Degraded Capture: Kernel ETW inactive | Telemetry Loss: {0} event(s)", L"[!] Ограниченный захват: Kernel ETW неактивен | Потери: {0} соб.", L"[!] 降级捕获: 内核态 ETW 未激活 | 丢失数据: {0} 个事件"),
    /* CardWarnLossFmt */              make_row(L"[!] Telemetry Loss: {0} event(s) dropped upstream", L"[!] Потеря телеметрии: пропущено {0} соб.", L"[!] 数据丢失: 上游丢弃 {0} 个事件"),
    /* CardWarnDegradedFull */         make_row(L"[!] Degraded Capture: Kernel ETW inactive (DPC/ISR, Disk, CSwitch, Page Fault unavailable)", L"[!] Ограниченный захват: Kernel ETW неактивен (DPC/ISR, Диск, CSwitch, Page Fault недоступны)", L"[!] 降级捕获: 内核态 ETW 未激活（DPC/ISR、磁盘、上下文切换、缺页不可用）"),
    /* CardWarnDegradedStd */          make_row(L"[!] Degraded Capture: Kernel ETW inactive (DPC/ISR, Disk, Page Fault unavailable)", L"[!] Ограниченный захват: Kernel ETW неактивен (DPC/ISR, Диск, Page Fault недоступны)", L"[!] 降级捕获: 内核态 ETW 未激活（DPC/ISR、磁盘、缺页不可用）"),
    /* CardAudioUnderrunSub */         make_row(L"Audio buffer underrun", L"Опустошение аудиобуфера", L"音频缓冲区欠载"),
    /* CardJudderSubFmt */             make_row(L"{0} alternations \u00B7 {1}% swing", L"{0} чередований \u00B7 размах {1}%", L"{0} 次交替 \u00B7 波动 {1}%"),
    /* CardRatioOverBaseFmt */         make_row(L"{0}x over {1} ms baseline", L"{0}x от базы {1} мс", L"为 {1} ms 基线的 {0} 倍"),
    /* CardSpikeRatioFmt */            make_row(L"{0}x spike ratio", L"кратность скачка {0}x", L"{0} 倍尖峰倍率"),
    /* CardSingleFrameStall */         make_row(L"Single-frame stall", L"Задержка одного кадра", L"单帧停顿"),
    /* CardAudioOnlyEvent */           make_row(L"Audio-only event", L"Только аудиособытие", L"仅音频事件"),
    /* CardNoTimelineSamples */        make_row(L"No frame timeline samples", L"Нет кадров на таймлайне", L"无帧时间轴采样"),
    /* CardZeroFrameDuration */        make_row(L"Zero frame duration", L"Нулевая длительность кадра", L"零帧持续时间"),
    /* CardBaselineUnavailable */      make_row(L"Baseline framerate unavailable", L"Базовый FPS недоступен", L"基线帧率不可用"),
    /* CardDropDuringStallFmt */       make_row(L"-{0}% drop during stall", L"-{0}% просадка при статтере", L"停顿期间下降 {0}%"),
    /* CardWithinBaseline */           make_row(L"Within baseline", L"В пределах базы", L"在基线范围内"),
    /* CardLoadingScreen */            make_row(L"Loading Screen", L"Экран загрузки", L"加载画面"),
    /* CardStateTransition */          make_row(L"State Transition", L"Смена состояния", L"状态切换"),
    /* CardCpuCoreFmt */               make_row(L"CPU Core {0}", L"Ядро ЦП {0}", L"CPU 核心 {0}"),
    /* CardAudioTimelineTitle */       make_row(L"Audio Underrun Timeline", L"Таймлайн аудиосбоев", L"音频欠载时间轴"),
    /* CardFrameTimelineTitle */       make_row(L"Frame Pacing Timeline", L"Таймлайн темпа кадров", L"帧节奏时间轴"),
    /* CardAudioCapturedVia */         make_row(L"Audio buffer underrun captured via Microsoft-Windows-Audio", L"Опустошение аудиобуфера зафиксировано через Microsoft-Windows-Audio", L"通过 Microsoft-Windows-Audio 捕获的音频缓冲区欠载"),
    /* CardNoTimelinePoints */         make_row(L"No frame timeline points recorded in retained window", L"В окне захвата не зафиксировано кадров для графика", L"保留窗口内未记录到帧时间轴数据点"),
    /* CardTriggerAxisMs */            make_row(L"Trigger (0 ms)", L"Триггер (0 мс)", L"触发点 (0 ms)"),
    /* CardTriggerAxisSec */           make_row(L"Trigger (0.0 s)", L"Триггер (0.0 с)", L"触发点 (0.0 s)"),
    /* CardFooterDesc */               make_row(L"Stuttometer - Real-Time Windows ETW Stutter & Glitch Diagnostic Utility", L"Stuttometer - диагностика статтеров и аудиосбоев Windows через ETW", L"Stuttometer - Windows 实时 ETW 卡顿与故障诊断工具"),
    /* CardMetaFramesFmt */            make_row(L"{0} frames", L"{0} кадр.", L"{0} 帧"),
    /* CardMetaWindowFmt */            make_row(L"{0} window", L"окно {0}", L"窗口 {0}"),
    /* CardMetaAvgFmt */               make_row(L"avg {0} ms", L"средн. {0} мс", L"均值 {0} ms"),
    /* OsdNoDiagnosis */               make_row(L"No diagnosis hypothesis", L"Нет гипотезы диагноза", L"无诊断假设"),

    // Phase R3A: Controller logs
    /* LogWatcherAttachedFmt */        make_row(L"[WATCHER] Attached to {0} (PID {1})", L"[НАБЛЮДАТЕЛЬ] Подключено к {0} (PID {1})", L"[监控] 已附加到 {0} (PID {1})"),
    /* LogWatcherDetachedFmt */        make_row(L"[WATCHER] Target closed - session complete ({0})", L"[НАБЛЮДАТЕЛЬ] Цель закрыта - сеанс завершен ({0})", L"[监控] 目标已关闭 - 会话完成 ({0})"),
    /* LogAutoSaveDirFailedFmt */      make_row(L"[STUTTOMETER] Error: Failed to create auto-save directory: {0}", L"[STUTTOMETER] Ошибка: не удалось создать папку автосохранения: {0}", L"[STUTTOMETER] 错误: 创建自动保存目录失败: {0}"),
    /* LogAutoSaveBundleEnabled */     make_row(L"[STUTTOMETER] Auto-saving session bundle enabled.", L"[STUTTOMETER] Автосохранение пакета сеанса включено.", L"[STUTTOMETER] 已启用会话包自动保存。"),
    /* LogAutoSaveBundleFailed */      make_row(L"[STUTTOMETER] Warning: Failed to open session bundle file.", L"[STUTTOMETER] Предупреждение: не удалось открыть файл пакета сеанса.", L"[STUTTOMETER] 警告: 打开会话包文件失败。"),
    /* LogAutoSaveReportsEnabled */    make_row(L"[STUTTOMETER] Auto-saving reports to directory enabled.", L"[STUTTOMETER] Автосохранение отчетов в папку включено.", L"[STUTTOMETER] 已启用自动保存报告至目录。"),
    /* LogAllConsumersStopped */       make_row(L"[STUTTOMETER] Error: All active ETW trace consumers terminated unexpectedly.", L"[STUTTOMETER] Ошибка: все активные потоки чтения ETW неожиданно завершились.", L"[STUTTOMETER] 错误: 所有活动的 ETW 消费线程意外终止。"),

    // Phase R3B: Benchmark View
    /* BenchResetBtn */                make_row(L"Reset", L"Сброс", L"重置"),
    /* BenchKpiAvgFps */               make_row(L"Avg FPS", L"Средн. FPS", L"平均帧率"),
    /* BenchKpi1PctLow */              make_row(L"1% Low", L"1% мин.", L"1% 低帧"),
    /* BenchKpi01PctLow */             make_row(L"0.1% Low", L"0.1% мин.", L"0.1% 低帧"),
    /* BenchKpiTotalStall */           make_row(L"Total Stall", L"Всего потерь", L"累计停顿"),
    /* BenchKpiWorstStutter */         make_row(L"Worst Stutter", L"Макс. статтер", L"最严重卡顿"),
    /* BenchKpiMinorFiltered */        make_row(L"Minor (Filtered)", L"Мелкие (фильтр)", L"轻微（已过滤）"),
    /* BenchColHypothesis */           make_row(L"HYPOTHESIS", L"ГИПОТЕЗА", L"假设"),
    /* BenchColTopDriver */            make_row(L"TOP DRIVER", L"ОСН. ДРАЙВЕР", L"主要驱动"),
    /* BenchColCount */                make_row(L"COUNT", L"КОЛ-ВО", L"次数"),
    /* BenchColTotalStall */           make_row(L"TOTAL STALL", L"СУММАРНО", L"累计停顿"),
    /* BenchColStallPct */             make_row(L"STALL %", L"ДОЛЯ %", L"占比 %"),
    /* BenchSubMonitorAllAudioFmt */   make_row(L"Monitor-All  |  Stutters: {0}  |  Audio: {1}", L"Вся система  |  Статтеры: {0}  |  Аудио: {1}", L"全局监控  |  卡顿: {0}  |  音频: {1}"),
    /* BenchSubMonitorAllFmt */        make_row(L"Monitor-All  |  Stutters Detected: {0}", L"Вся система  |  Статтеров: {0}", L"全局监控  |  检测到卡顿: {0}"),
    /* BenchSubWaitingTargetFmt */     make_row(L"Waiting for {0}...", L"Ожидание {0}...", L"等待 {0} 启动..."),
    /* BenchSubActiveSystemWide */     make_row(L"Session active - monitoring system-wide", L"Сеанс активен - мониторинг всей системы", L"会话已激活 - 全局监控中"),
    /* BenchSubActiveWaitingFrames */  make_row(L"Session active - waiting for frames...", L"Сеанс активен - ожидание кадров...", L"会话已激活 - 等待帧数据..."),
    /* BenchSubIdleStart */            make_row(L"Session idle - click Start to begin monitoring", L"Ожидание - нажмите «Старт» для начала мониторинга", L"会话空闲 - 点击“开始”以启动监测"),
    /* BenchSubMetricsAudioFmt */      make_row(L"Duration: {0}  |  Total Frames: {1}  |  Stutters: {2}  |  Audio: {3}", L"Длительность: {0}  |  Кадры: {1}  |  Статтеры: {2}  |  Аудио: {3}", L"时长: {0}  |  总帧数: {1}  |  卡顿: {2}  |  音频: {3}"),
    /* BenchSubMetricsFmt */           make_row(L"Duration: {0}  |  Total Frames: {1}  |  Stutters Detected: {2}", L"Длительность: {0}  |  Кадры: {1}  |  Статтеров: {2}", L"时长: {0}  |  总帧数: {1}  |  检测到卡顿: {2}"),
    /* BenchCadenceBaseline */         make_row(L"Baseline Cadence", L"Базовый темп", L"基线帧节奏"),
    /* BenchCadenceDynTrigger */       make_row(L"Dynamic Trigger", L"Динам. триггер", L"动态触发"),
    /* BenchCadenceStaticThresh */     make_row(L"Static Threshold", L"Статич. порог", L"静态阈值"),
    /* BenchCadenceActiveProfile */    make_row(L"Active Profile", L"Профиль", L"当前配置"),
    /* BenchCadenceBindingFloor */     make_row(L"Binding Floor", L"Активный порог", L"当前生效下限"),
    /* BenchCadenceUnfocusedSkip */    make_row(L"Unfocused Skip", L"Без фокуса", L"后台跳过"),
    /* BenchCadencePendingWarmup */    make_row(L"Pending warmup (\u22658 frames)", L"Прогрев (\u22658 кадров)", L"预热中（\u22658 帧）"),
    /* BenchCadenceDynamic */          make_row(L"Dynamic", L"Динамич.", L"动态"),
    /* BenchCadenceStatic */           make_row(L"Static", L"Статич.", L"静态"),
    /* BenchCadenceMarginFmt */        make_row(L"\u2265 {0} ms ({1} ms + 5% margin)", L"\u2265 {0} мс ({1} мс + 5%)", L"\u2265 {0} ms ({1} ms + 5% 余量)"),
    /* BenchCadenceFramesFmt */        make_row(L"{0} frames", L"{0} кадр.", L"{0} 帧"),
    /* BenchProfAutoAdaptive */        make_row(L"Auto-Adaptive", L"Автоадаптивный", L"自动适配"),
    /* BenchProfHighRefresh */         make_row(L"High-Refresh / Low-Latency", L"Высокая герцовка / низк. задержка", L"高刷 / 低延迟"),
    /* BenchProfConservative */        make_row(L"Standard Presentation (Console Parity)", L"Стандартный (консольный паритет)", L"标准呈现（类主机节奏）"),
    /* BenchProfCustom */              make_row(L"Custom", L"Пользовательский", L"自定义"),
    /* BenchEmptyNoTelemetry */        make_row(L"No session telemetry recorded yet.", L"Телеметрия сеанса еще не записана.", L"尚未记录会话数据。"),
    /* BenchEmptySmooth */             make_row(L"No stutters recorded in current session. Frame pacing is smooth.", L"Статтеры не зафиксированы. Темп кадров стабильный.", L"当前会话未记录到卡顿，帧节奏平滑。"),
    /* BenchResetConfirmTitle */       make_row(L"Reset Session Benchmark", L"Сброс сводки сеанса", L"重置会话汇总"),
    /* BenchResetConfirmBody */        make_row(L"This will permanently clear all session benchmark data, including frame pacing statistics and cumulative root-cause attribution.\n\nContinue?", L"Все данные сводки сеанса, включая статистику темпа кадров и суммарную атрибуцию причин, будут очищены.\n\nПродолжить?", L"此操作将永久清除所有会话汇总数据，包括帧节奏统计和累计根因归因。\n\n是否继续？"),
    /* BenchMetaJudderPeriodicFmt */   make_row(L"Judder: {0} ep ({1} ms)  |  Periodic: {2}/{3} every ~{4}s (\u00B1{5}s)", L"Джиттер: {0} эп. ({1} мс)  |  Период.: {2}/{3} каждые ~{4}с (\u00B1{5}с)", L"抖动: {0} 次 ({1} ms)  |  周期性: {2}/{3} 每 ~{4}s (\u00B1{5}s)"),
    /* BenchMetaJudderFmt */           make_row(L"Judder: {0} episode(s), {1} ms total span (worst {2} ms)", L"Джиттер: {0} эп., {1} мс всего (макс. {2} мс)", L"抖动: {0} 段，总计 {1} ms（最长 {2} ms）"),
    /* BenchMetaPeriodicFmt */         make_row(L"Periodic: {0}/{1} every ~{2}s (\u00B1{3}s)", L"Период.: {0}/{1} каждые ~{2}с (\u00B1{3}с)", L"周期性: {0}/{1} 每 ~{2}s (\u00B1{3}s)"),

    // Phase R3B: Settings Dialog
    /* SettingsWindowTitle */          make_row(L"Stuttometer Settings", L"Настройки Stuttometer", L"Stuttometer 设置"),
    /* SettingsUnlockAdvanced */       make_row(L"Unlock Advanced Settings", L"Разблокировать расширенные", L"解锁高级设置"),
    /* SettingsComboScaleSmall */      make_row(L"Small (100%)", L"Мелкий (100%)", L"小 (100%)"),
    /* SettingsComboScaleMedium */     make_row(L"Medium (125%)", L"Средний (125%)", L"中 (125%)"),
    /* SettingsComboScaleLarge */      make_row(L"Large (150%)", L"Крупный (150%)", L"大 (150%)"),
    /* SettingsLblHotkey */            make_row(L"Capture Hotkey:", L"Горячая клавиша:", L"捕获快捷键:"),
    /* SettingsLblScale */             make_row(L"Scale:", L"Масштаб:", L"缩放:"),
    /* SettingsChkSoundCues */         make_row(L"Enable Sound Cues", L"Звуковые сигналы", L"启用声音提示"),
    /* SettingsChkRedactPii */         make_row(L"Redact Personal Info (usernames & paths)", L"Скрывать личные данные (имена и пути)", L"隐藏个人信息（用户名与路径）"),
    /* SettingsChkAudioGlitch */       make_row(L"Enable Audio Glitch Trigger", L"Триггер аудиосбоев", L"启用音频异常触发"),
    /* SettingsChkAutoSave */          make_row(L"Auto-save Reports", L"Автосохранение", L"自动保存报告"),
    /* SettingsLblFormat */            make_row(L"Format:", L"Формат:", L"格式:"),
    /* SettingsLblOutputFolder */      make_row(L"Output Folder:", L"Папка отчетов:", L"输出目录:"),
    /* SettingsChkOsdToast */          make_row(L"Enable In-Game OSD Toast", L"OSD-уведомления в игре", L"启用游戏内 OSD 提示"),
    /* SettingsLblPosition */          make_row(L"Position:", L"Позиция:", L"位置:"),
    /* SettingsLblOsdSeverity */       make_row(L"Severity:", L"Уровень:", L"级别:"),
    /* SettingsLblProviderTier */      make_row(L"Provider Tier:", L"Уровень ETW:", L"ETW 提供者级别:"),
    /* SettingsLblBufferCapacity */    make_row(L"Buffer Capacity:", L"Размер буфера:", L"缓冲区容量:"),
    /* SettingsSubCaptureWindows */    make_row(L"Event Capture Windows", L"Окна захвата событий", L"事件捕获窗口"),
    /* SettingsLblPreWindow */         make_row(L"Pre-Event Window:", L"Окно до триггера:", L"触发前窗口:"),
    /* SettingsLblPostWindow */        make_row(L"Post-Event Window:", L"Окно после триггера:", L"触发后窗口:"),
    /* SettingsLblCooldown */          make_row(L"Trigger Cooldown:", L"Кулдаун триггера:", L"触发冷却:"),
    /* SettingsLblDetPreset */         make_row(L"Detection Preset:", L"Пресет детекции:", L"检测预设:"),
    /* SettingsLblTrigMode */          make_row(L"Trigger Mode:", L"Режим триггера:", L"触发模式:"),
    /* SettingsLblSensProfile */       make_row(L"Sensitivity Profile:", L"Профиль чувств.:", L"灵敏度配置:"),
    /* SettingsLblTargetFps */         make_row(L"Target FPS Floor:", L"Мин. порог FPS:", L"目标 FPS 下限:"),
    /* SettingsLblSpikeMult */         make_row(L"Spike Multiplier:", L"Множ. скачка:", L"尖峰倍率:"),
    /* SettingsLblMinDelta */          make_row(L"Min Spike Delta:", L"Мин. дельта:", L"最小增量:"),
    /* SettingsChkJudder */            make_row(L"Enable Judder Detection", L"Детекция джиттера", L"启用抖动检测"),
    /* SettingsLblMinAlt */            make_row(L"Min Alternations:", L"Мин. чередований:", L"最少交替次数:"),
    /* SettingsChkSuppressTrans */     make_row(L"Suppress Loading / Transition Stutters (OSD & Benchmark)", L"Скрывать статтеры загрузок и переходов (OSD и сводка)", L"忽略加载与场景切换卡顿（OSD 与汇总）"),
    /* SettingsSubCpuGpu */            make_row(L"CPU & GPU Pipeline", L"Конвейер CPU и GPU", L"CPU 与 GPU 管线"),
    /* SettingsSubMemStorage */        make_row(L"Memory & Storage", L"Память и накопитель", L"内存与存储"),
    /* SettingsLblDpcSpike */          make_row(L"Driver DPC Spike:", L"Скачок DPC:", L"驱动 DPC 尖峰:"),
    /* SettingsLblIsrSpike */          make_row(L"Driver ISR Spike:", L"Скачок ISR:", L"驱动 ISR 尖峰:"),
    /* SettingsLblCswitchPreempt */    make_row(L"Thread Preempt:", L"Вытеснение:", L"线程抢占:"),
    /* SettingsLblSmiGap */            make_row(L"BIOS SMI Gap:", L"Разрыв SMI:", L"BIOS SMI 间隙:"),
    /* SettingsLblD3d12Pso */          make_row(L"D3D12 PSO Compile:", L"Компил. PSO:", L"D3D12 PSO 编译:"),
    /* SettingsLblDiskIo */            make_row(L"Disk I/O Stall:", L"Задержка диска:", L"磁盘 I/O 停顿:"),
    /* SettingsLblVirtualAlloc */      make_row(L"VirtualAlloc:", L"VirtualAlloc:", L"VirtualAlloc:"),
    /* SettingsLblWsTrim */            make_row(L"Working Set Trim:", L"Сжатие WS:", L"工作集修剪:"),
    /* SettingsLblPhysMem */           make_row(L"Physical Alloc:", L"Физ. память:", L"物理内存分配:"),
    /* SettingsLblVramEviction */      make_row(L"VRAM Eviction:", L"Выгрузка VRAM:", L"显存换出:"),
    /* SettingsHintStaticNa */         make_row(L"(N/A in Static Only mode)", L"(Недоступно в статическом режиме)", L"（静态模式下不可用）"),
    /* SettingsHintCustomLocked */     make_row(L"Custom profile active - click 'Unlock Advanced Settings' below to edit", L"Выбран польз. профиль - разблокируйте расширенные настройки ниже", L"自定义配置已启用 - 请先勾选下方的“解锁高级设置”再编辑"),
    /* SettingsHintPresetLocked */     make_row(L"Preset locked - select Custom to edit (manual edits demote preset to Custom)", L"Пресет заблокирован - выберите «Пользовательский» для редактирования", L"预设已锁定 - 选择“自定义”以编辑（手动修改将切换为自定义预设）"),
    /* SettingsHintTargetDisplayFmt */ make_row(L"Auto (Target display: {0} Hz)", L"Авто (Целевой дисплей: {0} Гц)", L"自动（目标显示器: {0} Hz）"),
    /* SettingsHintPrimaryDisplayFmt */make_row(L"Auto (Primary display: {0} Hz)", L"Авто (Основной дисплей: {0} Гц)", L"自动（主显示器: {0} Hz）"),
    /* SettingsHintHighFpsFloor */     make_row(L"10 \u2013 500 FPS (High floor: high sensitivity)", L"10 \u2013 500 FPS (Высокий порог: макс. чувств.)", L"10 \u2013 500 FPS（高下限: 高灵敏度）"),
    /* SettingsHintManualFpsFloor */   make_row(L"10 \u2013 500 FPS (Manual floor)", L"10 \u2013 500 FPS (Ручной порог)", L"10 \u2013 500 FPS（手动下限）"),
    /* SettingsSafeguardTitle */       make_row(L"Advanced Settings Safeguard", L"Защита расширенных настроек", L"高级设置保护"),
    /* SettingsSafeguardUnlockBody */  make_row(L"Modifying ETW provider tiers, buffer capacities, frame pacing triggers, or anomaly thresholds can impact diagnostic accuracy, memory consumption, or ETW tracing overhead.\n\nAre you sure you want to unlock advanced settings?", L"Изменение уровней провайдеров ETW, размера буфера, триггеров темпа кадров или порогов аномалий может повлиять на точность диагностики, расход памяти и нагрузку ETW.\n\nРазблокировать расширенные настройки?", L"修改 ETW 提供者级别、缓冲区容量、帧节奏触发器或异常阈值可能会影响诊断准确度、内存占用或 ETW 跟踪开销。\n\n确定要解锁高级设置吗？"),
    /* SettingsSafeguardCustomPresetBody */ make_row(L"Custom preset allows modifying frame pacing multipliers and minimum spike deltas, which directly affect stutter detection sensitivity.\n\nAre you sure you want to unlock advanced settings?", L"Пользовательский пресет позволяет менять множители и минимальные дельты скачков, что напрямую влияет на чувствительность детекции.\n\nРазблокировать расширенные настройки?", L"自定义预设允许修改帧节奏倍率和最小尖峰增量，这将直接影响卡顿检测灵敏度。\n\n确定要解锁高级设置吗？"),
    /* SettingsSafeguardCustomProfileBody */make_row(L"Custom profile allows modifying frame pacing multipliers and minimum spike deltas, which directly affect stutter detection sensitivity.\n\nAre you sure you want to unlock advanced settings?", L"Пользовательский профиль позволяет менять множители и минимальные дельты скачков, что напрямую влияет на чувствительность детекции.\n\nРазблокировать расширенные настройки?", L"自定义配置允许修改帧节奏倍率和最小尖峰增量，这将直接影响卡顿检测灵敏度。\n\n确定要解锁高级设置吗？"),
    /* SettingsInvalidTargetFps */     make_row(L"Please enter a valid Target FPS Floor between 10 and 500, or 'Auto'.", L"Введите корректный порог FPS от 10 до 500 или «Auto».", L"请输入 10 到 500 之间的有效目标 FPS 下限，或输入“Auto”。"),
    /* SettingsInvalidSpikeMult */     make_row(L"Please enter a valid Spike Multiplier between 1.2 and 10.0.", L"Введите корректный множитель скачка от 1.2 до 10.0.", L"请输入 1.2 到 10.0 之间的有效尖峰倍率。"),
    /* SettingsInvalidMinDelta */      make_row(L"Please enter a valid Min Spike Delta between 1.0 and 50.0 ms.", L"Введите корректную минимальную дельту от 1.0 до 50.0 мс.", L"请输入 1.0 到 50.0 ms 之间的有效最小尖峰增量。"),
    /* SettingsInvalidJudderAlt */     make_row(L"Please enter a valid Judder Min Alternations integer between 1 and 50.", L"Введите целое число чередований джиттера от 1 до 50.", L"请输入 1 到 50 之间的有效抖动最少交替次数（整数）。"),
    /* SettingsHotkeyConflictTitle */  make_row(L"Hotkey Conflict", L"Конфликт горячей клавиши", L"快捷键冲突"),
    /* SettingsHotkeyConflictBodyFmt */make_row(L"Warning: The shortcut {0} is currently in use by another application. Shortcut toggle capture will not be active until a different key is selected.", L"Предупреждение: сочетание {0} уже занято другим приложением. Переключение записи по горячей клавише не будет работать, пока вы не выберете другую клавишу.", L"警告: 快捷键 {0} 已被其他应用程序占用。在选择其他按键前，快捷键切换捕获将无法生效。"),
    /* SettingsBrowseAutoSaveTitle */  make_row(L"Select Stuttometer Auto-Save Reports Folder", L"Выберите папку автосохранения отчетов Stuttometer", L"选择 Stuttometer 自动保存报告目录"),
    /* SettingsComboPresetBalanced */  make_row(L"Balanced (General Gaming)", L"Сбалансированный (игры)", L"均衡（常规游戏）"),
    /* SettingsComboPresetCompetitive */make_row(L"Competitive (High Refresh / Esports)", L"Киберспорт (высокая герцовка)", L"竞技（高刷 / 电竞）"),
    /* SettingsComboPresetConservative */make_row(L"Conservative (High Floor / Minimal Alerts)", L"Консервативный (меньше ложных)", L"保守（高下限 / 极简提醒）"),
    /* SettingsComboPresetForensic */  make_row(L"Forensic (Full Micro-Stutter Analysis)", L"Детальный (все микростаттеры)", L"深度（完整微卡顿分析）"),
    /* SettingsComboPresetCustom */    make_row(L"Custom", L"Пользовательский", L"自定义"),
    /* SettingsComboModeHybrid */      make_row(L"Hybrid (Relative + Judder) [Default]", L"Гибридный (относит. + джиттер)", L"混合（相对 + 抖动）[默认]"),
    /* SettingsComboModeDynamic */     make_row(L"Dynamic Only (Relative & Judder)", L"Только динамический", L"仅动态（相对与抖动）"),
    /* SettingsComboModeStatic */      make_row(L"Static FPS Floor Only", L"Только статический порог FPS", L"仅静态 FPS 下限"),
    /* SettingsComboProfAuto */        make_row(L"Auto-Adaptive (Dynamic Baseline)", L"Автоадаптивный (динам. база)", L"自动适配（动态基线）"),
    /* SettingsComboProfHighRefreshFmt */make_row(L"High-Refresh / Low-Latency ({0}x / {1}ms)", L"Высокая герцовка ({0}x / {1} мс)", L"高刷 / 低延迟 ({0}x / {1}ms)"),
    /* SettingsComboProfConservativeFmt */make_row(L"Standard Presentation (Console Parity: {0}x / {1}ms)", L"Стандартный ({0}x / {1} мс)", L"标准呈现（类主机节奏: {0}x / {1}ms）"),
    /* SettingsComboProfCustom */      make_row(L"Custom", L"Пользовательский", L"自定义"),
    /* SettingsComboTierStandard */    make_row(L"Standard (DPC/ISR + Disk + DXGI)", L"Стандартный (DPC/ISR + Диск + DXGI)", L"标准（DPC/ISR + 磁盘 + DXGI）"),
    /* SettingsComboTierFull */        make_row(L"Full (+ Context Switch + D3D12 + Memory)", L"Полный (+ CSwitch + D3D12 + Память)", L"完整（+ 上下文切换 + D3D12 + 内存）"),
    /* SettingsComboTierMinimal */     make_row(L"Minimal (DXGI Present Only)", L"Минимальный (только DXGI Present)", L"精简（仅 DXGI 呈现）"),
    /* SettingsComboAutoSavePerTrigger */make_row(L"Per-Trigger JSON", L"Отдельный JSON", L"按触发保存 JSON"),
    /* SettingsComboAutoSaveBundle */  make_row(L"Session Bundle", L"Пакет сеанса", L"会话打包文件"),
    /* SettingsComboOsdTopRight */     make_row(L"Top Right", L"Сверху справа", L"右上角"),
    /* SettingsComboOsdBottomRight */  make_row(L"Bottom Right", L"Снизу справа", L"右下角"),
    /* SettingsComboOsdTopLeft */      make_row(L"Top Left", L"Сверху слева", L"左上角"),
    /* SettingsComboOsdBottomLeft */   make_row(L"Bottom Left", L"Снизу слева", L"左下角"),
    /* SettingsTipBuffer */            make_row(L"Number of event slots in the flight recorder ring. Higher = more history retained, more RAM used.", L"Число слотов в кольцевом буфере. Больше слотов = длиннее история, выше расход ОЗУ.", L"环形缓冲区的事件槽数量。数值越大保留历史越长，内存占用越高。"),
    /* SettingsTipTier */              make_row(L"Standard covers DPC/ISR/Disk I/O. Full adds Context Switch. Minimal is DXGI Present only.", L"Стандартный включает DPC/ISR/Диск. Полный добавляет CSwitch. Минимальный - только DXGI.", L"标准涵盖 DPC/ISR/磁盘 I/O；完整增加上下文切换；精简仅采集 DXGI 呈现。"),
    /* SettingsTipDpc */               make_row(L"Duration above which a driver DPC routine is flagged as an anomaly.", L"Длительность DPC драйвера, выше которой событие считается аномалией.", L"驱动 DPC 例程耗时超过此值将被标记为异常。"),
    /* SettingsTipIsr */               make_row(L"Duration above which a driver ISR routine is flagged as an anomaly.", L"Длительность ISR драйвера, выше которой событие считается аномалией.", L"驱动 ISR 例程耗时超过此值将被标记为异常。"),
    /* SettingsTipDisk */              make_row(L"Duration above which a disk I/O request is flagged as an anomaly stall.", L"Длительность операции диска, выше которой она считается задержкой.", L"磁盘 I/O 请求耗时超过此值将被标记为异常停顿。"),
    /* SettingsTipCswitch */           make_row(L"Duration above which thread preemption is flagged as scheduling contention.", L"Длительность вытеснения потока, выше которой фиксируется конкуренция.", L"线程被抢占时长超过此值将被标记为调度争用。"),
    /* SettingsTipSmi */               make_row(L"Execution gap above which firmware System Management Interrupts (SMI) are flagged.", L"Разрыв выполнения, выше которого подозревается прерывание BIOS SMI.", L"执行间隙超过此值将被标记为固件系统管理中断 (SMI)。"),
    /* SettingsTipMemAlloc */          make_row(L"Minimum VirtualAlloc size that flags an allocation stall (MB).", L"Минимальный размер VirtualAlloc (МБ) для фиксации задержки выделения.", L"触发分配停顿标记的最小 VirtualAlloc 大小 (MB)。"),
    /* SettingsTipMemTrim */           make_row(L"Minimum working set trim size that flags an OS memory pressure stall (MB).", L"Минимальный объем сжатия рабочего набора (МБ) для фиксации нехватки памяти.", L"触发系统内存压力停顿标记的最小工作集修剪大小 (MB)。"),
    /* SettingsTipMemPhys */           make_row(L"Duration above which physical memory locking is flagged as high latency.", L"Длительность выделения физ. памяти, выше которой фиксируется задержка.", L"物理内存锁定耗时超过此值将被标记为高延迟。"),
    /* SettingsTipD3d12Pso */          make_row(L"Duration above which runtime D3D12 pipeline state object (PSO) compilation is flagged.", L"Длительность компиляции D3D12 PSO, выше которой фиксируется статтер.", L"运行时 D3D12 管线状态对象 (PSO) 编译耗时超过此值将被标记。"),
    /* SettingsTipVramDemoted */       make_row(L"Amount of VRAM demoted to system RAM that flags a paging stall (MB).", L"Объем выгрузки VRAM в ОЗУ (МБ) для фиксации задержки пейджинга.", L"显存数据移至系统内存的量超过此值 (MB) 将标记为换页停顿。"),
    /* SettingsTipSpikeMult */         make_row(L"Frame time ratio relative to rolling baseline that flags a pacing spike.", L"Во сколько раз кадр должен превысить базу для фиксации скачка.", L"帧时间相对于滚动基线的倍率超过此值将被标记为节奏尖峰。"),
    /* SettingsTipMinDelta */          make_row(L"Minimum absolute millisecond spike difference required above baseline.", L"Минимальное абсолютное превышение над базой в миллисекундах.", L"高于基线所需的最小绝对毫秒增量差。"),
    /* SettingsTipJudderAlt */         make_row(L"Minimum consecutive short/long frame alternations to constitute a judder episode.", L"Минимум чередований коротких и длинных кадров для эпизода джиттера.", L"构成抖动事件所需的最少连续长短帧交替次数。"),
    /* SettingsTipSound */             make_row(L"Plays audible synthesized cue when capture starts or stops.", L"Воспроизводит звуковой сигнал при старте и остановке записи.", L"开始或停止捕获时播放合成提示音。"),
    /* SettingsTipRedact */            make_row(L"Redacts user paths and identifiable details in exported reports.", L"Скрывает пути пользователей и личные данные в экспортируемых отчетах.", L"在导出的报告中隐藏用户路径和可识别信息。"),
    /* SettingsTipAudio */             make_row(L"Enables audio buffer underrun glitch capture and correlation.", L"Включает захват и анализ сбоев опустошения аудиобуфера.", L"启用音频缓冲区欠载故障捕获与关联分析。"),
    /* SettingsTipOsd */               make_row(L"Displays in-game toast notifications when stutters occur. May be suppressed by some games in exclusive fullscreen (borderless windowed mode ensures visibility).", L"Показывает уведомления поверх игры при статтерах. В полноэкранном эксклюзивном режиме может скрываться игрой (используйте окно без рамок).", L"发生卡顿时在游戏内显示悬浮通知。部分游戏在独占全屏下可能会隐藏它（无边框窗口模式可确保显示）。")
}};

consteval bool validate_table() {
    for (std::size_t i = 0; i < kStrCount; ++i) {
        for (std::size_t l = 0; l < kLangCount; ++l) {
            const auto sv = kTable[i][l];
            if (sv.empty()) {
                return false;
            }
            for (wchar_t ch : sv) {
                if (ch == static_cast<wchar_t>(0x2014)) {
                    return false;
                }
            }
        }
    }
    return true;
}

static_assert(kTable.size() == kStrCount, "kTable size must match StrId::COUNT");
static_assert(validate_table(), "Every StrId must be non-empty across EN/RU/ZH_CN and contain no U+2014 em dashes");

std::wstring utf8_to_wide_local(std::string_view sv) {
    if (sv.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, sv.data(), static_cast<int>(sv.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, sv.data(), static_cast<int>(sv.size()), out.data(), needed);
    return out;
}

} // namespace

UiLanguage active_language() noexcept {
    const uint8_t raw = g_active_lang.load(std::memory_order_relaxed);
    if (raw >= static_cast<uint8_t>(UiLanguage::COUNT)) {
        return UiLanguage::EN;
    }
    return static_cast<UiLanguage>(raw);
}

void set_active_language(UiLanguage lang) noexcept {
    const uint8_t idx = (static_cast<std::size_t>(lang) < kLangCount)
        ? static_cast<uint8_t>(lang)
        : static_cast<uint8_t>(UiLanguage::EN);
    g_active_lang.store(idx, std::memory_order_relaxed);
}

UiLanguage detect_system_language() noexcept {
    const LANGID lang_id = GetUserDefaultUILanguage();
    const WORD primary = PRIMARYLANGID(lang_id);
    const WORD sub = SUBLANGID(lang_id);

    if (primary == LANG_RUSSIAN) {
        return UiLanguage::RU;
    }
    if (primary == LANG_CHINESE &&
        (sub == SUBLANG_CHINESE_SIMPLIFIED || sub == SUBLANG_CHINESE_SINGAPORE)) {
        return UiLanguage::ZH_CN;
    }
    return UiLanguage::EN;
}

UiLanguage resolve_config_language(std::string_view lang_cfg) noexcept {
    if (lang_cfg == "ru") return UiLanguage::RU;
    if (lang_cfg == "zh-CN") return UiLanguage::ZH_CN;
    if (lang_cfg == "en") return UiLanguage::EN;
    if (lang_cfg == "auto" || lang_cfg.empty()) {
        return detect_system_language();
    }
    return UiLanguage::EN;
}

UiLanguage apply_config_language(std::string_view lang_cfg) noexcept {
    const UiLanguage resolved = resolve_config_language(lang_cfg);
    set_active_language(resolved);
    return resolved;
}

std::string_view language_config_key(UiLanguage lang) noexcept {
    switch (lang) {
        case UiLanguage::RU:    return "ru";
        case UiLanguage::ZH_CN: return "zh-CN";
        case UiLanguage::EN:
        default:                return "en";
    }
}

const wchar_t* ui_font_family() noexcept {
    if (active_language() == UiLanguage::ZH_CN) {
        return L"Microsoft YaHei UI";
    }
    return L"Segoe UI";
}

std::wstring_view tr_lang(UiLanguage lang, StrId id) noexcept {
    const std::size_t idx = static_cast<std::size_t>(id);
    if (idx >= kStrCount) {
        return L"";
    }
    const std::size_t lang_idx = (static_cast<std::size_t>(lang) < kLangCount)
        ? static_cast<std::size_t>(lang)
        : 0;
    std::wstring_view sv = kTable[idx][lang_idx];
    if (sv.empty()) {
        sv = kTable[idx][0];
    }
    return sv;
}

std::wstring_view tr(StrId id) noexcept {
    return tr_lang(active_language(), id);
}

std::wstring tr_fmt(StrId id, std::initializer_list<std::wstring_view> args) {
    const std::wstring_view tmpl = tr(id);
    std::wstring out;
    out.reserve(tmpl.size() + args.size() * 16);

    const auto* arg_data = args.begin();
    const std::size_t arg_count = args.size();

    for (std::size_t i = 0; i < tmpl.size(); ++i) {
        if (tmpl[i] == L'{' && i + 2 < tmpl.size()) {
            std::size_t pos = i + 1;
            std::size_t index = 0;
            bool has_digit = false;
            while (pos < tmpl.size() && tmpl[pos] >= L'0' && tmpl[pos] <= L'9') {
                has_digit = true;
                index = index * 10 + static_cast<std::size_t>(tmpl[pos] - L'0');
                ++pos;
            }
            if (has_digit && pos < tmpl.size() && tmpl[pos] == L'}' && index < arg_count) {
                out.append(arg_data[index]);
                i = pos;
                continue;
            }
        }
        out.push_back(tmpl[i]);
    }
    return out;
}

std::wstring_view tr_display_reason(std::string_view raw) noexcept {
    if (raw == "STATIC_THRESHOLD" || raw == "Static Threshold")             return tr(StrId::ReasonStaticThreshold);
    if (raw == "RELATIVE_SPIKE" || raw == "Relative Spike")                 return tr(StrId::ReasonRelativeSpike);
    if (raw == "STATISTICAL_OUTLIER" || raw == "Statistical Outlier")       return tr(StrId::ReasonStatisticalOutlier);
    if (raw == "CADENCE_JUDDER" || raw == "Cadence Judder")                 return tr(StrId::ReasonCadenceJudder);
    if (raw == "AUDIO_BUFFER_UNDERRUN" || raw == "Audio Underrun")          return tr(StrId::ReasonAudioUnderrun);
    if (raw == "DWM_COMPOSITOR_GLITCH" || raw == "DWM Compositor Glitch")   return tr(StrId::ReasonDwmCompositorGlitch);
    if (raw == "NONE" || raw == "None" || raw.empty())                      return tr(StrId::None);
    return {};
}

std::wstring_view tr_display_source(std::string_view raw) noexcept {
    if (raw == "DXGI_PRESENT_STUTTER" || raw == "DXGI Present")             return tr(StrId::SourceDxgiPresent);
    if (raw == "AUDIO_GLITCH" || raw == "Audio Glitch")                     return tr(StrId::SourceAudioGlitch);
    if (raw == "MANUAL" || raw == "Manual")                                 return tr(StrId::SourceManual);
    if (raw == "KERNEL_FRAME_STALL" || raw == "Kernel Frame Stall")         return tr(StrId::SourceKernelFrameStall);
    if (raw == "DWM_GLITCH" || raw == "DWM Glitch")                         return tr(StrId::SourceDwmGlitch);
    if (raw == "FRAME_PACING_JUDDER" || raw == "Pacing Judder")             return tr(StrId::SourcePacingJudder);
    if (raw == "NONE" || raw == "None" || raw.empty())                      return tr(StrId::None);
    return {};
}

std::wstring_view tr_display_hypothesis(std::string_view raw) noexcept {
    if (raw == "dpc_isr_spike")                                             return tr(StrId::HypDpcIsrSpike);
    if (raw == "disk_io_stall")                                             return tr(StrId::HypDiskIoStall);
    if (raw == "context_switch_interference")                               return tr(StrId::HypContextSwitchInterference);
    if (raw == "gpu_pipeline_stall")                                        return tr(StrId::HypGpuPipelineStall);
    if (raw == "dwm_compositor_stall")                                      return tr(StrId::HypDwmCompositorStall);
    if (raw == "page_fault_stall")                                          return tr(StrId::HypPageFaultStall);
    if (raw == "thermal_throttle")                                          return tr(StrId::HypThermalThrottle);
    if (raw == "antimalware_interference")                                  return tr(StrId::HypAntimalwareInterference);
    if (raw == "d3d12_shader_pso_compilation_stall")                        return tr(StrId::HypD3d12ShaderCompile);
    if (raw == "vram_exhaustion_paging_stall")                              return tr(StrId::HypVramExhaustion);
    if (raw == "virtual_memory_allocation_stall")                           return tr(StrId::HypVirtualAllocStall);
    if (raw == "low_memory_working_set_trim_stall")                         return tr(StrId::HypWorkingSetTrimStall);
    if (raw == "physical_memory_allocation_latency")                        return tr(StrId::HypPhysicalAllocStall);
    if (raw == "frame_pacing_judder")                                       return tr(StrId::HypFramePacingJudder);
    if (raw == "unprofiled_hardware_or_smi_stall")                          return tr(StrId::HypUnprofiledHardwareSmi);
    if (raw == "insufficient_evidence")                                     return tr(StrId::HypInsufficientEvidence);
    if (raw == "unattributed")                                              return tr(StrId::HypUnattributed);
    if (raw == "none" || raw == "None" || raw.empty())                      return tr(StrId::None);
    if (raw == "Other")                                                     return tr(StrId::Other);
    return {};
}

std::wstring_view tr_attribution(std::uint8_t tag_value) noexcept {
    switch (tag_value) {
        case 0:  return tr(StrId::AttrGameEngine);
        case 1:  return tr(StrId::AttrDwmComposition);
        case 2:  return tr(StrId::AttrExternalContention);
        case 3:
        default: return tr(StrId::AttrUnknown);
    }
}

std::wstring_view tr_attribution_title(std::uint8_t tag_value) noexcept {
    switch (tag_value) {
        case 0:  return tr(StrId::AttrTitleGameEngine);
        case 1:  return tr(StrId::AttrTitleDwmComposition);
        case 2:  return tr(StrId::AttrTitleExternalContention);
        case 3:
        default: return tr(StrId::AttrTitleUnknown);
    }
}

std::wstring_view tr_severity(std::uint8_t sev_value) noexcept {
    switch (sev_value) {
        case 1:  return tr(StrId::SevWarning);
        case 2:  return tr(StrId::SevDanger);
        case 0:
        default: return tr(StrId::SevNormal);
    }
}

std::wstring format_etw_error_localized(
    std::uint32_t win32_err,
    bool is_elevated,
    std::string_view anticheat_driver_hint) {
    std::wstring msg;
    switch (win32_err) {
        case ERROR_SUCCESS:
            msg = std::wstring(tr(StrId::EtwErrSuccess));
            break;
        case ERROR_ACCESS_DENIED:
            msg = std::wstring(tr(is_elevated
                ? StrId::EtwErrAccessDeniedElevated
                : StrId::EtwErrAccessDeniedNotElevated));
            break;
        case ERROR_INVALID_PARAMETER:
            msg = std::wstring(tr(StrId::EtwErrInvalidParam));
            break;
        case ERROR_ALREADY_EXISTS:
            msg = std::wstring(tr(StrId::EtwErrAlreadyExists));
            break;
        case ERROR_NO_SYSTEM_RESOURCES:
            msg = std::wstring(tr(StrId::EtwErrNoSystemResources));
            break;
        case ERROR_NOT_FOUND:
            msg = std::wstring(tr(StrId::EtwErrNotFound));
            break;
        default:
            msg = tr_fmt(StrId::EtwErrGenericFmt, {std::to_wstring(win32_err)});
            break;
    }

    if (!anticheat_driver_hint.empty()) {
        const std::wstring hint_w = utf8_to_wide_local(anticheat_driver_hint);
        if (!hint_w.empty()) {
            msg += tr_fmt(StrId::BannerDriverHintFmt, {hint_w});
        }
    }
    return msg;
}

} // namespace stuttometer::gui::i18n
