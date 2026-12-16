#include <algorithm>
#include <cstring>
#include <string_view>
#include "stuttometer/constants.hpp"
#include "stuttometer/etw_session.hpp"
#include "stuttometer/privilege_utils.hpp"

namespace stuttometer {

void EtwSessionManager::handle_audio_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    if (ctx.event_id == 11) { // AudioGlitch Event ID 11
        rec.category = static_cast<uint16_t>(EventCategory::AUDIO);
        rec.flags |= EventFlags::AUDIO_BUFFER_UNDERRUN;
        uint32_t glitch_count = 1;
        int32_t error_code = 0;
        if (p_event->UserDataLength >= sizeof(uint32_t) && p_event->UserData) {
            std::memcpy(&glitch_count, p_event->UserData, sizeof(uint32_t));
            glitch_count = std::clamp(glitch_count, 1U, 1'000'000U);
        }
        if (p_event->UserDataLength >= (sizeof(uint32_t) + sizeof(int32_t)) && p_event->UserData) {
            std::memcpy(&error_code, static_cast<const uint8_t*>(p_event->UserData) + sizeof(uint32_t), sizeof(int32_t));
        }
        rec.payload.audio.glitch_count = glitch_count;
        rec.payload.audio.error_code = error_code;
        rec.auxiliary_data = glitch_count;

        emit_event(rec, true, RingLane::USER);

        trigger_engine_.on_audio_glitch(ctx.pid, ctx.tid, glitch_count, ctx.timestamp, ctx.cpu);
    }
}

void EtwSessionManager::handle_dwm_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    rec.category = static_cast<uint16_t>(EventCategory::DWM_GLITCH);

    const double vblank_ms = (trigger_engine_.vblank_interval_ms() > 0.0) 
        ? trigger_engine_.vblank_interval_ms() 
        : DEFAULT_60HZ_VBLANK_MS;
    uint32_t glitch_type = 0;
    uint32_t missed_vblanks = 0;
    if (p_event->UserDataLength >= 8 && p_event->UserData) {
        const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
        std::memcpy(&glitch_type, raw + 0, sizeof(uint32_t));
        std::memcpy(&missed_vblanks, raw + 4, sizeof(uint32_t));
    }
    rec.auxiliary_data = glitch_type;
    const double raw_dur_ms = (missed_vblanks >= 1) ? (missed_vblanks * vblank_ms) : vblank_ms;
    const double dur_ms = std::clamp(
        raw_dur_ms,
        DWM_MIN_GLITCH_DURATION_US / 1000.0,
        static_cast<double>(KERNEL_SINGLE_EVENT_CAP_US) / 1000.0);
    rec.duration_us = static_cast<uint32_t>(dur_ms * 1000.0);

    bool is_dedup = false;
    const uint64_t dedup_window_qpc = ms_to_qpc_delta(DWM_DEDUP_WINDOW_MS, qpc_freq_);
    for (size_t i = 0; i < DWM_DEDUP_BUFFER_SIZE; ++i) {
        uint64_t recent_ts = recent_dwm_glitches_qpc_[i].load(std::memory_order_acquire);
        if (recent_ts > 0) {
            const uint64_t delta_qpc = (ctx.timestamp >= recent_ts) ? (ctx.timestamp - recent_ts) : (recent_ts - ctx.timestamp);
            if (delta_qpc < dedup_window_qpc) {
                is_dedup = true;
                break;
            }
        }
    }

    if (is_dedup) {
        rec.flags |= EventFlags::DWM_GLITCH_DEDUPLICATED;
    } else {
        uint32_t slot = (recent_dwm_glitch_idx_.fetch_add(1, std::memory_order_relaxed)) & (DWM_DEDUP_BUFFER_SIZE - 1);
        recent_dwm_glitches_qpc_[slot].store(ctx.timestamp, std::memory_order_release);
    }

    emit_event(rec, true, RingLane::USER);

    if (!is_dedup && missed_vblanks >= 1) {
        trigger_engine_.on_dwm_glitch(ctx.pid, ctx.tid, missed_vblanks, dur_ms, ctx.timestamp, ctx.cpu);
    }
}

void EtwSessionManager::handle_power_event(PEVENT_RECORD p_event, EtwEventRecord& rec, const EventContext& ctx) noexcept {
    if (ctx.event_id == 37) {
        rec.category = static_cast<uint16_t>(EventCategory::THERMAL_THROTTLE);
        uint32_t core_number = 0;
        uint32_t cap_duration_sec = 0;
        bool data_ok = false;
        if (p_event->UserDataLength >= 24 && p_event->UserData) {
            const auto* raw = static_cast<const uint8_t*>(p_event->UserData);
            std::memcpy(&core_number, raw + 4, sizeof(uint32_t));
            std::memcpy(&cap_duration_sec, raw + 8, sizeof(uint32_t));
            if (core_number <= 1024 && cap_duration_sec <= 86400) {
                rec.cpu_index = static_cast<uint8_t>(std::min(core_number, 255U));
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
    const size_t ptr_size = (p_event->EventHeader.Flags & EVENT_HEADER_FLAG_64_BIT_HEADER) ? 8 : 4;

    size_t path_byte_offset = SIZE_MAX;
    if (event_id == 6) {
        // StreamScanRequestTask Stop (v1): Id (4B), Path (UnicodeString)
        if (len >= 4 + sizeof(wchar_t)) path_byte_offset = 4;
    } else if (event_id == 31 || event_id == 33) {
        // UfsScanFileTask / UfsScanProcTask Stop (v2/v3): EngineId (Pointer), FilePath (UnicodeString)
        if (ver >= 2 && len >= ptr_size + sizeof(wchar_t)) path_byte_offset = ptr_size;
    } else if (event_id == 2) {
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
    rec.category = static_cast<uint16_t>(EventCategory::ANTIMALWARE_SCAN);

    uint64_t scan_key = 0;
    const auto& act = p_event->EventHeader.ActivityId;
    if (!IsEqualGUID(act, GUID_NULL)) {
        scan_key = activity_id_to_key(act);
    }
    if (scan_key == 0) {
        scan_key = (static_cast<uint64_t>(ctx.pid) << 32) | (ctx.tid != 0 ? ctx.tid : 1);
    }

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
