#include <algorithm>
#include <cmath>
#include <cstring>
#include <string_view>
#include "stuttometer/constants.hpp"
#include "stuttometer/etw_session.hpp"
#include "stuttometer/privilege_utils.hpp"

namespace stuttometer {

void EtwSessionManager::handle_audio_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    // Microsoft-Windows-Audio/GlitchDetection (Channel 20, Task 123, Level 5, Events 26-49).
    // Fail closed on schema invalidity or any unexpected task/event ID (e.g. Operational Event 11, Performance Event 118).
    const AudioGlitchSchema& schema = audio_glitch_schema_;
    const uint16_t task = p_event->EventHeader.EventDescriptor.Task;
    if (!schema.valid ||
        task != schema.task ||
        ctx.event_id < audio_layout::glitch_detection::EVENT_ID_MIN ||
        ctx.event_id > audio_layout::glitch_detection::EVENT_ID_MAX) {
        return;
    }

    rec.category = static_cast<uint16_t>(EventCategory::AUDIO);
    rec.auxiliary_data = ctx.event_id;

    const bool is_ks_render = audio_layout::glitch_detection::is_ks_render_glitch_event(ctx.event_id);
    const uint32_t active_target = trigger_engine_.active_target_pid();
    const bool is_target_client_render =
        audio_layout::glitch_detection::is_client_render_glitch_event(ctx.event_id) &&
        (active_target != 0) &&
        (ctx.pid == active_target);

    if (is_ks_render || is_target_client_render) {
        rec.flags |= EventFlags::AUDIO_BUFFER_UNDERRUN;
        rec.payload.audio.glitch_count = 1;
        emit_event(rec, true, RingLane::USER);
        trigger_engine_.on_audio_glitch(ctx.pid, ctx.tid, 1, ctx.timestamp, ctx.cpu);
        return;
    }

    // Event 41 (BASE End Glitch), capture/mic glitches, APO INF, and non-target client events:
    // preserve losslessly in NDJSON only without polluting FlightRecorder or firing DANGER triggers.
    emit_ndjson_only(rec);
}

void EtwSessionManager::handle_dwm_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    const DwmGlitchSchema& schema = dwm_glitch_schema_;
    const uint8_t ev_ver = p_event->EventHeader.EventDescriptor.Version;
    const uint16_t data_len = p_event->UserDataLength;

    auto latch_dwm_drift = [&]() noexcept {
        bool expected = false;
        if (dwm_layout_drift_latched_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            dwm_layout_drift_event_id_.store(ctx.event_id, std::memory_order_relaxed);
            dwm_layout_drift_version_.store(ev_ver, std::memory_order_relaxed);
            dwm_layout_drift_len_.store(data_len, std::memory_order_relaxed);
            dwm_layout_drift_pending_.store(true, std::memory_order_release);
        }
    };

    // Fail closed on any schema, version, header, pointer, or length mismatch (never synthesize a fake stall).
    if (!schema.valid ||
        (p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0 ||
        p_event->UserData == nullptr ||
        ev_ver != schema.expected_version ||
        data_len < schema.min_payload_len ||
        static_cast<size_t>(schema.offset_induced) + sizeof(uint32_t) > data_len ||
        static_cast<size_t>(schema.offset_tglitch) + sizeof(uint64_t) > data_len ||
        static_cast<size_t>(schema.offset_qpc_frequency) + sizeof(uint64_t) > data_len ||
        static_cast<size_t>(schema.offset_qpc_period) + sizeof(uint64_t) > data_len) {
        latch_dwm_drift();
        return;
    }

    const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
    uint32_t induced = 0;
    uint64_t t_glitch_qpc = 0;
    uint64_t ev_qpc_freq = 0;
    uint64_t ev_qpc_period = 0;
    std::memcpy(&induced, raw + schema.offset_induced, sizeof(uint32_t));
    std::memcpy(&t_glitch_qpc, raw + schema.offset_tglitch, sizeof(uint64_t));
    std::memcpy(&ev_qpc_freq, raw + schema.offset_qpc_frequency, sizeof(uint64_t));
    std::memcpy(&ev_qpc_period, raw + schema.offset_qpc_period, sizeof(uint64_t));

    constexpr uint64_t MIN_PLAUSIBLE_QPC_FREQ = 100'000ULL;        // 100 kHz
    constexpr uint64_t MAX_PLAUSIBLE_QPC_FREQ = 10'000'000'000ULL; // 10 GHz
    if (ev_qpc_freq != 0 &&
        (ev_qpc_freq < MIN_PLAUSIBLE_QPC_FREQ || ev_qpc_freq > MAX_PLAUSIBLE_QPC_FREQ)) {
        latch_dwm_drift();
        return;
    }
    const uint64_t freq = (ev_qpc_freq > 0) ? ev_qpc_freq : qpc_freq_;
    if (freq == 0) {
        latch_dwm_drift();
        return;
    }

    double vblank_ms = (trigger_engine_.vblank_interval_ms() > 0.0)
        ? trigger_engine_.vblank_interval_ms()
        : DEFAULT_60HZ_VBLANK_MS;
    if (ev_qpc_period > 0) {
        const double ev_vb_ms = (static_cast<double>(ev_qpc_period) * 1000.0) / static_cast<double>(freq);
        if (std::isfinite(ev_vb_ms) && ev_vb_ms >= 0.5 && ev_vb_ms <= 100.0) {
            vblank_ms = ev_vb_ms;
        }
    }

    const double dur_ms = (static_cast<double>(t_glitch_qpc) * 1000.0) / static_cast<double>(freq);
    if (!std::isfinite(dur_ms) || dur_ms < 0.0 || dur_ms > dwm_layout::schedule_glitch::MAX_PLAUSIBLE_GLITCH_MS) {
        latch_dwm_drift();
        return;
    }

    const uint32_t missed_vblanks = (vblank_ms > 0.0 && dur_ms > 0.0)
        ? static_cast<uint32_t>(std::floor((dur_ms / vblank_ms) + 0.05))
        : 0U;
    const uint32_t vblank_us = static_cast<uint32_t>(std::clamp(vblank_ms * 1000.0, 0.0, 1'000'000.0));
    const double clamped_dur_ms = std::min(dur_ms, static_cast<double>(KERNEL_SINGLE_EVENT_CAP_US) / 1000.0);

    rec.category = static_cast<uint16_t>(EventCategory::DWM_GLITCH);
    rec.duration_us = static_cast<uint32_t>(clamped_dur_ms * 1000.0);
    rec.auxiliary_data = missed_vblanks;
    rec.payload.dwm.missed_vblanks = missed_vblanks;
    rec.payload.dwm.vblank_us = vblank_us;

    // Q1=B: Induced glitches are diagnostic-only (NDJSON), never FlightRecorder or TriggerEngine.
    if (induced != 0) {
        emit_ndjson_only(rec);
        return;
    }

    // Sub-minimum / zero-vblank glitches must not pollute the dedup ring or fire triggers.
    if (missed_vblanks == 0 || rec.duration_us < DWM_MIN_GLITCH_DURATION_US) {
        emit_ndjson_only(rec);
        return;
    }

    // Q3=A: Single-consumer peak-retaining 50 ms deduplication (user_consumer_thread_ only).
    // Full-ring scan avoids early-break escalation against a smaller slot when out-of-order events arrive.
    const uint64_t dedup_window_qpc = ms_to_qpc_delta(DWM_DEDUP_WINDOW_MS, qpc_freq_);
    size_t best_idx = DWM_DEDUP_BUFFER_SIZE;
    uint32_t max_in_window_dur = 0;
    for (size_t i = 0; i < DWM_DEDUP_BUFFER_SIZE; ++i) {
        const DwmDedupEntry& entry = recent_dwm_glitches_[i];
        if (entry.timestamp_qpc > 0) {
            const uint64_t delta_qpc = (ctx.timestamp >= entry.timestamp_qpc)
                ? (ctx.timestamp - entry.timestamp_qpc)
                : (entry.timestamp_qpc - ctx.timestamp);
            if (delta_qpc < dedup_window_qpc) {
                if (best_idx == DWM_DEDUP_BUFFER_SIZE || entry.duration_us >= max_in_window_dur) {
                    max_in_window_dur = entry.duration_us;
                    best_idx = i;
                }
            }
        }
    }
    bool is_dedup = false;
    bool escalated = false;
    if (best_idx != DWM_DEDUP_BUFFER_SIZE) {
        if (rec.duration_us <= max_in_window_dur) {
            is_dedup = true;
        } else {
            recent_dwm_glitches_[best_idx] = { ctx.timestamp, rec.duration_us };
            escalated = true;
        }
    }

    // Q4=A: Deduplicated events go to NDJSON only, never FlightRecorder.
    if (is_dedup) {
        rec.flags |= EventFlags::DWM_GLITCH_DEDUPLICATED;
        emit_ndjson_only(rec);
        return;
    }

    if (!escalated) {
        const uint32_t slot = (recent_dwm_glitch_idx_++) & (DWM_DEDUP_BUFFER_SIZE - 1);
        recent_dwm_glitches_[slot] = { ctx.timestamp, rec.duration_us };
    }

    emit_event(rec, true, RingLane::USER);
    trigger_engine_.on_dwm_glitch(ctx.pid, ctx.tid, missed_vblanks, clamped_dur_ms, ctx.timestamp, ctx.cpu, vblank_ms);
}

void EtwSessionManager::handle_power_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    // Verified LongCapInfo37Args (Microsoft-Windows-Kernel-Processor-Power Task 7, Id 37, Op 0, Ver 0/1):
    //   @0 Group (UINT16), @2 Number (UINT8), @3 CapDurationInSeconds (UINT32),
    //   @7 PpcChanges (UINT32), @11 TpcChanges (UINT32), @15 PccChanges (UINT32) — 19 bytes total.
    const auto& desc = p_event->EventHeader.EventDescriptor;
    if (ctx.event_id == 37 && desc.Task == 7 && desc.Opcode == 0 && desc.Version <= 1) {
        rec.category = static_cast<uint16_t>(EventCategory::THERMAL_THROTTLE);
        bool data_ok = false;
        if (p_event->UserDataLength >= 19 && p_event->UserData) {
            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            uint16_t group = 0;
            uint8_t proc_number = 0;
            uint32_t cap_duration_sec = 0;
            std::memcpy(&group, raw + 0, sizeof(uint16_t));
            std::memcpy(&proc_number, raw + 2, sizeof(uint8_t));
            std::memcpy(&cap_duration_sec, raw + 3, sizeof(uint32_t));
            if (cap_duration_sec > 0 && cap_duration_sec <= 86400) {
                const uint32_t flat_core = (static_cast<uint32_t>(group) * 64U) + proc_number;
                rec.cpu_index = static_cast<uint8_t>(std::min(flat_core, 255U));
                rec.auxiliary_data = cap_duration_sec;
                rec.duration_us = 0;
                data_ok = true;
            }
        }
        emit_event(rec, data_ok, RingLane::USER);
        return;
    }
}

namespace {

// Computes a recognizable root prefix length for tail-truncating long paths while preserving redaction prefixes.
size_t find_root_prefix_len(const wchar_t* ws, size_t wlen) noexcept {
    // DOS drive prefix: "X:\"
    if (wlen >= 3 && ((ws[0] >= L'A' && ws[0] <= L'Z') || (ws[0] >= L'a' && ws[0] <= L'z')) &&
        ws[1] == L':' && ws[2] == L'\\') {
        return 3;
    }
    // NT device prefix: "\Device\<vol>\"
    constexpr const wchar_t kDev[] = L"\\Device\\";
    constexpr size_t kDevLen = 8;
    if (wlen > kDevLen && std::memcmp(ws, kDev, kDevLen * sizeof(wchar_t)) == 0) {
        for (size_t i = kDevLen; i < wlen && i < 64; ++i) {
            if (ws[i] == L'\\') return i + 1;
        }
        return kDevLen;
    }
    // UNC prefix: "\\server\share\"
    if (wlen >= 5 && ws[0] == L'\\' && ws[1] == L'\\') {
        int slashes = 0;
        for (size_t i = 2; i < wlen && i < 128; ++i) {
            if (ws[i] == L'\\') {
                ++slashes;
                if (slashes == 2) return i + 1;
            }
        }
        return 2;
    }
    return 0;
}

// Defensive, zero-alloc extraction of the scanned resource/file path from confirmed Microsoft-Antimalware-Engine Stop events.
bool extract_antimalware_stop_path(PEVENT_RECORD p_event, uint16_t event_id, wchar_t (&out_path)[260]) noexcept {
    if (!p_event || !p_event->UserData || p_event->UserDataLength == 0) return false;
    const uint8_t* data = static_cast<const uint8_t*>(p_event->UserData);
    const size_t len = p_event->UserDataLength;
    const uint8_t ver = p_event->EventHeader.EventDescriptor.Version;
    const uint16_t task = p_event->EventHeader.EventDescriptor.Task;
    const bool is_32bit = (p_event->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0;
    const size_t ptr_size = is_32bit ? 4U : 8U;

    size_t path_byte_offset = SIZE_MAX;
    if (event_id == 6 && task == 4 && ver == 1) {
        // StreamScanRequestTask Stop (v1): Id (4B), Path (UnicodeString)
        if (len >= 4 + sizeof(wchar_t)) path_byte_offset = 4;
    } else if ((event_id == 31 && task == 17) || (event_id == 33 && task == 18)) {
        // UfsScanFileTask / UfsScanProcTask Stop (v2/v3; v1 is GenericMessageTask Op=33)
        if (ver >= 2 && ver <= 3 && len >= ptr_size + sizeof(wchar_t)) path_byte_offset = ptr_size;
    } else if (event_id == 2 && task == 1 && ver >= 1 && ver <= 3) {
        // ScanRequestTask Stop (v1/v2/v3):
        // [EngineId (ptr, v2+)], Id (1B), Type (AnsiString), Flags/Source/Count (12B), FirstResourceType (UnicodeString), FirstResourcePath (UnicodeString)
        size_t off = (ver >= 2) ? ptr_size : 0;
        if (off + 1 > len) return false;
        off += 1; // Id
        while (off < len && data[off] != 0) ++off;
        if (off >= len) return false;
        ++off; // null terminator of Type
        if (off + 12 > len) return false;
        off += 12; // Flags + Scan Source + Resource Count
        bool found_res_type = false;
        while (off + sizeof(wchar_t) <= len) {
            wchar_t wc = 0;
            std::memcpy(&wc, data + off, sizeof(wchar_t));
            off += sizeof(wchar_t);
            if (wc == L'\0') { found_res_type = true; break; }
        }
        if (!found_res_type) return false;
        path_byte_offset = off;
    }

    if (path_byte_offset == SIZE_MAX || path_byte_offset + sizeof(wchar_t) > len) return false;

    const size_t max_wchars = (len - path_byte_offset) / sizeof(wchar_t);
    constexpr size_t kMaxScanWchars = 4096;
    const size_t scan_limit = (max_wchars < kMaxScanWchars) ? max_wchars : kMaxScanWchars;

    size_t wlen = 0;
    bool null_terminated = false;
    bool valid_chars = true;
    while (wlen < scan_limit) {
        wchar_t wc = 0;
        std::memcpy(&wc, data + path_byte_offset + wlen * sizeof(wchar_t), sizeof(wchar_t));
        if (wc == L'\0') { null_terminated = true; break; }
        if ((wc < 0x20 && wc != L'\t') || wc == 0x7F) { valid_chars = false; break; }
        ++wlen;
    }
    if (!null_terminated || !valid_chars || wlen == 0) return false;

    const uint8_t* path_bytes = data + path_byte_offset;
    if (wlen <= 259) {
        std::memcpy(out_path, path_bytes, wlen * sizeof(wchar_t));
        out_path[wlen] = L'\0';
        return true;
    }

    // Tail-preserving truncation with root prefix + U+2026 ellipsis sentinel
    wchar_t prefix_probe[128]{};
    const size_t probe_len = (wlen < 128) ? wlen : 128;
    std::memcpy(prefix_probe, path_bytes, probe_len * sizeof(wchar_t));
    size_t root_len = find_root_prefix_len(prefix_probe, probe_len);
    if (root_len > 64) root_len = 0;

    size_t out_pos = 0;
    if (root_len > 0) {
        std::memcpy(out_path, prefix_probe, root_len * sizeof(wchar_t));
        out_pos = root_len;
    }
    out_path[out_pos++] = L'\u2026';
    out_path[out_pos++] = L'\\';
    const size_t tail_len = 259 - out_pos;
    std::memcpy(out_path + out_pos, path_bytes + (wlen - tail_len) * sizeof(wchar_t), tail_len * sizeof(wchar_t));
    out_path[259] = L'\0';
    return true;
}

} // namespace

void EtwSessionManager::handle_antimalware_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    const auto& desc = p_event->EventHeader.EventDescriptor;
    const uint16_t task = desc.Task;
    // Filter to confirmed Defender scan tasks (1=ScanRequest, 4=StreamScanRequest, 17=UfsScanFile, 18=UfsScanProc).
    const bool is_scan_task = (task == 1 || task == 4 || task == 17 || task == 18);
    if (!is_scan_task) {
        return;
    }

    rec.category = static_cast<uint16_t>(EventCategory::ANTIMALWARE_SCAN);

    uint64_t base_key = 0;
    const auto& act = p_event->EventHeader.ActivityId;
    if (!IsEqualGUID(act, GUID_NULL)) {
        base_key = activity_id_to_key(act);
    }
    if (base_key == 0) {
        base_key = (static_cast<uint64_t>(ctx.pid) << 32) | (ctx.tid != 0 ? ctx.tid : 1);
    }
    // Mix task (shared by Start/Stop) to isolate nested scan tasks sharing an ActivityId or thread,
    // but NEVER event_id (Start/Stop use different IDs: 1/2, 5/6, 30/31, 32/33).
    uint64_t scan_key = base_key ^ (static_cast<uint64_t>(task) * 0x9E3779B97F4A7C15ULL);
    if (scan_key == 0) scan_key = base_key;

    if (ctx.opcode == 1) { // win:Start
        in_flight_scans_.insert(scan_key, { ctx.timestamp, ctx.pid, ctx.tid });
        emit_ndjson_only(rec);
        return;
    }
    if (ctx.opcode == 2) { // win:Stop
        AntimalwareScanInFlight scan_data{};
        const bool found = in_flight_scans_.find_and_erase(scan_key, scan_data);
        if (found) {
            rec.duration_us = clamped_qpc_delta_us(
                ctx.timestamp, scan_data.start_qpc, qpc_freq_, KERNEL_SINGLE_EVENT_CAP_US);
        }
        const bool data_ok = found && (rec.duration_us > 0);
        if (data_ok) {
            AntimalwarePathEntry entry{};
            if (extract_antimalware_stop_path(p_event, ctx.event_id, entry.path)) {
                const uint64_t path_token = hash_antimalware_scan_key(scan_key);
                entry.scan_key = path_token;
                entry.timestamp_qpc = ctx.timestamp;
                if (antimalware_paths_.insert(path_token, entry)) {
                    rec.payload.payload_u64 = path_token;
                }
            }
        }
        emit_event(rec, data_ok, RingLane::USER);
        return;
    }

    emit_ndjson_only(rec);
}

// Microsoft-Windows-Kernel-Process ProcessStart (Event ID 1) payload layouts
// Verified via TdhGetManifestEventInformation against live manifest on Windows 11 Build 26300
// (v0..v4 present; v5+ not defined):
// - v0: ProcessID(4)@0, CreateTime(8)@4, ParentProcessID(4)@12, SessionID(4)@16,
//       ImageName(UnicodeString)@20
// - v1/v2: + Flags(4)@20 -> ImageName(UnicodeString)@24
// - v3/v4: ProcessID(4)@0, ProcessSequenceNumber(8)@4, CreateTime(8)@12, ParentProcessID(4)@20,
//          ParentProcessSequenceNumber(8)@24, SessionID(4)@32, Flags(4)@36,
//          ProcessTokenElevationType(4)@40, ProcessTokenIsElevated(4)@44,
//          MandatoryLabel(SID: Revision@48, SubAuthorityCount@49, 8 + 4*SubAuthorityCount B)@48,
//          ImageName(UnicodeString)@(48 + 8 + 4 * SubAuthorityCount)
// WARNING: Validated against Windows 10/11 (through Build 26300) manifests. Subject to Windows
// kernel manifest shifts; layout drift is latched and reported via drain_hotpath_warnings().
void EtwSessionManager::handle_process_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    rec.category = static_cast<uint16_t>(EventCategory::PROCESS);

    if (ctx.event_id == 1 && p_event->UserDataLength >= 4 && p_event->UserData) {
        uint32_t target_pid = 0;
        std::memcpy(&target_pid, p_event->UserData, sizeof(uint32_t));
        if (target_pid != 0) {
            rec.pid = target_pid;

            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            const size_t data_len = p_event->UserDataLength;
            const uint8_t ver = p_event->EventHeader.EventDescriptor.Version;

            size_t image_name_offset = SIZE_MAX;
            bool layout_drift = false;
            if (ver == 0) {
                if (data_len >= 20 + sizeof(wchar_t)) {
                    image_name_offset = 20;
                }
            } else if (ver == 1 || ver == 2) {
                if (data_len >= 24 + sizeof(wchar_t)) {
                    image_name_offset = 24;
                }
            } else {
                // v3/v4+ (MandatoryLabel SID starts at offset 48; minimum SID header is 8 bytes -> 56)
                if (data_len >= 56) {
                    const uint8_t revision = raw[48];
                    const uint8_t sub_auth_count = raw[49];
                    if (revision == 1 && sub_auth_count <= 15) {
                        const size_t off = 48 + 8 + static_cast<size_t>(sub_auth_count) * 4;
                        if (off + sizeof(wchar_t) <= data_len) {
                            image_name_offset = off;
                        } else {
                            layout_drift = true;
                        }
                    } else {
                        layout_drift = true;
                    }
                }
            }

            if (image_name_offset != SIZE_MAX) {
                // Alignment-safe, zero-alloc UTF-16 scan (up to 4096 wchars) so long
                // \Device\HarddiskVolumeX\... paths resolve dwm.exe and target auto-attach reliably.
                const size_t max_wchars = (data_len - image_name_offset) / sizeof(wchar_t);
                constexpr size_t kMaxScanWchars = 4096;
                const size_t scan_limit = (max_wchars < kMaxScanWchars) ? max_wchars : kMaxScanWchars;

                size_t wlen = 0;
                size_t basename_start = 0;
                bool null_terminated = false;
                bool valid_chars = true;
                while (wlen < scan_limit) {
                    wchar_t wc = 0;
                    std::memcpy(&wc, raw + image_name_offset + wlen * sizeof(wchar_t), sizeof(wchar_t));
                    if (wc == L'\0') {
                        null_terminated = true;
                        break;
                    }
                    if ((wc < 0x20 && wc != L'\t') || wc == 0x7F) {
                        valid_chars = false;
                        break;
                    }
                    if (wc == L'\\' || wc == L'/') {
                        basename_start = wlen + 1;
                    }
                    ++wlen;
                }

                const size_t basename_len = (null_terminated && valid_chars && wlen >= basename_start)
                    ? (wlen - basename_start) : 0;

                if (!null_terminated || !valid_chars || basename_len == 0) {
                    layout_drift = true;
                } else if (basename_len < MAX_PATH) {
                    wchar_t exe_buf[MAX_PATH]{};
                    std::memcpy(
                        exe_buf,
                        raw + image_name_offset + basename_start * sizeof(wchar_t),
                        basename_len * sizeof(wchar_t)
                    );
                    exe_buf[basename_len] = L'\0';
                    const std::wstring_view exe_name_w(exe_buf, basename_len);

                    // Zero-Win32 case-insensitive UTF-16 check for L"dwm.exe" (7 chars)
                    if (exe_name_w.size() == 7) {
                        constexpr wchar_t kDwmLower[7] = { L'd', L'w', L'm', L'.', L'e', L'x', L'e' };
                        bool is_dwm = true;
                        for (size_t i = 0; i < 7; ++i) {
                            wchar_t c = exe_name_w[i];
                            if (c >= L'A' && c <= L'Z') {
                                c = static_cast<wchar_t>(c + (L'a' - L'A'));
                            }
                            if (c != kDwmLower[i]) {
                                is_dwm = false;
                                break;
                            }
                        }
                        if (is_dwm) {
                            cached_dwm_pid_.store(target_pid, std::memory_order_relaxed);
                        }
                    }

                    // Gate WideCharToMultiByte + process-launch matching strictly on waiting state.
                    if (trigger_engine_.is_target_waiting()) {
                        char utf8_buf[4 * MAX_PATH + 1];
                        int utf8_len = WideCharToMultiByte(
                            CP_UTF8, 0,
                            exe_name_w.data(), static_cast<int>(exe_name_w.size()),
                            utf8_buf, static_cast<int>(sizeof(utf8_buf) - 1),
                            nullptr, nullptr
                        );
                        if (utf8_len > 0 && utf8_len < static_cast<int>(sizeof(utf8_buf))) {
                            utf8_buf[utf8_len] = '\0';
                            const std::string_view exe_name_utf8(utf8_buf, static_cast<size_t>(utf8_len));
                            trigger_engine_.on_process_launched(target_pid, exe_name_utf8);
                        }
                    }
                }
                // Explicit overflow policy: if basename_len >= MAX_PATH, skip matching
                // (never match a truncated filename against dwm.exe or target process name).
            }

            if (layout_drift) {
                if (!process_start_layout_drift_latched_.exchange(true, std::memory_order_relaxed)) {
                    process_start_layout_drift_version_.store(ver, std::memory_order_relaxed);
                    process_start_layout_drift_len_.store(p_event->UserDataLength, std::memory_order_relaxed);
                    process_start_layout_drift_pending_.store(true, std::memory_order_release);
                }
            }
        }
    } else if (ctx.event_id == 2 && p_event->UserDataLength >= 4 && p_event->UserData) {
        uint32_t target_pid = 0;
        std::memcpy(&target_pid, p_event->UserData, sizeof(uint32_t));
        if (target_pid != 0) {
            rec.pid = target_pid;
            trigger_engine_.on_process_terminated(target_pid);
        }
    }

    emit_ndjson_only(rec);
}

} // namespace stuttometer
