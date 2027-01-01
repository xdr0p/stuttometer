#include "stuttometer/session_benchmark.hpp"
#include "stuttometer/fixed_table.hpp"
#include "stuttometer/internal/redaction_utils.hpp"
#include <nlohmann/json.hpp>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <locale>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace stuttometer {

namespace {

// Signed N-bit modular difference (a - b) using shift-only arithmetic (avoids shift-by-32 UB).
//   > 0  => a is strictly newer than b (handles wraparound e.g. 0xFFFFFF -> 0x000000)
//   == 0 => same epoch
//   < 0  => a is strictly older (stale) than b
template <unsigned Bits>
[[nodiscard]] constexpr int32_t modular_epoch_diff(uint64_t a, uint64_t b) noexcept {
    static_assert(Bits >= 2 && Bits <= 32, "Bits must be in [2, 32]");
    constexpr uint32_t shift = 32U - Bits;
    return static_cast<int32_t>(static_cast<uint32_t>(a - b) << shift);
}

[[nodiscard]] inline double periodic_tolerance(double period_sec) noexcept {
    return std::clamp(
        period_sec * bench_tuning::PERIODIC_REL_TOLERANCE,
        bench_tuning::PERIODIC_ABS_TOLERANCE_FLOOR_S,
        bench_tuning::PERIODIC_ABS_TOLERANCE_CAP_S);
}

[[nodiscard]] double log_binom_pmf(size_t n, size_t k, double p) noexcept {
    constexpr double kNegInf = -std::numeric_limits<double>::infinity();
    if (k > n) return kNegInf;
    if (p <= 0.0) return (k == 0) ? 0.0 : kNegInf;
    if (p >= 1.0) return (k == n) ? 0.0 : kNegInf;
    const double dn = static_cast<double>(n);
    const double dk = static_cast<double>(k);
    return std::lgamma(dn + 1.0) - std::lgamma(dk + 1.0) - std::lgamma(dn - dk + 1.0)
         + dk * std::log(p) + (dn - dk) * std::log(1.0 - p);
}

[[nodiscard]] double binom_upper_tail(size_t n, size_t k_min, double p) noexcept {
    if (k_min == 0) return 1.0;
    if (k_min > n || p <= 0.0) return 0.0;
    if (p >= 1.0) return 1.0;

    double lp = log_binom_pmf(n, k_min, p);
    if (!std::isfinite(lp)) return 0.0;

    const double log_odds = std::log(p) - std::log(1.0 - p);
    const double mode = static_cast<double>(n) * p;
    double max_log = lp;
    double sum_exp = 1.0;
    for (size_t k = k_min; k < n; ++k) {
        lp += std::log(static_cast<double>(n - k)) - std::log(static_cast<double>(k + 1)) + log_odds;
        if (lp > max_log) {
            sum_exp = sum_exp * std::exp(max_log - lp) + 1.0;
            max_log = lp;
        } else {
            const double diff = lp - max_log;
            if (diff < -45.0) {
                if (static_cast<double>(k + 1) > mode) {
                    break; // Strictly past unimodal peak; remaining tail < 1e-19 of peak
                }
            } else {
                sum_exp += std::exp(diff);
            }
        }
    }
    return std::clamp(std::exp(max_log) * sum_exp, 0.0, 1.0);
}

struct MatchedCycle {
    int64_t k{0};
    double t{0.0};
    double abs_res{0.0};
};

// Monotonic O(N) 1-to-1 cycle matcher into a reused buffer.
// Keeps the closest event within tol for each integer cycle index k.
void match_cycles_1to1(
    const std::vector<double>& times,
    double anchor,
    double period,
    double tol,
    std::vector<MatchedCycle>& out) {
    out.clear();
    if (period <= 0.0 || !std::isfinite(period)) return;

    for (double t : times) {
        const double raw_k = (t - anchor) / period;
        if (!std::isfinite(raw_k) || std::abs(raw_k) > 1e12) continue;
        const int64_t k = static_cast<int64_t>(std::llround(raw_k));
        const double expected = anchor + static_cast<double>(k) * period;
        const double res = std::abs(t - expected);
        if (res > tol) continue;

        if (!out.empty() && out.back().k == k) {
            if (res < out.back().abs_res) {
                out.back().t = t;
                out.back().abs_res = res;
            }
        } else {
            out.push_back({k, t, res});
        }
    }
}

[[nodiscard]] uint32_t count_adjacent_pairs(const std::vector<MatchedCycle>& matched) noexcept {
    uint32_t adj = 0;
    for (size_t i = 1; i < matched.size(); ++i) {
        if (matched[i].k - matched[i - 1].k == 1) {
            ++adj;
        }
    }
    return adj;
}

struct RawDelta {
    double delta_sec{0.0};
    size_t anchor_idx{0};
};

struct CandidateWindow {
    size_t lo{0};
    size_t hi{0};
    size_t count{0};
    double median_delta{0.0};
};

[[nodiscard]] PeriodicTrend detect_periodic_trend(
    std::vector<uint64_t>& timestamps_qpc,
    uint64_t qpc_freq) {
    PeriodicTrend result{};
    const size_t raw_n = timestamps_qpc.size();
    result.total_count = static_cast<uint32_t>(raw_n);

    if (qpc_freq == 0 || raw_n < bench_tuning::PERIODIC_MIN_EVENTS) {
        return result;
    }

    std::sort(timestamps_qpc.begin(), timestamps_qpc.end());
    const uint64_t base_qpc = timestamps_qpc.front();

    std::vector<double> times;
    times.reserve(raw_n);
    for (uint64_t qpc : timestamps_qpc) {
        const double t_sec = qpc_delta_to_ms(qpc - base_qpc, qpc_freq) / 1000.0;
        if (std::isfinite(t_sec) && t_sec >= 0.0) {
            times.push_back(t_sec);
        }
    }

    const size_t n = times.size();
    result.total_count = static_cast<uint32_t>(n);
    if (n < bench_tuning::PERIODIC_MIN_EVENTS) {
        return result;
    }

    // 1. Neighbor pairwise deltas
    const size_t hop = (n <= bench_tuning::PERIODIC_ALL_PAIRS_LIMIT)
        ? n
        : bench_tuning::PERIODIC_MAX_PAIR_HOP;
    std::vector<RawDelta> raw_deltas;
    raw_deltas.reserve(std::min<size_t>(n * hop, n * (n - 1) / 2));

    for (size_t i = 0; i < n; ++i) {
        const size_t j_end = std::min(n, i + hop + 1);
        for (size_t j = i + 1; j < j_end; ++j) {
            const double d = times[j] - times[i];
            if (d >= bench_tuning::PERIODIC_MIN_PERIOD_SEC &&
                d <= bench_tuning::PERIODIC_MAX_PERIOD_SEC &&
                std::isfinite(d)) {
                raw_deltas.push_back({d, i});
            }
        }
    }

    const size_t d_count = raw_deltas.size();
    if (d_count < 2) {
        return result;
    }

    std::sort(raw_deltas.begin(), raw_deltas.end(), [](const RawDelta& a, const RawDelta& b) {
        return a.delta_sec < b.delta_sec;
    });

    // 2. O(D) two-pointer sliding-window mode discovery
    std::vector<CandidateWindow> windows;
    windows.reserve(d_count);
    size_t hi = 0;
    for (size_t lo = 0; lo < d_count; ++lo) {
        if (hi < lo) hi = lo;
        const double window_hi = raw_deltas[lo].delta_sec + 2.0 * periodic_tolerance(raw_deltas[lo].delta_sec);
        while (hi < d_count && raw_deltas[hi].delta_sec <= window_hi) {
            ++hi;
        }
        const size_t cnt = hi - lo;
        if (cnt >= 2) {
            const size_t mid = lo + cnt / 2;
            const double med = (cnt % 2 == 1)
                ? raw_deltas[mid].delta_sec
                : 0.5 * (raw_deltas[mid - 1].delta_sec + raw_deltas[mid].delta_sec);
            windows.push_back({lo, hi, cnt, med});
        }
    }

    if (windows.empty()) {
        return result;
    }

    std::sort(windows.begin(), windows.end(), [](const CandidateWindow& a, const CandidateWindow& b) {
        if (a.count != b.count) return a.count > b.count;
        return a.median_delta < b.median_delta;
    });

    // 3. Greedily pick up to PERIODIC_MAX_CLUSTERS non-overlapping candidate periods
    std::vector<CandidateWindow> selected_clusters;
    selected_clusters.reserve(bench_tuning::PERIODIC_MAX_CLUSTERS);
    for (const auto& w : windows) {
        bool overlaps = false;
        for (const auto& prev : selected_clusters) {
            const double sep = std::abs(w.median_delta - prev.median_delta);
            if (sep <= periodic_tolerance(prev.median_delta)) {
                overlaps = true;
                break;
            }
        }
        if (!overlaps) {
            selected_clusters.push_back(w);
            if (selected_clusters.size() >= bench_tuning::PERIODIC_MAX_CLUSTERS) {
                break;
            }
        }
    }

    // Reused scratch buffers across all evaluations
    std::vector<MatchedCycle> pass1;
    std::vector<MatchedCycle> pass2;
    std::vector<MatchedCycle> sub_match;
    std::vector<double> sorted_res;
    std::vector<size_t> anchors;
    pass1.reserve(n);
    pass2.reserve(n);
    sub_match.reserve(n);
    sorted_res.reserve(n);
    anchors.reserve(bench_tuning::PERIODIC_MAX_ANCHORS);

    double best_score = -1.0;
    PeriodicTrend best_trend{};
    best_trend.total_count = static_cast<uint32_t>(n);

    // 4. Evaluate each (cluster, anchor) pair
    for (const auto& cluster : selected_clusters) {
        const double t_cand = cluster.median_delta;

        // Center-outward anchor selection radiating from cluster median index
        anchors.clear();
        const size_t mid = cluster.lo + cluster.count / 2;
        auto try_add_anchor = [&](size_t idx) {
            if (anchors.size() >= bench_tuning::PERIODIC_MAX_ANCHORS) return;
            const size_t a = raw_deltas[idx].anchor_idx;
            if (std::find(anchors.begin(), anchors.end(), a) == anchors.end()) {
                anchors.push_back(a);
            }
        };
        try_add_anchor(mid);
        for (size_t off = 1; anchors.size() < bench_tuning::PERIODIC_MAX_ANCHORS; ++off) {
            const bool left_ok = (mid >= cluster.lo + off);
            const bool right_ok = (mid + off < cluster.hi);
            if (!left_ok && !right_ok) break;
            if (left_ok)  try_add_anchor(mid - off);
            if (right_ok) try_add_anchor(mid + off);
        }

        for (size_t anchor_idx : anchors) {
            double cur_phi = times[anchor_idx];
            double cur_t   = t_cand;

            for (uint32_t descent = 0; descent <= bench_tuning::PERIODIC_MAX_HARMONIC_DESCENT; ++descent) {
                if (!std::isfinite(cur_t) ||
                    cur_t < bench_tuning::PERIODIC_MIN_PERIOD_SEC ||
                    cur_t > bench_tuning::PERIODIC_MAX_PERIOD_SEC) {
                    break;
                }

                // 1. Two iterations of 1-to-1 match -> OLS linear regression refinement
                bool refined_ok = true;
                for (int iter = 0; iter < 2; ++iter) {
                    match_cycles_1to1(times, cur_phi, cur_t, periodic_tolerance(cur_t), pass1);
                    if (pass1.size() < bench_tuning::PERIODIC_MIN_MATCHES) {
                        refined_ok = false;
                        break;
                    }
                    double sum_k = 0.0;
                    double sum_t = 0.0;
                    for (const auto& mc : pass1) {
                        sum_k += static_cast<double>(mc.k);
                        sum_t += mc.t;
                    }
                    const double inv_m = 1.0 / static_cast<double>(pass1.size());
                    const double mean_k = sum_k * inv_m;
                    const double mean_t = sum_t * inv_m;

                    double num = 0.0;
                    double den = 0.0;
                    for (const auto& mc : pass1) {
                        const double dk = static_cast<double>(mc.k) - mean_k;
                        num += dk * (mc.t - mean_t);
                        den += dk * dk;
                    }
                    if (den <= 0.0) {
                        refined_ok = false;
                        break;
                    }
                    const double next_t = num / den;
                    if (!std::isfinite(next_t) ||
                        next_t < bench_tuning::PERIODIC_MIN_PERIOD_SEC ||
                        next_t > bench_tuning::PERIODIC_MAX_PERIOD_SEC) {
                        refined_ok = false;
                        break;
                    }
                    cur_t = next_t;
                    cur_phi = mean_t - cur_t * mean_k;
                }
                if (!refined_ok) {
                    break;
                }

                // 2. Final match on refined grid
                const double tol_ref = periodic_tolerance(cur_t);
                match_cycles_1to1(times, cur_phi, cur_t, tol_ref, pass2);
                const size_t m = pass2.size();
                if (m < bench_tuning::PERIODIC_MIN_MATCHES) {
                    break;
                }

                const int64_t span = pass2.back().k - pass2.front().k + 1;
                if (span <= 0) {
                    break;
                }
                const double occ = static_cast<double>(m) / static_cast<double>(span);

                // 3. Sub-period harmonic alias check BEFORE frac_ok so high-order harmonics
                //    (e.g., 120s = 8x15s) can descend directly to their fundamental period.
                bool is_harmonic_alias = false;
                double best_t_sub = 0.0;
                size_t best_m_sub = 0;
                for (int div = 2; div <= 4; ++div) {
                    const double t_sub = cur_t / static_cast<double>(div);
                    if (t_sub < 0.5) continue;
                    const double tol_sub = std::min(tol_ref, std::max(0.15, t_sub * bench_tuning::PERIODIC_REL_TOLERANCE));
                    match_cycles_1to1(times, cur_phi, t_sub, tol_sub, sub_match);
                    const size_t m_sub = sub_match.size();
                    if (m_sub >= m + std::max<size_t>(2, m / 2)) {
                        const int64_t sub_span = sub_match.back().k - sub_match.front().k + 1;
                        if (sub_span > 0) {
                            const double occ_sub = static_cast<double>(m_sub) / static_cast<double>(sub_span);
                            if (occ_sub >= bench_tuning::PERIODIC_MIN_CYCLE_OCCUPANCY) {
                                is_harmonic_alias = true;
                                if (m_sub > best_m_sub) {
                                    best_m_sub = m_sub;
                                    best_t_sub = t_sub;
                                }
                            }
                        }
                    }
                }
                if (is_harmonic_alias) {
                    if (best_t_sub >= bench_tuning::PERIODIC_MIN_PERIOD_SEC) {
                        cur_t = best_t_sub;
                        continue;
                    }
                    break;
                }

                // 4. Remaining guardrails: match fraction, occupancy, adjacent 1x-period support
                const double frac = static_cast<double>(m) / static_cast<double>(n);
                const bool frac_ok = (frac >= bench_tuning::PERIODIC_MIN_MATCH_FRACTION) ||
                                     (m >= bench_tuning::PERIODIC_HIGH_MATCH_COUNT &&
                                      frac >= bench_tuning::PERIODIC_MIN_MATCH_FRACTION_HI);
                if (!frac_ok || occ < bench_tuning::PERIODIC_MIN_CYCLE_OCCUPANCY) {
                    break;
                }
                if (count_adjacent_pairs(pass2) < bench_tuning::PERIODIC_MIN_ADJACENT_PAIRS) {
                    break;
                }

                // 5. Bonferroni-corrected exact binomial significance check
                sorted_res.clear();
                double sum_sq_res = 0.0;
                for (const auto& mc : pass2) {
                    sorted_res.push_back(mc.abs_res);
                    sum_sq_res += mc.abs_res * mc.abs_res;
                }
                std::sort(sorted_res.begin(), sorted_res.end());

                bool sig_ok = false;
                if (n >= 4 && m >= 4) {
                    const size_t trials = n - 2;
                    const size_t max_trim = (m >= 5) ? 1 : 0;
                    for (size_t trim = 0; trim <= max_trim; ++trim) {
                        const size_t m_sub = m - trim;
                        if (m_sub < 3) continue;
                        const double r_edge = sorted_res[m_sub - 1];
                        const double w_eff = std::min(tol_ref, std::max(r_edge, std::min(0.5, 0.015 * cur_t)));
                        const double p_eff = std::min(0.5, (2.0 * w_eff) / cur_t);
                        const double p_raw = binom_upper_tail(trials, m_sub - 2, p_eff);
                        const double p_adj = std::min(1.0, p_raw * static_cast<double>(d_count));
                        if (p_adj <= bench_tuning::PERIODIC_MAX_ADJUSTED_PVALUE) {
                            sig_ok = true;
                            break;
                        }
                    }
                }
                if (!sig_ok) {
                    break;
                }

                // 6. Compute RMS jitter, score, and confidence
                const double jitter_sec = std::sqrt(sum_sq_res / static_cast<double>(m));
                const double norm_jitter = std::min(1.0, jitter_sec / tol_ref);
                const double score = static_cast<double>(m) * occ * (1.0 - 0.15 * norm_jitter);

                if (score > best_score) {
                    best_score = score;
                    best_trend.detected = true;
                    best_trend.interval_sec = cur_t;
                    best_trend.jitter_sec = jitter_sec;
                    best_trend.matched_count = static_cast<uint32_t>(m);
                    best_trend.total_count = static_cast<uint32_t>(n);
                    best_trend.confidence = std::clamp(
                        0.50 + 0.20 * frac + 0.20 * occ + 0.10 * (1.0 - norm_jitter),
                        0.50,
                        0.95);
                }
                break; // Terminal fundamental evaluated
            }
        }
    }

    return best_trend;
}

} // namespace

std::string BenchmarkSummary::to_markdown() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "# Stuttometer Session Benchmark Summary\n\n";
    oss << "- **Target Process:** " << (target_process.empty() ? "N/A" : target_process)
        << " (PID: " << (target_pid == 0 ? "N/A" : std::to_string(target_pid)) << ")\n";
    const CaptureMode mode = effective_capture_mode();
    const char* mode_label = "Monitor-All";
    if (mode == CaptureMode::TARGETED) {
        mode_label = "Targeted";
    } else if (mode == CaptureMode::WAITING_FOR_PROCESS) {
        mode_label = "Waiting for Process";
    }
    oss << "- **Capture Mode:** " << mode_label << "\n";

    const unsigned total_sec = static_cast<unsigned>(duration_ms / 1000.0);
    const unsigned mins = total_sec / 60;
    const unsigned secs = total_sec % 60;
    oss << "- **Duration:** " << std::setfill('0') << std::setw(2) << mins << ":"
        << std::setfill('0') << std::setw(2) << secs << "\n";
    oss << "- **Total Frames:** " << total_frames << "\n";
    oss << "- **Stutters Detected (single-frame + judder):** " << stutters_detected << "\n";
    if (minor_stutters > 0) {
        oss << "- **Minor Stutters (Filtered):** " << minor_stutters << " ("
            << std::fixed << std::setprecision(1) << minor_stall_ms << " ms)\n";
    }
    oss << "- **Total Triggers:** " << total_triggers << "\n";
    if (suppressed_transitions > 0) {
        oss << "- **Suppressed Transitions:** " << suppressed_transitions << "\n";
    }
    oss << "- **Audio Glitches:** " << audio_glitches_detected << "\n";
    oss << "- **Net Stall Time:** " << std::fixed << std::setprecision(1) << net_stall_ms << " ms\n";
    if (periodic_trend.detected) {
        oss << "- **Periodic Pattern:** " << periodic_trend.matched_count << " of "
            << periodic_trend.total_count << " spikes occurred every ~"
            << std::fixed << std::setprecision(1) << periodic_trend.interval_sec
            << "s (jitter \u00B1" << std::fixed << std::setprecision(1)
            << periodic_trend.jitter_sec << "s)\n";
    }
    if (judder_episodes > 0) {
        oss << "\n## Judder Episodes\n\n";
        oss << "- **Episodes Detected:** " << judder_episodes << "\n";
        oss << "- **Total Judder Span:** " << std::fixed << std::setprecision(1) << judder_total_span_ms << " ms\n";
        oss << "- **Worst Episode Span:** " << std::fixed << std::setprecision(1) << worst_judder_span_ms << " ms\n";
    }
    oss << "\n";

    oss << "## Frame Pacing\n\n";
    oss << "| Metric | Value |\n";
    oss << "| :--- | :--- |\n";
    if (frametimes.avg_fps > 0.0) {
        oss << "| Average FPS | " << std::fixed << std::setprecision(1) << frametimes.avg_fps << " |\n";
    } else {
        oss << "| Average FPS | N/A |\n";
    }
    if (frametimes.low_1pct_fps > 0.0) {
        oss << "| 1% Low FPS | " << std::fixed << std::setprecision(1) << frametimes.low_1pct_fps << " |\n";
    } else {
        oss << "| 1% Low FPS | N/A |\n";
    }
    if (frametimes.low_01pct_fps > 0.0) {
        oss << "| 0.1% Low FPS | " << std::fixed << std::setprecision(1) << frametimes.low_01pct_fps << " |\n";
    } else {
        oss << "| 0.1% Low FPS | N/A |\n";
    }
    if (frametimes.max_frametime_ms > 0.0) {
        oss << "| Max Frametime | " << std::fixed << std::setprecision(1) << frametimes.max_frametime_ms << " ms |\n";
    } else {
        oss << "| Max Frametime | N/A |\n";
    }
    if (unfocused_frames_excluded > 0) {
        oss << "| Unfocused Excluded | " << unfocused_frames_excluded << " frames |\n";
    }
    oss << "\n";

    oss << "## Observed Presentation Cadence\n\n";
    oss << "| Metric | Value |\n";
    oss << "| :--- | :--- |\n";
    if (mode == CaptureMode::MONITOR_ALL) {
        oss << "| Active Profile | N/A (Monitor-All) |\n";
        oss << "| Status | Cadence telemetry unavailable in Monitor-All mode (select a target process) |\n\n";
    } else if (mode == CaptureMode::WAITING_FOR_PROCESS) {
        oss << "| Active Profile | " << pacing_profile_to_string(pacing_profile) << " |\n";
        oss << "| Status | Waiting for target process to launch |\n\n";
    } else if (binding_floor_source == BindingFloorSource::NONE) {
        oss << "| Active Profile | " << pacing_profile_to_string(pacing_profile) << " |\n";
        oss << "| Baseline Cadence | Pending warmup (\u22658 frames) |\n";
        oss << "| Dynamic Trigger | Pending warmup (\u22658 frames) |\n";
        oss << "| Static Threshold | \u2265 " << std::fixed << std::setprecision(1) << static_floor_ms << " ms |\n";
        oss << "| Estimated Stall Floor | Pending warmup (\u22658 frames) |\n\n";
    } else {
        oss << "| Active Profile | " << pacing_profile_to_string(pacing_profile) << " |\n";
        oss << "| Baseline Cadence | " << std::fixed << std::setprecision(1) << rolling_baseline_ms << " ms ("
            << std::fixed << std::setprecision(1) << rolling_fps << " FPS) |\n";
        oss << "| Dynamic Trigger | \u2265 " << std::fixed << std::setprecision(1) << estimated_dynamic_floor_ms << " ms |\n";
        oss << "| Static Threshold | \u2265 " << std::fixed << std::setprecision(1) << static_floor_ms << " ms |\n";
        oss << "| Estimated Stall Floor | \u2265 " << std::fixed << std::setprecision(1) << estimated_binding_floor_ms << " ms ("
            << (binding_floor_source == BindingFloorSource::DYNAMIC ? "Dynamic" : "Static") << ") |\n";
        if (detected_fg_multiplier >= 2) {
            oss << "| Frame Generation | Detected " << static_cast<unsigned>(detected_fg_multiplier)
                << "x burst cadence (normalized to displayed average; dynamic floor is per-displayed-frame average) |\n";
        }
        oss << "\n";
    }

    oss << "## Culprit Attribution (Top Stutter Causes)\n\n";
    oss << "| Hypothesis | Top Driver | Count | Total Stall | Stall % |\n";
    oss << "| :--- | :--- | :--- | :--- | :--- |\n";
    if (culprits.empty()) {
        oss << "| (None) | - | 0 | 0.0 ms | 0.0% |\n";
    } else {
        for (const auto& c : culprits) {
            oss << "| " << c.hypothesis << " | "
                << (c.top_driver_module.empty() ? "-" : c.top_driver_module) << " | "
                << c.count << " | "
                << std::fixed << std::setprecision(1) << c.total_stall_ms << " ms | "
                << std::fixed << std::setprecision(1) << c.stall_pct << "% |\n";
        }
    }
    return oss.str();
}

std::string BenchmarkSummary::to_json() const {
    nlohmann::json j;
    // Schema 1.5: suppressed_transitions added
    j["schema_version"] = "1.5";
    j["target_process"] = target_process;
    j["target_pid"] = target_pid;
    j["capture_mode"] = std::string(capture_mode_to_string(effective_capture_mode()));
    j["duration_ms"] = duration_ms;
    j["total_frames"] = total_frames;
    j["stutters_detected"] = stutters_detected;
    j["minor_stutters"] = minor_stutters;
    j["minor_stall_ms"] = minor_stall_ms;
    j["suppressed_transitions"] = suppressed_transitions;
    j["total_triggers"] = total_triggers;
    j["audio_glitches_detected"] = audio_glitches_detected;
    j["dropped_pause_frames"] = dropped_pause_frames;
    j["unfocused_frames_excluded"] = unfocused_frames_excluded;
    j["redacted"] = redacted;
    j["frametimes"] = {
        {"avg_fps", frametimes.avg_fps},
        {"p99_frametime_ms", frametimes.p99_frametime_ms},
        {"low_1pct_fps", frametimes.low_1pct_fps},
        {"p999_frametime_ms", frametimes.p999_frametime_ms},
        {"low_01pct_fps", frametimes.low_01pct_fps},
        {"max_frametime_ms", frametimes.max_frametime_ms}
    };
    j["net_stall_ms"] = net_stall_ms;
    j["worst_stutter_ms"] = worst_stutter_ms;
    j["worst_stutter_hypothesis"] = worst_stutter_hypothesis;
    j["judder_episodes"] = judder_episodes;
    j["judder_total_span_ms"] = judder_total_span_ms;
    j["worst_judder_span_ms"] = worst_judder_span_ms;
    j["periodic_trend"] = {
        {"detected", periodic_trend.detected},
        {"interval_sec", periodic_trend.interval_sec},
        {"jitter_sec", periodic_trend.jitter_sec},
        {"matched_count", periodic_trend.matched_count},
        {"total_count", periodic_trend.total_count},
        {"confidence", periodic_trend.confidence}
    };

    nlohmann::json cadence;
    cadence["pacing_profile"] = pacing_profile_to_string(pacing_profile);
    cadence["binding_floor_source"] = binding_floor_source_to_string(binding_floor_source);
    if (binding_floor_source == BindingFloorSource::NONE) {
        cadence["estimated_dynamic_floor_ms"] = nullptr;
        cadence["estimated_binding_floor_ms"] = nullptr;
        cadence["rolling_baseline_ms"] = nullptr;
        cadence["rolling_fps"] = nullptr;
    } else {
        cadence["estimated_dynamic_floor_ms"] = estimated_dynamic_floor_ms;
        cadence["estimated_binding_floor_ms"] = estimated_binding_floor_ms;
        cadence["rolling_baseline_ms"] = rolling_baseline_ms;
        cadence["rolling_fps"] = rolling_fps;
    }
    cadence["static_floor_ms"] = static_floor_ms;
    cadence["detected_fg_multiplier"] = detected_fg_multiplier;
    j["presentation_cadence"] = cadence;

    nlohmann::json culprits_arr = nlohmann::json::array();
    for (const auto& c : culprits) {
        culprits_arr.push_back({
            {"hypothesis", c.hypothesis},
            {"top_driver", c.top_driver_module},
            {"count", c.count},
            {"total_stall_ms", c.total_stall_ms},
            {"avg_confidence_pct", c.avg_confidence_pct},
            {"stall_pct", c.stall_pct}
        });
    }
    j["culprits"] = culprits_arr;

    nlohmann::json tag_arr = nlohmann::json::array();
    for (const auto& t : tag_stats) {
        tag_arr.push_back({
            {"tag", attribution_to_std_string(t.tag)},
            {"count", t.count},
            {"total_stall_ms", t.total_stall_ms},
            {"stall_pct", t.stall_pct}
        });
    }
    j["tag_stats"] = tag_arr;

    return j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
}

SessionBenchmark::SessionBenchmark(uint64_t qpc_freq)
    : qpc_freq_(qpc_freq)
    , scratch_buffer_(std::make_unique<double[]>(RING_CAPACITY))
    , ring_(std::make_unique<FrameSlot[]>(RING_CAPACITY))
{
}

void SessionBenchmark::set_target_foreground(
    bool is_fg, bool latch_ever_focused, uint32_t expected_pid
) noexcept {
    const uint64_t t_state = target_state_.load(std::memory_order_acquire);
    const uint32_t cur_pid = benchmark_detail::unpack_pid(t_state);
    if (expected_pid != 0 && cur_pid != expected_pid) {
        return;
    }
    const uint32_t cur_epoch = benchmark_detail::unpack_epoch(t_state);
    uint64_t cur = fg_state_.load(std::memory_order_acquire);
    while (true) {
        const uint32_t fg_epoch = static_cast<uint32_t>(cur >> 32);
        const int32_t diff = modular_epoch_diff<32>(cur_epoch, fg_epoch);
        if (diff < 0) {
            return; // Retarget/reset already advanced past cur_epoch
        }
        const bool cur_ever = (diff == 0) ? ((cur & FG_BIT_EVER_FOCUSED) != 0) : false;
        const bool next_ever = cur_ever || (is_fg && latch_ever_focused);
        const uint64_t desired = pack_fg_state(cur_epoch, is_fg, next_ever);
        if (desired == cur) {
            return;
        }
        if (fg_state_.compare_exchange_weak(
                cur, desired, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
}

void SessionBenchmark::add_minor_stall_us(uint32_t current_epoch, uint64_t add_us) noexcept {
    constexpr uint64_t kMinorStallMask = (1ULL << 44) - 1ULL;
    const uint64_t clamped_add = std::min(add_us, kMinorStallMask);
    const uint64_t ep20 = static_cast<uint64_t>(current_epoch & 0xFFFFFU);
    uint64_t cur = minor_stall_us_.load(std::memory_order_relaxed);
    while (true) {
        const uint64_t cur_ep = cur >> 44;
        const int32_t diff = modular_epoch_diff<20>(ep20, cur_ep);
        if (diff < 0) {
            return; // Stale epoch writer: drop
        }
        const uint64_t cur_us = (diff == 0) ? (cur & kMinorStallMask) : 0ULL;
        const uint64_t next_us = (cur_us <= kMinorStallMask - clamped_add)
            ? (cur_us + clamped_add)
            : kMinorStallMask;
        const uint64_t desired = (ep20 << 44) | next_us;
        if (minor_stall_us_.compare_exchange_weak(
                cur, desired, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return;
        }
    }
}

void SessionBenchmark::ingest_frame(uint32_t pid, double duration_ms, uint64_t timestamp_qpc) noexcept {
    if (!std::isfinite(duration_ms) || duration_ms < 1e-6) {
        return;
    }

    const uint64_t cur_state = target_state_.load(std::memory_order_acquire);
    const uint32_t target_pid = benchmark_detail::unpack_pid(cur_state);
    const uint32_t current_epoch = benchmark_detail::unpack_epoch(cur_state);

    // Note N-1: Accept-all when target_pid == 0 (waiting for target mode or pure monitor-all)
    // Check PID before PAUSE_CEILING_MS so unrelated processes never inflate dropped_pause_frames_ (L-7).
    if (target_pid != 0 && pid != target_pid) {
        return;
    }

    // D-1: Checking duration_ms directly is necessary and sufficient: the ETW subsystem
    // already suppresses baseline-reset frames (is_baseline_reset == true), and checking
    // duration directly avoids cross-producer MPSC data races that would arise from
    // maintaining an atomic last_timestamp_qpc_.
    if (duration_ms >= PAUSE_CEILING_MS) {
        const uint64_t ep24 = static_cast<uint64_t>(current_epoch & 0xFFFFFFU);
        uint64_t cur = dropped_pause_frames_.load(std::memory_order_relaxed);
        while (true) {
            const uint64_t cur_ep = cur >> 40;
            const int32_t diff = modular_epoch_diff<24>(ep24, cur_ep);
            if (diff < 0) break;
            const uint64_t cur_cnt = (diff == 0) ? (cur & 0xFFFFFFFFFFULL) : 0ULL;
            const uint64_t desired = (ep24 << 40) | std::min<uint64_t>(cur_cnt + 1ULL, 0xFFFFFFFFFFULL);
            if (dropped_pause_frames_.compare_exchange_weak(
                    cur, desired, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }
        return;
    }

    // Latch epoch-tagged session start tick on the first accepted frame of this epoch (M-10)
    const uint64_t ep22 = static_cast<uint64_t>(current_epoch & 0x3FFFFFU);
    uint64_t cur_tick_state = start_tick_state_.load(std::memory_order_relaxed);
    while (true) {
        const uint64_t unpacked_ep = cur_tick_state >> 42;
        const uint64_t unpacked_tick = cur_tick_state & 0x3FFFFFFFFFFULL;
        const int32_t ep_diff = modular_epoch_diff<22>(ep22, unpacked_ep);
        if (ep_diff < 0 || (ep_diff == 0 && unpacked_tick != 0)) {
            break;
        }
        const uint64_t now_tick = GetTickCount64() & 0x3FFFFFFFFFFULL;
        const uint64_t desired = (ep22 << 42) | (now_tick == 0 ? 1ULL : now_tick);
        if (start_tick_state_.compare_exchange_weak(
                cur_tick_state, desired, std::memory_order_release, std::memory_order_relaxed)) {
            break;
        }
    }

    bool is_fg = true;
    if (target_pid != 0) {
        const uint64_t fg = fg_state_.load(std::memory_order_acquire);
        if (static_cast<uint32_t>(fg >> 32) == current_epoch) {
            is_fg = (fg & FG_BIT_IS_FG) != 0;
        }
    }
    const uint64_t ep24 = static_cast<uint64_t>(current_epoch & 0xFFFFFFU);

    // Critical #1: Once the current epoch has recorded >= 1 focused frame, unfocused
    // frames must not claim head_ or write ring_ slots (prevents long alt-tab periods
    // from evicting focused gameplay frames).
    bool skip_ring = false;
    if (!is_fg) {
        const uint64_t f_state = focused_frames_state_.load(std::memory_order_acquire);
        skip_ring = ((f_state >> 40) == ep24) && ((f_state & 0xFFFFFFFFFFULL) > 0);
    }

    if (!skip_ring) {
        const uint64_t ticket = head_.fetch_add(1, std::memory_order_relaxed);
        auto& slot = ring_[ticket % RING_CAPACITY];

        const uint64_t writing_seq = (ticket * 2ULL) + 1ULL;
        const uint64_t ready_seq   = (ticket * 2ULL) + 2ULL;
        const uint64_t dur_bits    = std::bit_cast<uint64_t>(duration_ms);
        const uint8_t  slot_flags  = is_fg ? 0 : FRAME_FLAG_UNFOCUSED;

        constexpr size_t MAX_SPINS = 256;
        size_t spins = 0;
        bool ring_published = false;
        uint64_t seq = slot.sequence.load(std::memory_order_relaxed);
        while (true) {
            if (seq >= writing_seq) {
                break; // Later generation already claimed this slot; drop stale write
            }
            if ((seq & 1ULL) != 0) {
                if (++spins > MAX_SPINS) {
                    break; // Bounded wait; never corrupt odd/even parity
                }
                cpu_pause();
                seq = slot.sequence.load(std::memory_order_relaxed);
                continue;
            }
            if (slot.sequence.compare_exchange_weak(
                    seq, writing_seq, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                std::atomic_thread_fence(std::memory_order_release);
                slot.duration_bits.store(dur_bits, std::memory_order_relaxed);
                slot.timestamp_qpc.store(timestamp_qpc, std::memory_order_relaxed);
                slot.epoch.store(current_epoch, std::memory_order_relaxed);
                slot.flags.store(slot_flags, std::memory_order_relaxed);
                slot.sequence.store(ready_seq, std::memory_order_release);
                ring_published = true;
                break;
            }
            cpu_pause();
        }
        if (!ring_published) {
            return; // Keep counters strictly consistent with published slots
        }
    }

    // Update epoch-tagged total frames counter AFTER publishing the slot so an acquire load
    // of total_frames_state_ in get_summary() before reading head_ guarantees every counted
    // slot is already published when the ring has not wrapped.
    auto bump_ep24_counter = [ep24](std::atomic<uint64_t>& counter) noexcept {
        uint64_t cur = counter.load(std::memory_order_relaxed);
        while (true) {
            const uint64_t unpacked_ep = cur >> 40;
            const uint64_t unpacked_cnt = cur & 0xFFFFFFFFFFULL;
            const int32_t ep_diff = modular_epoch_diff<24>(ep24, unpacked_ep);
            if (ep_diff < 0) {
                break;
            }
            const uint64_t next_cnt = (ep_diff > 0)
                ? 1ULL
                : ((unpacked_cnt + 1ULL) & 0xFFFFFFFFFFULL);
            const uint64_t desired = (ep24 << 40) | next_cnt;
            if (counter.compare_exchange_weak(
                    cur, desired, std::memory_order_release, std::memory_order_relaxed)) {
                break;
            }
        }
    };
    bump_ep24_counter(total_frames_state_);
    if (is_fg) {
        bump_ep24_counter(focused_frames_state_);
    } else {
        bump_ep24_counter(unfocused_frames_state_);
    }

    // Update epoch-tagged max frametime (microseconds) beyond ring capacity (M-8 / M-10)
    const uint32_t dur_us = saturating_double_to_u32(duration_ms * 1000.0);
    auto bump_ep32_max = [current_epoch, dur_us](std::atomic<uint64_t>& max_atomic) noexcept {
        uint64_t cur_max_state = max_atomic.load(std::memory_order_relaxed);
        while (true) {
            const uint32_t unpacked_ep = static_cast<uint32_t>(cur_max_state >> 32);
            const uint32_t unpacked_max = static_cast<uint32_t>(cur_max_state & 0xFFFFFFFFULL);
            const int32_t ep_diff = modular_epoch_diff<32>(current_epoch, unpacked_ep);
            if (ep_diff < 0) {
                break;
            }
            if (ep_diff == 0 && dur_us <= unpacked_max) {
                break;
            }
            const uint64_t desired = (static_cast<uint64_t>(current_epoch) << 32) | static_cast<uint64_t>(dur_us);
            if (max_atomic.compare_exchange_weak(
                    cur_max_state, desired, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }
    };
    if (!skip_ring) {
        bump_ep32_max(max_frametime_state_);
    }
    if (is_fg) {
        bump_ep32_max(focused_max_frametime_state_);
    }
}

void SessionBenchmark::ingest_report(const DiagnosticReport& report) {
    std::lock_guard<std::mutex> lock(attribution_mutex_);

    const uint64_t cur_state = target_state_.load(std::memory_order_acquire);
    const uint32_t target_pid = benchmark_detail::unpack_pid(cur_state);

    if (target_pid != 0 && report.trigger.target_pid != 0 && report.trigger.target_pid != target_pid) {
        return;
    }

    if (target_process_.empty() && !report.target_process.empty()) {
        target_process_ = report.target_process;
    }

    if (should_suppress_event_context(report.event_context)) {
        suppressed_transitions_++;
        return;
    }

    if (report.trigger.source == TriggerSource::AUDIO_GLITCH) {
        audio_glitches_detected_++;
        return;
    }

    // Hypothesis extraction (moved above severity branching)
    std::string hyp = "unattributed";
    double conf = 0.0;
    std::string driver_mod;

    if (!report.diagnoses.empty()) {
        const auto& d = report.diagnoses[0];
        hyp = d.hypothesis;
        conf = std::isfinite(d.confidence) ? d.confidence : 0.0;
        for (const auto& ev : d.evidence) {
            if (!ev.driver_module.empty()) {
                driver_mod = ev.driver_module;
                break;
            }
        }
    }

    const double vblank_ref = (report.hardware_vblank_ms > 0.0)
        ? report.hardware_vblank_ms
        : report.present_threshold_ms;
    const double cfg_warn_ratio = (report.configured_warn_ratio > 0.0)
        ? report.configured_warn_ratio
        : resolve_configured_warn_ratio(
              pacing_profile_.load(std::memory_order_relaxed),
              spike_multiplier_.load(std::memory_order_relaxed));
    const MetricSeverity sev = classify_severity(report.trigger, vblank_ref, cfg_warn_ratio);
    const double raw_stall_ms = report.trigger.duration_ms;
    const double stall_ms = (std::isfinite(raw_stall_ms) && raw_stall_ms > 0.0) ? raw_stall_ms : 0.0;
    const bool is_judder =
        (report.trigger.source == TriggerSource::FRAME_PACING_JUDDER ||
         report.trigger.reason == TriggerReason::CADENCE_JUDDER);

    if (sev < MetricSeverity::WARNING) {
        const uint32_t cur_epoch = benchmark_detail::unpack_epoch(target_state_.load(std::memory_order_acquire));
        const uint64_t ep24 = static_cast<uint64_t>(cur_epoch & 0xFFFFFFU);
        uint64_t cur_m = minor_stutters_.load(std::memory_order_relaxed);
        while (true) {
            const uint64_t cur_ep = cur_m >> 40;
            const int32_t diff = modular_epoch_diff<24>(ep24, cur_ep);
            if (diff < 0) break;
            const uint64_t cur_cnt = (diff == 0) ? (cur_m & 0xFFFFFFFFFFULL) : 0ULL;
            const uint64_t desired = (ep24 << 40) | std::min<uint64_t>(cur_cnt + 1ULL, 0xFFFFFFFFFFULL);
            if (minor_stutters_.compare_exchange_weak(
                    cur_m, desired, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }
        if (!is_judder) {
            const uint64_t add_us = saturating_double_to_u64(stall_ms * 1000.0);
            add_minor_stall_us(cur_epoch, add_us);
        }
    } else {
        stutters_detected_++;
        if (is_judder) {
            ++judder_episodes_;
            judder_total_span_ms_ += stall_ms;
            if (stall_ms > worst_judder_span_ms_) {
                worst_judder_span_ms_ = stall_ms;
            }
        } else {
            net_stall_ms_ += stall_ms;
            if (stall_ms > worst_stutter_ms_) {
                worst_stutter_ms_ = stall_ms;
                worst_stutter_hypothesis_ = hyp;
            }
            if (report.trigger.trigger_timestamp_qpc > 0) {
                if (spike_timestamps_qpc_.size() >= bench_tuning::PERIODIC_MAX_TIMESTAMPS) {
                    spike_timestamps_qpc_.pop_front();
                }
                spike_timestamps_qpc_.push_back(report.trigger.trigger_timestamp_qpc);
                spike_timestamps_epoch_.fetch_add(1, std::memory_order_release);
            }
        }
    }

    // Judder contributes to hypothesis/tag counts for telemetry visibility, but not to stall totals
    auto& h_rec = hypothesis_stats_[hyp];
    h_rec.hypothesis = hyp;
    h_rec.count++;
    h_rec.total_confidence += conf;
    if (!is_judder) {
        h_rec.total_stall_ms += stall_ms;
        attributed_stall_ms_ += stall_ms;
        if (!driver_mod.empty()) {
            h_rec.driver_counts[driver_mod]++;
        }
    }

    auto& t_rec = tag_stats_[report.attribution];
    t_rec.tag = report.attribution;
    t_rec.count++;
    if (!is_judder) {
        t_rec.total_stall_ms += stall_ms;
    }
}

void SessionBenchmark::ingest_filtered_event(double duration_ms) noexcept {
    ingest_filtered_event(0, duration_ms, TriggerReason::NONE);
}

void SessionBenchmark::ingest_filtered_event(uint32_t pid, double duration_ms, TriggerReason reason) noexcept {
    if (!std::isfinite(duration_ms) || duration_ms <= 0.0) {
        return;
    }
    const uint64_t cur_state = target_state_.load(std::memory_order_acquire);
    const uint32_t target_pid = benchmark_detail::unpack_pid(cur_state);
    if (target_pid != 0 && pid != 0 && pid != target_pid) {
        return;
    }
    const uint32_t cur_epoch_fe = benchmark_detail::unpack_epoch(cur_state);
    if (target_pid != 0) {
        const uint64_t fg = fg_state_.load(std::memory_order_acquire);
        if (static_cast<uint32_t>(fg >> 32) == cur_epoch_fe &&
            (fg & FG_BIT_EVER_FOCUSED) != 0 &&
            (fg & FG_BIT_IS_FG) == 0) {
            return;
        }
    }
    const uint64_t ep24_fe = static_cast<uint64_t>(cur_epoch_fe & 0xFFFFFFU);
    uint64_t cur_m_fe = minor_stutters_.load(std::memory_order_relaxed);
    while (true) {
        const uint64_t cur_ep = cur_m_fe >> 40;
        const int32_t diff = modular_epoch_diff<24>(ep24_fe, cur_ep);
        if (diff < 0) break;
        const uint64_t cur_cnt = (diff == 0) ? (cur_m_fe & 0xFFFFFFFFFFULL) : 0ULL;
        const uint64_t desired = (ep24_fe << 40) | std::min<uint64_t>(cur_cnt + 1ULL, 0xFFFFFFFFFFULL);
        if (minor_stutters_.compare_exchange_weak(
                cur_m_fe, desired, std::memory_order_relaxed, std::memory_order_relaxed)) {
            break;
        }
    }
    if (reason != TriggerReason::CADENCE_JUDDER) {
        const uint64_t add_us = saturating_double_to_u64(duration_ms * 1000.0);
        add_minor_stall_us(cur_epoch_fe, add_us);
    }
}

BenchmarkSummary SessionBenchmark::get_summary(bool redact) const {
    std::unique_lock<std::mutex> sum_lock(summary_mutex_);

    BenchmarkSummary summary{};
    summary.redacted = redact;
    const CaptureMode snap_capture_mode = capture_mode_;

    const PacingProfile snap_profile = pacing_profile_.load(std::memory_order_relaxed);
    const FrameTriggerMode snap_mode = trigger_mode_.load(std::memory_order_relaxed);
    const double snap_present_threshold = present_threshold_ms_.load(std::memory_order_relaxed);
    const double snap_spike_mult = spike_multiplier_.load(std::memory_order_relaxed);
    const double snap_min_delta = min_spike_delta_ms_.load(std::memory_order_relaxed);
    bool seqlock_ok = false;
    bool raw_has_telemetry = false;
    uint32_t snap_telemetry_epoch = 0;
    uint8_t snap_live_fg_mult = 0;
    double snap_live_baseline = 0.0;
    double snap_live_mult = 2.0;
    double snap_live_delta = 4.0;
    for (int retry = 0; retry < 8; ++retry) {
        const uint64_t s1 = telemetry_seq_.load(std::memory_order_acquire);
        if ((s1 & 1ULL) != 0ULL) {
            continue;
        }
        raw_has_telemetry = has_live_telemetry_.load(std::memory_order_relaxed);
        snap_telemetry_epoch = live_telemetry_epoch_.load(std::memory_order_relaxed);
        if (raw_has_telemetry) {
            snap_live_baseline = live_baseline_ms_.load(std::memory_order_relaxed);
            snap_live_mult = live_effective_mult_.load(std::memory_order_relaxed);
            snap_live_delta = live_effective_delta_.load(std::memory_order_relaxed);
            snap_live_fg_mult = live_fg_multiplier_.load(std::memory_order_relaxed);
        } else {
            snap_live_fg_mult = 0;
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t s2 = telemetry_seq_.load(std::memory_order_acquire);
        if (s1 == s2) {
            seqlock_ok = true;
            break;
        }
    }

    // Snapshot frame counters with acquire BEFORE reading head_ so every counted frame
    // has already published its ring slot (paired with release in ingest_frame).
    const uint64_t frames_packed = total_frames_state_.load(std::memory_order_acquire);
    const uint64_t focused_packed = focused_frames_state_.load(std::memory_order_acquire);
    const uint64_t unfocused_packed = unfocused_frames_state_.load(std::memory_order_acquire);
    uint64_t start_head = epoch_start_head_.load(std::memory_order_acquire);
    uint64_t current_head = head_.load(std::memory_order_acquire);

    if (current_head < start_head) {
        start_head = epoch_start_head_.load(std::memory_order_acquire);
        current_head = head_.load(std::memory_order_acquire);
        if (current_head < start_head) {
            const uint64_t cur_state = target_state_.load(std::memory_order_acquire);
            const uint32_t snap_pid = benchmark_detail::unpack_pid(cur_state);
            BenchmarkSummary empty_summary{};
            empty_summary.redacted = redact;
            empty_summary.is_monitor_all = (snap_pid == 0);
            empty_summary.capture_mode = snap_capture_mode;
            empty_summary.target_pid = redact ? 0 : snap_pid;
            empty_summary.pacing_profile = snap_profile;
            empty_summary.static_floor_ms = calculate_effective_static_threshold(snap_present_threshold);
            return empty_summary;
        }
    }

    const uint64_t available = current_head - start_head;
    const uint64_t K = std::min<uint64_t>(available, RING_CAPACITY);
    const uint64_t scan_start = current_head - K;

    size_t focused_count = 0;
    size_t unfocused_count = 0;
    // Reading snap_epoch after current_head means it may reflect a newer epoch if a reset raced 
    // with the scan, in which case old-epoch slots are safely excluded by the epoch check (Resolves M-10-3)
    const uint64_t cur_state = target_state_.load(std::memory_order_acquire);
    const uint32_t snap_epoch = benchmark_detail::unpack_epoch(cur_state);
    const uint32_t snap_pid = benchmark_detail::unpack_pid(cur_state);

    double focused_sum_dur_ms = 0.0;
    double unfocused_sum_dur_ms = 0.0;
    for (uint64_t ticket = scan_start; ticket < current_head; ++ticket) {
        const auto& slot = ring_[ticket % RING_CAPACITY];
        const uint64_t seq_before = slot.sequence.load(std::memory_order_acquire);
        if (seq_before == 0 || (seq_before & 1ULL) != 0) continue; // Unwritten or in-flight write

        const uint64_t dur_bits = slot.duration_bits.load(std::memory_order_relaxed);
        const uint32_t ep       = slot.epoch.load(std::memory_order_relaxed);
        const uint8_t  flags    = slot.flags.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t seq_after = slot.sequence.load(std::memory_order_acquire);

        const double dur = std::bit_cast<double>(dur_bits);
        if (seq_before == seq_after && ep == snap_epoch && std::isfinite(dur) && dur > 0.0) {
            if ((flags & FRAME_FLAG_UNFOCUSED) == 0) {
                scratch_buffer_[focused_count++] = dur;
                focused_sum_dur_ms += dur;
            } else {
                scratch_buffer_[RING_CAPACITY - 1 - unfocused_count] = dur;
                unfocused_count++;
                unfocused_sum_dur_ms += dur;
            }
        }
    }

    const bool snap_has_telemetry = seqlock_ok && raw_has_telemetry && (snap_telemetry_epoch == snap_epoch);

    const uint64_t ep24_snap = static_cast<uint64_t>(snap_epoch & 0xFFFFFFU);
    const uint64_t epoch_total_frames = ((frames_packed >> 40) == ep24_snap)
        ? (frames_packed & 0xFFFFFFFFFFULL)
        : 0ULL;
    const uint64_t epoch_focused_frames = ((focused_packed >> 40) == ep24_snap)
        ? (focused_packed & 0xFFFFFFFFFFULL)
        : 0ULL;
    const uint64_t epoch_unfocused_frames = ((unfocused_packed >> 40) == ep24_snap)
        ? (unfocused_packed & 0xFFFFFFFFFFULL)
        : 0ULL;

    const uint64_t max_packed = max_frametime_state_.load(std::memory_order_relaxed);
    const double epoch_all_max_ms = (static_cast<uint32_t>(max_packed >> 32) == snap_epoch)
        ? (static_cast<double>(static_cast<uint32_t>(max_packed & 0xFFFFFFFFULL)) / 1000.0)
        : 0.0;
    const uint64_t focused_max_packed = focused_max_frametime_state_.load(std::memory_order_relaxed);
    const double epoch_focused_max_ms = (static_cast<uint32_t>(focused_max_packed >> 32) == snap_epoch)
        ? (static_cast<double>(static_cast<uint32_t>(focused_max_packed & 0xFFFFFFFFULL)) / 1000.0)
        : 0.0;

    size_t valid_count = 0;
    double sum_dur_ms = 0.0;
    double epoch_max_ms = 0.0;
    if (focused_count > 0) {
        // (a) Normal focused session: exclude unfocused frames from percentiles/FPS/max.
        valid_count = focused_count;
        sum_dur_ms = focused_sum_dur_ms;
        epoch_max_ms = epoch_focused_max_ms;
        summary.total_frames = std::max<uint64_t>(focused_count, epoch_focused_frames);
        summary.unfocused_frames_excluded = std::max<uint64_t>(unfocused_count, epoch_unfocused_frames);
    } else if (epoch_focused_frames == 0 && unfocused_count > 0) {
        // (b) True never-focused fallback: zero focused frames ever observed in this epoch.
        double* back_begin = scratch_buffer_.get() + (RING_CAPACITY - unfocused_count);
        std::reverse(back_begin, back_begin + unfocused_count);
        std::memmove(scratch_buffer_.get(), back_begin, unfocused_count * sizeof(double));
        valid_count = unfocused_count;
        sum_dur_ms = unfocused_sum_dur_ms;
        epoch_max_ms = epoch_all_max_ms;
        summary.total_frames = std::max<uint64_t>(unfocused_count, epoch_total_frames);
        summary.unfocused_frames_excluded = 0;
    } else if (epoch_focused_frames > 0) {
        // (c) Defense-in-depth: focused frames existed in this epoch, but none recovered
        // from ring scan. Never fall back to unfocused samples.
        valid_count = 0;
        sum_dur_ms = 0.0;
        epoch_max_ms = epoch_focused_max_ms;
        summary.total_frames = epoch_focused_frames;
        summary.unfocused_frames_excluded = std::max<uint64_t>(unfocused_count, epoch_unfocused_frames);
    } else {
        // (d) Empty session.
        summary.total_frames = epoch_total_frames;
        summary.unfocused_frames_excluded = 0;
    }
    summary.is_monitor_all = (snap_pid == 0);
    summary.capture_mode = snap_capture_mode;
    summary.target_pid = redact ? 0 : snap_pid;
    summary.pacing_profile = snap_profile;
    summary.static_floor_ms = calculate_effective_static_threshold(snap_present_threshold);
    const uint64_t ep24_drop = static_cast<uint64_t>(snap_epoch & 0xFFFFFFU);
    const uint64_t drop_packed = dropped_pause_frames_.load(std::memory_order_relaxed);
    summary.dropped_pause_frames = ((drop_packed >> 40) == ep24_drop)
        ? (drop_packed & 0xFFFFFFFFFFULL)
        : 0ULL;

    auto apply_binding_floor = [&](BenchmarkSummary& s) noexcept {
        if (snap_mode == FrameTriggerMode::STATIC_ONLY) {
            s.estimated_binding_floor_ms = s.static_floor_ms;
            s.binding_floor_source = BindingFloorSource::STATIC;
        } else if (snap_mode == FrameTriggerMode::DYNAMIC_ONLY) {
            s.estimated_binding_floor_ms = s.estimated_dynamic_floor_ms;
            s.binding_floor_source = BindingFloorSource::DYNAMIC;
        } else {
            const bool lifted = s.static_floor_ms < (calculate_effective_static_threshold(s.rolling_baseline_ms) - pacing_tuning::HYBRID_STATIC_LIFT_EPSILON_MS);
            if (lifted || s.estimated_dynamic_floor_ms <= s.static_floor_ms) {
                s.estimated_binding_floor_ms = s.estimated_dynamic_floor_ms;
                s.binding_floor_source = BindingFloorSource::DYNAMIC;
            } else {
                s.estimated_binding_floor_ms = s.static_floor_ms;
                s.binding_floor_source = BindingFloorSource::STATIC;
            }
        }
    };

    // Presentation Cadence State Machine (strictly prior to std::sort)
    if (!summary.is_monitor_all && snap_has_telemetry) {
        // State 1: Live Pacing Telemetry Active
        summary.rolling_baseline_ms = snap_live_baseline;
        summary.rolling_fps = (snap_live_baseline > 0.0) ? (1000.0 / snap_live_baseline) : 0.0;
        summary.estimated_dynamic_floor_ms = std::max(
            snap_live_baseline * snap_live_mult,
            snap_live_baseline + snap_live_delta
        );
        summary.detected_fg_multiplier = snap_live_fg_mult;
        apply_binding_floor(summary);
    } else if (!summary.is_monitor_all && valid_count >= bench_tuning::FALLBACK_MIN_SAMPLES) {
        // State 2: Standalone Fallback (valid_count >= bench_tuning::FALLBACK_MIN_SAMPLES)
        const size_t N = std::min<size_t>(valid_count, bench_tuning::FALLBACK_WINDOW_SIZE);
        const size_t start_idx = valid_count - N;

        // Pass 1: Sanity Filter (< bench_tuning::FALLBACK_PASS1_SANITY_MS)
        double buf1[bench_tuning::FALLBACK_WINDOW_SIZE];
        size_t n1 = 0;
        for (size_t i = start_idx; i < valid_count; ++i) {
            if (scratch_buffer_[i] < bench_tuning::FALLBACK_PASS1_SANITY_MS && n1 < bench_tuning::FALLBACK_WINDOW_SIZE) {
                buf1[n1++] = scratch_buffer_[i];
            }
        }

        if (n1 < bench_tuning::FALLBACK_MIN_SAMPLES) {
            summary.rolling_baseline_ms = sum_dur_ms / valid_count;
        } else {
            std::sort(buf1, buf1 + n1);
            auto median_of_sorted = [](const double* arr, size_t n) noexcept -> double {
                return (n % 2 == 1)
                    ? arr[n / 2]
                    : (arr[n / 2 - 1] + arr[n / 2]) / 2.0;
            };
            const double median_t1 = median_of_sorted(buf1, n1);

            // Pass 2: Median-Referenced Clean Baseline (exclude > bench_tuning::FALLBACK_PASS2_MEDIAN_FACTOR * median_t1)
            double buf2[bench_tuning::FALLBACK_WINDOW_SIZE];
            size_t n2 = 0;
            const double threshold_pass2 = bench_tuning::FALLBACK_PASS2_MEDIAN_FACTOR * median_t1;
            for (size_t i = 0; i < n1; ++i) {
                if (buf1[i] <= threshold_pass2 && n2 < bench_tuning::FALLBACK_WINDOW_SIZE) {
                    buf2[n2++] = buf1[i];
                }
            }

            if (n2 < bench_tuning::FALLBACK_MIN_SAMPLES) {
                summary.rolling_baseline_ms = median_t1;
            } else {
                // Invariant: buf2 is a monotonic subsequence (prefix) of sorted buf1, so it is strictly sorted.
                summary.rolling_baseline_ms = median_of_sorted(buf2, n2);
            }
        }

        summary.rolling_fps = (summary.rolling_baseline_ms > 0.0) ? (1000.0 / summary.rolling_baseline_ms) : 0.0;

        const auto params = resolve_pacing_params(
            snap_profile, summary.rolling_baseline_ms, snap_spike_mult, snap_min_delta
        );
        const double eff_mult = params.spike_multiplier;
        const double eff_delta = params.min_spike_delta_ms;

        summary.estimated_dynamic_floor_ms = std::max(
            summary.rolling_baseline_ms * eff_mult,
            summary.rolling_baseline_ms + eff_delta
        );
        apply_binding_floor(summary);
    } else {
        // State 3: Warmup / Empty Session / Monitor-All
        summary.rolling_baseline_ms = 0.0;
        summary.rolling_fps = 0.0;
        summary.estimated_dynamic_floor_ms = 0.0;
        summary.estimated_binding_floor_ms = 0.0;
        summary.binding_floor_source = BindingFloorSource::NONE;
    }

    const uint64_t tick_packed = start_tick_state_.load(std::memory_order_acquire);
    const uint64_t ep22_snap = static_cast<uint64_t>(snap_epoch & 0x3FFFFFU);
    const uint64_t start_tick = ((tick_packed >> 42) == ep22_snap)
        ? (tick_packed & 0x3FFFFFFFFFFULL)
        : 0ULL;
    if (start_tick == 0 || summary.total_frames == 0) {
        summary.duration_ms = 0.0;
    } else {
        const uint64_t end_packed = session_end_tick_ms_.load(std::memory_order_acquire);
        const uint64_t end_tick = ((end_packed >> 42) == ep22_snap)
            ? (end_packed & 0x3FFFFFFFFFFULL)
            : 0ULL;
        const uint64_t ref_tick = (end_tick != 0) ? end_tick : (GetTickCount64() & 0x3FFFFFFFFFFULL);
        summary.duration_ms = (ref_tick >= start_tick) ? static_cast<double>(ref_tick - start_tick) : 0.0;
    }

    if (valid_count > 0) {
        std::sort(scratch_buffer_.get(), scratch_buffer_.get() + valid_count, std::greater<double>());

        summary.frametimes.max_frametime_ms = std::max(scratch_buffer_[0], epoch_max_ms);
        if (sum_dur_ms > 0.0) {
            summary.frametimes.avg_fps = (static_cast<double>(valid_count) * 1000.0) / sum_dur_ms;
        }

        if (valid_count >= 100) {
            const size_t idx_1pct = static_cast<size_t>(valid_count * 0.01) - 1;
            summary.frametimes.p99_frametime_ms = scratch_buffer_[idx_1pct];
            if (summary.frametimes.p99_frametime_ms > 0.0) {
                summary.frametimes.low_1pct_fps = 1000.0 / summary.frametimes.p99_frametime_ms;
            }
        }

        if (valid_count >= 1000) {
            const size_t idx_01pct = static_cast<size_t>(valid_count * 0.001) - 1;
            summary.frametimes.p999_frametime_ms = scratch_buffer_[idx_01pct];
            if (summary.frametimes.p999_frametime_ms > 0.0) {
                summary.frametimes.low_01pct_fps = 1000.0 / summary.frametimes.p999_frametime_ms;
            }
        }
    } else if (epoch_max_ms > 0.0) {
        summary.frametimes.max_frametime_ms = epoch_max_ms;
    }

    // Attribution data
    std::vector<uint64_t> ts_copy;
    uint64_t snap_ts_epoch = 0;
    bool periodic_cache_hit = false;
    {
        std::lock_guard<std::mutex> attr_lock(attribution_mutex_);
        snap_ts_epoch = spike_timestamps_epoch_.load(std::memory_order_acquire);
        periodic_cache_hit = cached_periodic_valid_ && (cached_periodic_epoch_ == snap_ts_epoch);
        if (periodic_cache_hit) {
            summary.periodic_trend = cached_periodic_trend_;
        } else {
            ts_copy.assign(spike_timestamps_qpc_.begin(), spike_timestamps_qpc_.end());
        }
        summary.stutters_detected = stutters_detected_;
        summary.audio_glitches_detected = audio_glitches_detected_;
        const uint64_t minor_packed = minor_stutters_.load(std::memory_order_relaxed);
        summary.minor_stutters = ((minor_packed >> 40) == ep24_drop)
            ? (minor_packed & 0xFFFFFFFFFFULL)
            : 0ULL;
        constexpr uint64_t kMinorStallMask = (1ULL << 44) - 1ULL;
        const uint64_t ep20_snap = static_cast<uint64_t>(snap_epoch & 0xFFFFFU);
        const uint64_t stall_packed = minor_stall_us_.load(std::memory_order_relaxed);
        const uint64_t minor_us = ((stall_packed >> 44) == ep20_snap)
            ? (stall_packed & kMinorStallMask)
            : 0ULL;
        summary.minor_stall_ms = static_cast<double>(minor_us) / 1000.0;
        summary.suppressed_transitions = suppressed_transitions_;
        summary.total_triggers = summary.stutters_detected + summary.minor_stutters;
        summary.net_stall_ms = net_stall_ms_;
        summary.worst_stutter_ms = worst_stutter_ms_;
        summary.worst_stutter_hypothesis = worst_stutter_hypothesis_;
        summary.judder_episodes = judder_episodes_;
        summary.judder_total_span_ms = judder_total_span_ms_;
        summary.worst_judder_span_ms = worst_judder_span_ms_;

        if (redact) {
            summary.target_process = "Process_REDACTED";
        } else {
            summary.target_process = target_process_;
        }

        std::vector<HypothesisAttributionStat> all_hyp;
        all_hyp.reserve(hypothesis_stats_.size());

        for (const auto& [name, rec] : hypothesis_stats_) {
            if (name == "frame_pacing_judder") continue; // Judder is surfaced separately
            HypothesisAttributionStat stat;
            stat.hypothesis = rec.hypothesis;
            stat.count = rec.count;
            stat.total_stall_ms = rec.total_stall_ms;
            stat.avg_confidence_pct = (rec.count > 0) ? (rec.total_confidence / rec.count * 100.0) : 0.0;
            stat.stall_pct = (attributed_stall_ms_ > 0.0) ? (rec.total_stall_ms / attributed_stall_ms_ * 100.0) : 0.0;

            // Find top driver
            std::string top_drv;
            uint32_t max_drv_cnt = 0;
            for (const auto& [drv, cnt] : rec.driver_counts) {
                if (cnt > max_drv_cnt) {
                    max_drv_cnt = cnt;
                    top_drv = drv;
                }
            }
            if (redact) {
                top_drv = get_redacted_module_name(top_drv, true);
            }
            stat.top_driver_module = top_drv;
            stat.top_driver = top_drv;
            all_hyp.push_back(std::move(stat));
        }

        constexpr auto cmp = [](const HypothesisAttributionStat& a, const HypothesisAttributionStat& b) {
            if (a.total_stall_ms != b.total_stall_ms) {
                return a.total_stall_ms > b.total_stall_ms;
            }
            return a.count > b.count;
        };

        constexpr size_t TOP_N = 5;
        if (all_hyp.size() <= TOP_N) {
            std::sort(all_hyp.begin(), all_hyp.end(), cmp);
            summary.culprits = std::move(all_hyp);
        } else {
            std::partial_sort(all_hyp.begin(), all_hyp.begin() + TOP_N, all_hyp.end(), cmp);
            summary.culprits.assign(all_hyp.begin(), all_hyp.begin() + TOP_N);

            uint32_t other_count = 0;
            double other_stall = 0.0;
            double other_conf_sum = 0.0;
            for (size_t i = TOP_N; i < all_hyp.size(); ++i) {
                other_count += all_hyp[i].count;
                other_stall += all_hyp[i].total_stall_ms;
                other_conf_sum += all_hyp[i].avg_confidence_pct * all_hyp[i].count;
            }

            HypothesisAttributionStat other;
            other.hypothesis = "Other";
            other.top_driver_module = "";
            other.top_driver = "";
            other.count = other_count;
            other.total_stall_ms = other_stall;
            other.avg_confidence_pct = (other_count > 0) ? (other_conf_sum / other_count) : 0.0;
            other.stall_pct = (attributed_stall_ms_ > 0.0) ? (other_stall / attributed_stall_ms_ * 100.0) : 0.0;
            summary.culprits.push_back(std::move(other));
        }

        for (const auto& [tag, tstat] : tag_stats_) {
            TagAttributionStat ts;
            ts.tag = tag;
            ts.count = tstat.count;
            ts.total_stall_ms = tstat.total_stall_ms;
            ts.stall_pct = (attributed_stall_ms_ > 0.0) ? (tstat.total_stall_ms / attributed_stall_ms_ * 100.0) : 0.0;
            summary.tag_stats.push_back(ts);
        }

        std::sort(summary.tag_stats.begin(), summary.tag_stats.end(), [](const TagAttributionStat& a, const TagAttributionStat& b) {
            if (a.total_stall_ms != b.total_stall_ms) {
                return a.total_stall_ms > b.total_stall_ms;
            }
            return a.count > b.count;
        });
    }

    if (!periodic_cache_hit) {
        sum_lock.unlock();
        const PeriodicTrend computed = detect_periodic_trend(ts_copy, qpc_freq_);
        sum_lock.lock();
        if (spike_timestamps_epoch_.load(std::memory_order_acquire) == snap_ts_epoch) {
            cached_periodic_trend_ = computed;
            cached_periodic_epoch_ = snap_ts_epoch;
            cached_periodic_valid_ = true;
        }
        summary.periodic_trend = computed;
    }

    return summary;
}

void SessionBenchmark::clear_attribution_locked(uint32_t next_epoch) {
    hypothesis_stats_.clear();
    tag_stats_.clear();
    spike_timestamps_qpc_.clear();
    spike_timestamps_epoch_.fetch_add(1, std::memory_order_release);
    cached_periodic_valid_ = false;
    cached_periodic_trend_ = PeriodicTrend{};
    stutters_detected_ = 0;
    audio_glitches_detected_ = 0;
    suppressed_transitions_ = 0;
    minor_stutters_.store(static_cast<uint64_t>(next_epoch & 0xFFFFFFU) << 40, std::memory_order_release);
    minor_stall_us_.store(static_cast<uint64_t>(next_epoch & 0xFFFFFU) << 44, std::memory_order_release);
    net_stall_ms_ = 0.0;
    attributed_stall_ms_ = 0.0;
    worst_stutter_ms_ = 0.0;
    worst_stutter_hypothesis_.clear();
    judder_episodes_ = 0;
    judder_total_span_ms_ = 0.0;
    worst_judder_span_ms_ = 0.0;
    target_process_.clear();
}

void SessionBenchmark::set_pacing_context(
    PacingProfile profile,
    double present_threshold_ms,
    double spike_multiplier,
    double min_spike_delta_ms,
    FrameTriggerMode mode
) noexcept {
    pacing_profile_.store(profile, std::memory_order_relaxed);
    trigger_mode_.store(mode, std::memory_order_relaxed);
    if (std::isfinite(present_threshold_ms) && present_threshold_ms > 0.0) {
        present_threshold_ms_.store(present_threshold_ms, std::memory_order_relaxed);
    }
    if (std::isfinite(spike_multiplier) && spike_multiplier > 0.0) {
        spike_multiplier_.store(spike_multiplier, std::memory_order_relaxed);
    }
    if (std::isfinite(min_spike_delta_ms) && min_spike_delta_ms >= 0.0) {
        min_spike_delta_ms_.store(min_spike_delta_ms, std::memory_order_relaxed);
    }
}

void SessionBenchmark::update_pacing_telemetry(
    double baseline_ms,
    double effective_mult,
    double effective_delta,
    uint8_t fg_multiplier
) noexcept {
    if (!std::isfinite(baseline_ms) || baseline_ms <= 0.0 ||
        !std::isfinite(effective_mult) || effective_mult <= 0.0 ||
        !std::isfinite(effective_delta) || effective_delta < 0.0) {
        return;
    }
    const uint64_t cur_state = target_state_.load(std::memory_order_acquire);
    const uint32_t target_pid = benchmark_detail::unpack_pid(cur_state);
    const uint32_t cur_epoch = benchmark_detail::unpack_epoch(cur_state);
    if (target_pid != 0) {
        const uint64_t fg = fg_state_.load(std::memory_order_acquire);
        if (static_cast<uint32_t>(fg >> 32) == cur_epoch &&
            (fg & FG_BIT_EVER_FOCUSED) != 0 &&
            (fg & FG_BIT_IS_FG) == 0) {
            return;
        }
    }
    const uint64_t seq = telemetry_seq_.load(std::memory_order_relaxed);
    telemetry_seq_.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    live_baseline_ms_.store(baseline_ms, std::memory_order_relaxed);
    live_effective_mult_.store(effective_mult, std::memory_order_relaxed);
    live_effective_delta_.store(effective_delta, std::memory_order_relaxed);
    live_fg_multiplier_.store(fg_multiplier, std::memory_order_relaxed);
    live_telemetry_epoch_.store(cur_epoch, std::memory_order_relaxed);
    has_live_telemetry_.store(true, std::memory_order_relaxed);
    telemetry_seq_.store(seq + 2, std::memory_order_release);
}

void SessionBenchmark::freeze_duration() noexcept {
    const uint32_t current_epoch = benchmark_detail::unpack_epoch(target_state_.load(std::memory_order_acquire));
    const uint64_t tick_packed = start_tick_state_.load(std::memory_order_acquire);
    const uint64_t unpacked_ep = tick_packed >> 42;
    const uint64_t unpacked_tick = tick_packed & 0x3FFFFFFFFFFULL;
    if (unpacked_ep != static_cast<uint64_t>(current_epoch & 0x3FFFFFU) || unpacked_tick == 0) {
        return;
    }
    const uint64_t ep22 = static_cast<uint64_t>(current_epoch & 0x3FFFFFU);
    const uint64_t now_tick = GetTickCount64() & 0x3FFFFFFFFFFULL;
    const uint64_t desired_end = (ep22 << 42) | (now_tick == 0 ? 1ULL : now_tick);
    uint64_t cur_end = session_end_tick_ms_.load(std::memory_order_acquire);
    while (true) {
        const uint64_t unpacked_end_ep = cur_end >> 42;
        const uint64_t unpacked_end_tick = cur_end & 0x3FFFFFFFFFFULL;
        const int32_t ep_diff = modular_epoch_diff<22>(ep22, unpacked_end_ep);
        if (ep_diff < 0 || (ep_diff == 0 && unpacked_end_tick != 0)) {
            break;
        }
        if (session_end_tick_ms_.compare_exchange_weak(
                cur_end, desired_end, std::memory_order_release, std::memory_order_relaxed)) {
            break;
        }
    }
}

void SessionBenchmark::retarget(uint32_t new_pid, CaptureMode mode) {
    std::lock_guard<std::mutex> sum_lock(summary_mutex_);
    std::lock_guard<std::mutex> attr_lock(attribution_mutex_);

    const uint64_t cur_state = target_state_.load(std::memory_order_acquire);
    const uint32_t cur_epoch = benchmark_detail::unpack_epoch(cur_state);
    const uint32_t next_epoch = cur_epoch + 1;
    const uint64_t new_state = benchmark_detail::pack_target_state(new_pid, next_epoch);

    if (new_pid != 0) {
        capture_mode_ = CaptureMode::TARGETED;
    } else if (mode == CaptureMode::WAITING_FOR_PROCESS) {
        capture_mode_ = CaptureMode::WAITING_FOR_PROCESS;
    } else {
        capture_mode_ = CaptureMode::MONITOR_ALL;
    }

    clear_attribution_locked(next_epoch);
    has_live_telemetry_.store(false, std::memory_order_release);
    fg_state_.store(pack_fg_state(next_epoch, true, false), std::memory_order_release);
    dropped_pause_frames_.store(static_cast<uint64_t>(next_epoch & 0xFFFFFFU) << 40, std::memory_order_release);
    session_end_tick_ms_.store(static_cast<uint64_t>(next_epoch & 0x3FFFFFU) << 42, std::memory_order_release);
    epoch_start_head_.store(head_.load(std::memory_order_acquire), std::memory_order_release);
    target_state_.store(new_state, std::memory_order_release);
}

void SessionBenchmark::reset() {
    std::lock_guard<std::mutex> sum_lock(summary_mutex_);
    std::lock_guard<std::mutex> attr_lock(attribution_mutex_);

    const uint64_t cur_state = target_state_.load(std::memory_order_acquire);
    const uint32_t cur_pid = benchmark_detail::unpack_pid(cur_state);
    const uint32_t cur_epoch = benchmark_detail::unpack_epoch(cur_state);
    const uint32_t next_epoch = cur_epoch + 1;
    const uint64_t new_state = benchmark_detail::pack_target_state(cur_pid, next_epoch);

    clear_attribution_locked(next_epoch);
    has_live_telemetry_.store(false, std::memory_order_release);
    fg_state_.store(pack_fg_state(next_epoch, true, false), std::memory_order_release);
    dropped_pause_frames_.store(static_cast<uint64_t>(next_epoch & 0xFFFFFFU) << 40, std::memory_order_release);
    session_end_tick_ms_.store(static_cast<uint64_t>(next_epoch & 0x3FFFFFU) << 42, std::memory_order_release);
    // D-2: Updating epoch_start_head_ before target_state_ guarantees that any producer
    // reading the old epoch and claiming a ticket >= epoch_start_head_ publishes with the old
    // epoch and is safely excluded by the reader's epoch filter. Both reset() and retarget()
    // are serialized under summary_mutex_, eliminating any concurrent reset races.
    epoch_start_head_.store(head_.load(std::memory_order_acquire), std::memory_order_release);
    target_state_.store(new_state, std::memory_order_release);
}

} // namespace stuttometer
