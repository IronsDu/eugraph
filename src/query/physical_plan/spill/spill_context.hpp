#pragma once

#include "storage/io_scheduler.hpp"

#include <folly/coro/Task.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#if defined(_WIN32)
#include <mutex>
#endif

namespace eugraph {
namespace compute {

class SpillFile;
class SpillContext;

/// A temporary file owned by one statement. Closing the file removes it and
/// releases its bytes from the statement's spill quota.
class SpillFile {
public:
    ~SpillFile();

    SpillFile(const SpillFile&) = delete;
    SpillFile& operator=(const SpillFile&) = delete;

    int fd() const noexcept {
        return fd_;
    }
    const std::string& path() const noexcept {
        return path_;
    }
    uint64_t size() const noexcept {
        return size_;
    }

private:
    friend class SpillContext;
    SpillFile(std::shared_ptr<SpillContext> owner, std::string path, int fd);

    std::shared_ptr<SpillContext> owner_;
    std::string path_;
    int fd_ = -1;
    uint64_t size_ = 0;
#if defined(_WIN32)
    // CRT file descriptors share one file pointer; serialize append/readAt so
    // positioned reads cannot race with writes on Windows.
    mutable std::mutex io_mutex_;
#endif
};

struct SpillCleanupStats {
    uint64_t removed_directories = 0;
    uint64_t failed_entries = 0;
};

/// Startup cleanup of statement directories left behind by an interrupted
/// server. Only direct children named `q-*` that are real directories (not
/// symlinks) are removed; other entries are left untouched.
SpillCleanupStats cleanupStaleSpillDirectories(const std::string& root_dir);

/// Per-statement spill directory, file registry, quota and IO routing.
///
/// The directory is created lazily on the first file. All writes/reads go
/// through IoScheduler's IO pool so a spill never blocks a compute worker.
/// Current total file bytes (not cumulative IO) are charged against max_bytes_;
/// 0 means no per-statement quota.
class SpillContext : public std::enable_shared_from_this<SpillContext> {
public:
    SpillContext(std::string root_dir, uint64_t max_bytes, IoScheduler* io_scheduler);
    ~SpillContext();

    SpillContext(const SpillContext&) = delete;
    SpillContext& operator=(const SpillContext&) = delete;

    std::shared_ptr<SpillFile> createFile(std::string_view prefix);
    folly::coro::Task<void> append(SpillFile& file, std::string data);
    folly::coro::Task<std::string> readAt(const SpillFile& file, uint64_t offset, size_t max_bytes);

    uint64_t peakBytes() const noexcept {
        return peak_bytes_;
    }
    uint64_t totalWrittenBytes() const noexcept {
        return total_written_bytes_;
    }
    uint64_t totalReadBytes() const noexcept {
        return total_read_bytes_;
    }
    uint64_t filesCreated() const noexcept {
        return files_created_;
    }
    uint64_t currentBytes() const noexcept {
        return current_bytes_;
    }
    uint64_t maxBytes() const noexcept {
        return max_bytes_;
    }
    const std::string& queryDirectory() const noexcept {
        return query_directory_;
    }

private:
    friend class SpillFile;

    void ensureDirectory();
    void checkQuota(uint64_t additional_bytes) const;
    void releaseBytes(uint64_t bytes) noexcept;

    std::string root_dir_;
    std::string query_directory_;
    uint64_t max_bytes_ = 0;
    IoScheduler* io_scheduler_ = nullptr;
    bool directory_created_ = false;
    uint64_t current_bytes_ = 0;
    uint64_t peak_bytes_ = 0;
    uint64_t total_written_bytes_ = 0;
    uint64_t total_read_bytes_ = 0;
    uint64_t files_created_ = 0;
    uint64_t next_file_id_ = 0;
};

} // namespace compute
} // namespace eugraph
