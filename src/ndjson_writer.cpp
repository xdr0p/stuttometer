#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "stuttometer/ndjson_writer.hpp"
#include "stuttometer/fixed_table.hpp"
#include "stuttometer/privilege_utils.hpp"
#include <system_error>
#include <cstring>
#include <cerrno>
#include <string>
#include <algorithm>
#include <iostream>
#include <limits>

namespace stuttometer {

NdjsonWriter::NdjsonWriter(
    std::FILE* file,
    bool owns_file,
    std::filesystem::path base_path,
    size_t max_bytes,
    size_t max_files,
    size_t ring_capacity,
    std::function<NdjsonMetaSnapshot()> initial_meta_source
)
    : ring_capacity_((ring_capacity >= 2 && (ring_capacity & (ring_capacity - 1)) == 0) ? ring_capacity : DEFAULT_RING_CAPACITY)
    , ring_mask_(ring_capacity_ - 1)
    , file_(file)
    , owns_file_(owns_file)
    , base_path_(std::move(base_path))
    , max_bytes_(max_bytes)
    , max_files_(std::max<size_t>(1, max_files))
    , meta_source_(std::move(initial_meta_source))
{
    try {
        ring_ = std::make_unique<Cell[]>(ring_capacity_);
        for (size_t i = 0; i < ring_capacity_; ++i) {
            ring_[i].sequence.store(i, std::memory_order_relaxed);
        }
        // Emit line-1 meta synchronously BEFORE launching worker_thread_ (A-20)
        if (meta_source_) {
            try {
                emit_meta_line();
            } catch (const std::exception& ex) {
                io_errors_.fetch_add(1, std::memory_order_relaxed);
                if (!io_error_logged_.exchange(true, std::memory_order_relaxed)) {
                    std::cerr << "[NDJSON] Error: Exception in initial emit_meta_line: " << ex.what() << "\n";
                }
            } catch (...) {
                io_errors_.fetch_add(1, std::memory_order_relaxed);
                if (!io_error_logged_.exchange(true, std::memory_order_relaxed)) {
                    std::cerr << "[NDJSON] Error: Unknown exception in initial emit_meta_line.\n";
                }
            }
        }
        worker_thread_ = std::thread(&NdjsonWriter::worker_loop, this);
    } catch (...) {
        file_ = nullptr;
        throw;
    }
}

std::unique_ptr<NdjsonWriter> NdjsonWriter::create_for_file(
    const std::filesystem::path& base_path,
    size_t max_bytes_per_file,
    size_t max_files,
    size_t ring_capacity,
    std::function<NdjsonMetaSnapshot()> initial_meta_source
) {
    if (base_path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(base_path.parent_path(), ec);
    }
#if defined(_WIN32)
    std::FILE* f = _wfopen(base_path.c_str(), L"wb");
#else
    std::FILE* f = std::fopen(base_path.string().c_str(), "wb");
#endif
    if (!f) return nullptr;
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file_guard(f, &std::fclose);
    (void)std::setvbuf(file_guard.get(), nullptr, _IOFBF, 256 * 1024);
    auto writer = std::unique_ptr<NdjsonWriter>(
        new NdjsonWriter(file_guard.get(), true, base_path, max_bytes_per_file, max_files, ring_capacity, std::move(initial_meta_source)));
    file_guard.release();
    return writer;
}

std::unique_ptr<NdjsonWriter> NdjsonWriter::create_for_stream(
    std::FILE* stream,
    size_t ring_capacity,
    std::function<NdjsonMetaSnapshot()> initial_meta_source
) {
    if (!stream) return nullptr;
    return std::unique_ptr<NdjsonWriter>(new NdjsonWriter(stream, false, {}, 0, 0, ring_capacity, std::move(initial_meta_source)));
}

NdjsonWriter::~NdjsonWriter() {
    stop();
}

void NdjsonWriter::stop() noexcept {
    std::lock_guard<std::mutex> stop_lock(stop_mutex_);
    bool expected_stopped = false;
    if (stopped_.compare_exchange_strong(expected_stopped, true, std::memory_order_release)) {
        {
            std::lock_guard<std::mutex> lock(pause_mutex_);
            running_.store(false, std::memory_order_release);
            resume_cv_.notify_all();
            pause_cv_.notify_all();
        }
        if (worker_thread_.joinable()) {
            worker_thread_.join();
        }
        if (file_) {
            if (std::fflush(file_) != 0) {
                record_io_error("fflush");
            }
            if (owns_file_) {
                if (std::fclose(file_) != 0) {
                    record_io_error("fclose");
                }
            }
            file_ = nullptr;
        }
    }
}

void NdjsonWriter::set_meta_source(std::function<NdjsonMetaSnapshot()> source) {
    bool has_source = false;
    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        meta_source_ = std::move(source);
        has_source = static_cast<bool>(meta_source_);
    }
    if (has_source) {
        std::lock_guard<std::mutex> pause_lock(pause_mutex_);
        meta_resync_pending_.store(true, std::memory_order_release);
        resume_cv_.notify_all();
    }
}

void NdjsonWriter::record_io_error(const char* op) noexcept {
    io_errors_.fetch_add(1, std::memory_order_relaxed);
    if (!io_error_logged_.exchange(true, std::memory_order_relaxed)) {
        std::cerr << "[NDJSON] Error: " << op << " failed (errno=" << errno << "): "
                  << std::strerror(errno) << "\n";
    }
}

void NdjsonWriter::record_io_error(const char* op, const std::error_code& ec) noexcept {
    io_errors_.fetch_add(1, std::memory_order_relaxed);
    if (!io_error_logged_.exchange(true, std::memory_order_relaxed)) {
        std::cerr << "[NDJSON] Error: " << op << " failed (code=" << ec.value() << "): "
                  << ec.message() << "\n";
    }
}

bool NdjsonWriter::write_checked(const char* data, size_t len) noexcept {
    if (!file_) return false;
    const size_t written = std::fwrite(data, 1, len, file_);
    if (written != len) {
        record_io_error("fwrite");
        return false;
    }
    return true;
}

void NdjsonWriter::notify_resync() noexcept {
    std::lock_guard<std::mutex> lock(pause_mutex_);
    meta_resync_pending_.store(true, std::memory_order_release);
    resume_cv_.notify_all();
}

void NdjsonWriter::emit_meta_line() {
    if (!file_) return;

    NdjsonMetaSnapshot snap{};
    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        if (!meta_source_) return;
        snap = meta_source_();
    }

    char buf[256];
    int len = std::snprintf(buf, sizeof(buf),
        "{\"v\":%u,\"type\":\"meta\",\"time_domain\":\"qpc\",\"qpc_freq\":%llu,\"sync_utc\":%llu,\"sync_qpc\":%llu}\n",
        NDJSON_LINE_SCHEMA_VERSION,
        static_cast<unsigned long long>(snap.qpc_freq),
        static_cast<unsigned long long>(snap.sync_utc),
        static_cast<unsigned long long>(snap.sync_qpc)
    );
    if (len > 0 && static_cast<size_t>(len) < sizeof(buf)) {
        if (write_checked(buf, static_cast<size_t>(len))) {
            current_file_bytes_ += static_cast<size_t>(len);
        }
    }
}

void NdjsonWriter::pause_worker_for_test() noexcept {
    std::unique_lock<std::mutex> lock(pause_mutex_);
    test_paused_.store(true, std::memory_order_release);
    resume_cv_.notify_all();
    pause_cv_.wait(lock, [this]() {
        return worker_is_paused_.load(std::memory_order_acquire) ||
               !running_.load(std::memory_order_acquire);
    });
}

void NdjsonWriter::resume_worker_for_test() noexcept {
    std::lock_guard<std::mutex> lock(pause_mutex_);
    test_paused_.store(false, std::memory_order_release);
    resume_cv_.notify_all();
}

bool NdjsonWriter::push(const EtwEventRecord& record) noexcept {
    if (stopped_.load(std::memory_order_acquire)) return false;

    size_t pos = enqueue_pos_.load(std::memory_order_relaxed);
    for (;;) {
        Cell& cell = ring_[pos & ring_mask_];
        size_t seq = cell.sequence.load(std::memory_order_acquire);
        intptr_t dif = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos);
        if (dif == 0) {
            if (enqueue_pos_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                cell.record = record;
                cell.sequence.store(pos + 1, std::memory_order_release);
                return true;
            }
        } else if (dif < 0) {
            dropped_records_.fetch_add(1, std::memory_order_relaxed);
            return false;
        } else {
            pos = enqueue_pos_.load(std::memory_order_relaxed);
        }
    }
}

void NdjsonWriter::rotate_files() {
    if (!owns_file_ || !file_) return;
    if (std::fflush(file_) != 0) {
        record_io_error("fflush");
    }
    if (std::fclose(file_) != 0) {
        record_io_error("fclose");
    }
    file_ = nullptr;

    auto make_rotated_path = [this](size_t idx) -> std::filesystem::path {
        std::filesystem::path p(base_path_);
#if defined(_WIN32)
        p.concat(L"." + std::to_wstring(idx));
#else
        p.concat("." + std::to_string(idx));
#endif
        return p;
    };

    auto format_base_path_utf8 = [this]() -> std::string {
#if defined(_WIN32)
        return utf16_to_utf8(base_path_.native());
#else
        return base_path_.string();
#endif
    };

    try {
        bool base_rename_failed = false;
        std::error_code ec;
        if (max_files_ == 1) {
            // Truncate active file - will be reopened below
        } else if (max_files_ > 1) {
            // Delete oldest rotated file if it exists: base.(max_files - 1)
            const std::filesystem::path oldest = make_rotated_path(max_files_ - 1);
            if (std::filesystem::exists(oldest, ec) && !ec) {
                std::filesystem::remove(oldest, ec);
                if (ec) {
                    base_rename_failed = true;
                    record_io_error("remove", ec);
                }
            } else if (ec) {
                base_rename_failed = true;
                record_io_error("exists", ec);
            }

            // Rename base.i -> base.(i+1) for i = max_files - 2 down to 1
            for (size_t i = max_files_ - 2; !base_rename_failed && i >= 1; --i) {
                std::filesystem::path src = make_rotated_path(i);
                std::filesystem::path dst = make_rotated_path(i + 1);
                ec.clear();
                if (std::filesystem::exists(src, ec) && !ec) {
                    std::filesystem::rename(src, dst, ec);
                    if (ec) {
                        base_rename_failed = true;
                        record_io_error("rename", ec);
                    }
                } else if (ec) {
                    base_rename_failed = true;
                    record_io_error("exists", ec);
                }
            }

            // Rename base -> base.1
            if (!base_rename_failed) {
                ec.clear();
                if (std::filesystem::exists(base_path_, ec) && !ec) {
                    std::filesystem::rename(base_path_, make_rotated_path(1), ec);
                    if (ec) {
                        base_rename_failed = true;
                        record_io_error("rename", ec);
                    }
                } else if (ec) {
                    base_rename_failed = true;
                    record_io_error("exists", ec);
                }
            }
        }

        if (base_rename_failed) {
            std::error_code sz_ec;
            const auto actual_size = std::filesystem::file_size(base_path_, sz_ec);
            const uint64_t size_cap = (max_bytes_ <= (std::numeric_limits<uint64_t>::max)() / 2)
                ? static_cast<uint64_t>(max_bytes_) * 2ULL
                : (std::numeric_limits<uint64_t>::max)();
            if (!sz_ec && actual_size < size_cap) {
#if defined(_WIN32)
                file_ = _wfopen(base_path_.c_str(), L"ab");
#else
                file_ = std::fopen(base_path_.string().c_str(), "ab");
#endif
                if (!file_) {
                    io_errors_.fetch_add(1, std::memory_order_relaxed);
                    if (!rotation_error_logged_.exchange(true, std::memory_order_relaxed)) {
                        std::cerr << "[NDJSON] Error: Failed to reopen file in append mode after rotation failure: "
                                  << format_base_path_utf8() << "\n";
                    }
                } else {
                    (void)std::setvbuf(file_, nullptr, _IOFBF, 256 * 1024);
                    // Preserve actual_size on "ab" fallback so 2 * max_bytes_ cap is enforced accurately (A-49)
                    current_file_bytes_ = (actual_size <= static_cast<uint64_t>((std::numeric_limits<size_t>::max)()))
                        ? static_cast<size_t>(actual_size)
                        : (std::numeric_limits<size_t>::max)();
                }
            } else {
                if (!rotation_error_logged_.exchange(true, std::memory_order_relaxed)) {
                    std::cerr << "[NDJSON] Error: Rotation rename persistently failed for " << format_base_path_utf8()
                              << "; leaving file closed to prevent unbounded growth.\n";
                }
                current_file_bytes_ = 0;
            }
            return;
        }

        // Reopen base_path_
#if defined(_WIN32)
        file_ = _wfopen(base_path_.c_str(), L"wb");
#else
        file_ = std::fopen(base_path_.string().c_str(), "wb");
#endif
        if (!file_) {
            io_errors_.fetch_add(1, std::memory_order_relaxed);
            if (!rotation_error_logged_.exchange(true, std::memory_order_relaxed)) {
                std::cerr << "[NDJSON] Error: Failed to reopen file after rotation: " << format_base_path_utf8() << "\n";
            }
        } else {
            (void)std::setvbuf(file_, nullptr, _IOFBF, 256 * 1024);
        }
        current_file_bytes_ = 0;
        if (file_) {
            emit_meta_line();
        }
    } catch (const std::exception& ex) {
        io_errors_.fetch_add(1, std::memory_order_relaxed);
        if (!rotate_exception_logged_.exchange(true, std::memory_order_relaxed)) {
            std::cerr << "[NDJSON] Error: Exception during file rotation (" << format_base_path_utf8()
                      << "): " << ex.what() << "\n";
        }
        // Never reopen "wb" if rename did not occur (A-49): leave file closed on exception.
    } catch (...) {
        io_errors_.fetch_add(1, std::memory_order_relaxed);
        if (!rotate_exception_logged_.exchange(true, std::memory_order_relaxed)) {
            std::cerr << "[NDJSON] Error: Unknown exception during file rotation (" << format_base_path_utf8()
                      << ").\n";
        }
    }
}

void NdjsonWriter::worker_loop() {
    size_t idle_spins = 0;
    while (running_.load(std::memory_order_acquire) ||
           enqueue_pos_.load(std::memory_order_relaxed) != dequeue_pos_.load(std::memory_order_relaxed) ||
           meta_resync_pending_.load(std::memory_order_acquire)) {
        if (test_paused_.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lock(pause_mutex_);
            worker_is_paused_.store(true, std::memory_order_release);
            pause_cv_.notify_all();

            resume_cv_.wait(lock, [this]() {
                return !test_paused_.load(std::memory_order_acquire) ||
                       !running_.load(std::memory_order_acquire);
            });
            worker_is_paused_.store(false, std::memory_order_release);
        }

        if (meta_resync_pending_.exchange(false, std::memory_order_acquire)) {
            try {
                emit_meta_line();
            } catch (const std::exception& ex) {
                io_errors_.fetch_add(1, std::memory_order_relaxed);
                if (!io_error_logged_.exchange(true, std::memory_order_relaxed)) {
                    std::cerr << "[NDJSON] Error: Exception in emit_meta_line: " << ex.what() << "\n";
                }
            } catch (...) {
                io_errors_.fetch_add(1, std::memory_order_relaxed);
                if (!io_error_logged_.exchange(true, std::memory_order_relaxed)) {
                    std::cerr << "[NDJSON] Error: Unknown exception in emit_meta_line.\n";
                }
            }
        }

        size_t pos = dequeue_pos_.load(std::memory_order_relaxed);
        Cell& cell = ring_[pos & ring_mask_];
        size_t seq = cell.sequence.load(std::memory_order_acquire);
        intptr_t dif = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos + 1);

        if (dif == 0) {
            idle_spins = 0;
            if (dequeue_pos_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                EtwEventRecord rec = cell.record;
                cell.sequence.store(pos + ring_mask_ + 1, std::memory_order_release);

                // Re-check meta_resync_pending_ immediately before writing each dequeued record (A-20)
                if (meta_resync_pending_.exchange(false, std::memory_order_acquire)) {
                    try {
                        emit_meta_line();
                    } catch (const std::exception& ex) {
                        io_errors_.fetch_add(1, std::memory_order_relaxed);
                        if (!io_error_logged_.exchange(true, std::memory_order_relaxed)) {
                            std::cerr << "[NDJSON] Error: Exception in emit_meta_line: " << ex.what() << "\n";
                        }
                    } catch (...) {
                        io_errors_.fetch_add(1, std::memory_order_relaxed);
                        if (!io_error_logged_.exchange(true, std::memory_order_relaxed)) {
                            std::cerr << "[NDJSON] Error: Unknown exception in emit_meta_line.\n";
                        }
                    }
                }

                const std::string_view cat_sv = category_to_string(static_cast<EventCategory>(rec.category));
                uint64_t payload_u64 = 0;
                std::memcpy(&payload_u64, &rec.payload, sizeof(payload_u64));
                char buf[1024];
                int len = std::snprintf(buf, sizeof(buf),
                    "{\"v\":%u,\"ts_qpc\":%llu,\"cat\":\"%.*s\",\"id\":%u,\"op\":%u,\"pid\":%u,\"tid\":%u,\"cpu\":%u,\"dur_us\":%u,\"aux\":%llu,\"flags\":%u,\"p\":%llu}\n",
                    NDJSON_LINE_SCHEMA_VERSION,
                    static_cast<unsigned long long>(rec.qpc_timestamp),
                    static_cast<int>(cat_sv.size()), cat_sv.data(),
                    static_cast<unsigned int>(rec.event_id),
                    static_cast<unsigned int>(rec.opcode),
                    static_cast<unsigned int>(rec.pid),
                    static_cast<unsigned int>(rec.tid),
                    static_cast<unsigned int>(rec.cpu_index),
                    static_cast<unsigned int>(rec.duration_us),
                    static_cast<unsigned long long>(rec.auxiliary_data),
                    static_cast<unsigned int>(rec.flags),
                    static_cast<unsigned long long>(payload_u64)
                );

                if (len <= 0 || static_cast<size_t>(len) >= sizeof(buf) || file_ == nullptr) {
                    dropped_records_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    if (owns_file_ && max_bytes_ > 0 && current_file_bytes_ + static_cast<size_t>(len) > max_bytes_) {
                        rotate_files();
                    }
                    if (file_) {
                        if (write_checked(buf, static_cast<size_t>(len))) {
                            current_file_bytes_ += static_cast<size_t>(len);
                            written_records_.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            dropped_records_.fetch_add(1, std::memory_order_relaxed);
                        }
                    } else {
                        dropped_records_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        } else if (dif < 0) {
            if (!running_.load(std::memory_order_acquire) &&
                enqueue_pos_.load(std::memory_order_relaxed) == dequeue_pos_.load(std::memory_order_relaxed) &&
                !meta_resync_pending_.load(std::memory_order_acquire)) {
                break;
            }
            if (idle_spins < 64) {
                cpu_pause();
                ++idle_spins;
            } else if (idle_spins < 128) {
                std::this_thread::yield();
                ++idle_spins;
            } else {
                std::unique_lock<std::mutex> lock(pause_mutex_);
                resume_cv_.wait_for(lock, std::chrono::milliseconds(2), [this]() {
                    return test_paused_.load(std::memory_order_acquire) ||
                           !running_.load(std::memory_order_acquire) ||
                           meta_resync_pending_.load(std::memory_order_acquire);
                });
            }
        }
    }
}

} // namespace stuttometer
