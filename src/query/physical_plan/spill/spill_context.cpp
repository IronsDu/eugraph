#include "query/physical_plan/spill/spill_context.hpp"

#include "common/types/query_error.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <limits>
#include <sstream>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#if defined(_WIN32)
#include <io.h>
#include <process.h>
#else
#include <unistd.h>
#endif

namespace eugraph {
namespace compute {

namespace {

std::atomic<uint64_t> g_spill_query_sequence{0};

std::string ioError(const char* operation, const std::string& path) {
    std::ostringstream message;
    message << "SpillIoError: " << operation << " '" << path << "' failed: " << std::strerror(errno);
    return message.str();
}

void writeAll(int fd, std::string_view data) {
    size_t written = 0;
    while (written < data.size()) {
#if defined(_WIN32)
        const unsigned int chunk = static_cast<unsigned int>(
            std::min<size_t>(data.size() - written, std::numeric_limits<unsigned int>::max()));
        const int result = ::_write(fd, data.data() + written, chunk);
#else
        const ssize_t result = ::write(fd, data.data() + written, data.size() - written);
#endif
        if (result < 0) {
            if (errno == EINTR)
                continue;
            throw QueryException(QueryErrorKind::ExecutionFailed, ioError("write", "spill file"));
        }
        if (result == 0)
            throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: short write to spill file");
        written += static_cast<size_t>(result);
    }
}

std::string readUpTo(int fd, uint64_t offset, size_t max_bytes) {
    std::string result(max_bytes, '\0');
    size_t done = 0;
    while (done < max_bytes) {
#if defined(_WIN32)
        if (::_lseeki64(fd, static_cast<__int64>(offset + done), SEEK_SET) < 0)
            throw QueryException(QueryErrorKind::ExecutionFailed, ioError("seek", "spill file"));
        const unsigned int chunk =
            static_cast<unsigned int>(std::min<size_t>(max_bytes - done, std::numeric_limits<unsigned int>::max()));
        const int count = ::_read(fd, result.data() + done, chunk);
#else
        const ssize_t count = ::pread(fd, result.data() + done, max_bytes - done, static_cast<off_t>(offset + done));
#endif
        if (count < 0) {
            if (errno == EINTR)
                continue;
            throw QueryException(QueryErrorKind::ExecutionFailed, ioError("read", "spill file"));
        }
        if (count == 0)
            break;
        done += static_cast<size_t>(count);
    }
    result.resize(done);
    return result;
}

uint64_t currentProcessId() {
#if defined(_WIN32)
    return static_cast<uint64_t>(::_getpid());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

} // namespace

SpillFile::SpillFile(std::shared_ptr<SpillContext> owner, std::string path, int fd)
    : owner_(std::move(owner)), path_(std::move(path)), fd_(fd) {}

SpillFile::~SpillFile() {
    if (owner_)
        owner_->releaseBytes(size_);
    if (fd_ >= 0) {
#if defined(_WIN32)
        ::_close(fd_);
#else
        ::close(fd_);
#endif
    }
    if (!path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }
}

SpillContext::SpillContext(std::string root_dir, uint64_t max_bytes, IoScheduler* io_scheduler)
    : root_dir_(std::move(root_dir)), max_bytes_(max_bytes), io_scheduler_(io_scheduler) {
    const uint64_t sequence = g_spill_query_sequence.fetch_add(1, std::memory_order_relaxed);
    query_directory_ = (std::filesystem::path(root_dir_) /
                        ("q-" + std::to_string(currentProcessId()) + "-" + std::to_string(sequence)))
                           .string();
}

SpillContext::~SpillContext() {
    if (directory_created_) {
        std::error_code ec;
        std::filesystem::remove_all(query_directory_, ec);
    }
}

void SpillContext::ensureDirectory() {
    if (directory_created_)
        return;
    std::error_code ec;
    std::filesystem::create_directories(query_directory_, ec);
    if (ec) {
        throw QueryException(QueryErrorKind::ExecutionFailed,
                             "SpillIoError: cannot create spill directory '" + query_directory_ + "': " + ec.message());
    }
    directory_created_ = true;
}

void SpillContext::checkQuota(uint64_t additional_bytes) const {
    if (max_bytes_ == 0)
        return;
    if (current_bytes_ > max_bytes_ || additional_bytes > max_bytes_ - current_bytes_) {
        std::ostringstream message;
        message << "MemoryLimitExceeded: spill temporary files would exceed " << max_bytes_ << " bytes (current "
                << current_bytes_ << ", requested " << additional_bytes << ")";
        throw QueryException(QueryErrorKind::ExecutionFailed, message.str());
    }
}

void SpillContext::releaseBytes(uint64_t bytes) noexcept {
    current_bytes_ = bytes < current_bytes_ ? current_bytes_ - bytes : 0;
}

std::shared_ptr<SpillFile> SpillContext::createFile(std::string_view prefix) {
    ensureDirectory();
    const uint64_t id = next_file_id_++;
    const std::filesystem::path path =
        std::filesystem::path(query_directory_) / (std::string(prefix) + "-" + std::to_string(id) + ".bin");
    const std::string path_string = path.string();
#if defined(_WIN32)
    const int fd = ::_wopen(path.c_str(), _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY | _O_APPEND, _S_IREAD | _S_IWRITE);
#else
    const int fd = ::open(path_string.c_str(), O_RDWR | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR);
#endif
    if (fd < 0)
        throw QueryException(QueryErrorKind::ExecutionFailed, ioError("open", path_string));
    ++files_created_;
    return std::shared_ptr<SpillFile>(new SpillFile(shared_from_this(), path_string, fd));
}

folly::coro::Task<void> SpillContext::append(SpillFile& file, std::string data) {
    if (data.empty())
        co_return;
    const uint64_t bytes = data.size();
    checkQuota(bytes);
    const int fd = file.fd_;
    // The lock (Windows CRT descriptors share one file pointer) must be acquired
    // and released inside one synchronous callable on the IO worker: holding it
    // across co_await could release it on a different compute thread.
    auto write_batch = [&file, fd, payload = std::move(data)]() mutable {
#if defined(_WIN32)
        std::lock_guard<std::mutex> lock(file.io_mutex_);
#endif
        writeAll(fd, payload);
    };
    if (io_scheduler_ != nullptr) {
        co_await io_scheduler_->dispatchVoidOnIoPool(std::move(write_batch));
    } else {
        write_batch();
    }
    file.size_ += bytes;
    current_bytes_ += bytes;
    total_written_bytes_ += bytes;
    if (current_bytes_ > peak_bytes_)
        peak_bytes_ = current_bytes_;
}

folly::coro::Task<std::string> SpillContext::readAt(const SpillFile& file, uint64_t offset, size_t max_bytes) {
    if (max_bytes == 0)
        co_return std::string{};
    const int fd = file.fd_;
    auto read_batch = [&file, fd, offset, max_bytes]() {
#if defined(_WIN32)
        std::lock_guard<std::mutex> lock(file.io_mutex_);
#endif
        return readUpTo(fd, offset, max_bytes);
    };
    std::string result;
    if (io_scheduler_ != nullptr) {
        result = co_await io_scheduler_->dispatchOnIoPool(std::move(read_batch));
    } else {
        result = read_batch();
    }
    total_read_bytes_ += result.size();
    co_return result;
}

SpillCleanupStats cleanupStaleSpillDirectories(const std::string& root_dir) {
    SpillCleanupStats stats;
    if (root_dir.empty())
        return stats;
    std::error_code ec;
    if (!std::filesystem::exists(root_dir, ec)) {
        if (ec)
            stats.failed_entries = 1;
        return stats;
    }
    if (!std::filesystem::is_directory(root_dir, ec) || ec) {
        stats.failed_entries = 1;
        return stats;
    }

    std::vector<std::filesystem::path> candidates;
    std::filesystem::directory_iterator it(root_dir, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) {
        stats.failed_entries = 1;
        return stats;
    }
    const std::filesystem::directory_iterator end;
    while (it != end) {
        const auto& entry = *it;
        const std::string name = entry.path().filename().string();
        if (name.rfind("q-", 0) == 0) {
            std::error_code status_ec;
            const auto status = entry.symlink_status(status_ec);
            if (status_ec)
                ++stats.failed_entries;
            else if (std::filesystem::is_directory(status))
                candidates.push_back(entry.path());
        }
        it.increment(ec);
        if (ec) {
            ++stats.failed_entries;
            break;
        }
    }

    for (const auto& path : candidates) {
        std::error_code remove_ec;
        std::filesystem::remove_all(path, remove_ec);
        if (remove_ec)
            ++stats.failed_entries;
        else
            ++stats.removed_directories;
    }
    return stats;
}

} // namespace compute
} // namespace eugraph
