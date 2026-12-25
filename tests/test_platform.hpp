#pragma once

// Portable test helpers: MSVC has no <unistd.h>, getpid/setenv/unsetenv or
// mkdtemp. Linux/macOS keep the native POSIX functions so existing behavior is
// unchanged.

#include <filesystem>
#include <string>

#if defined(_WIN32)
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <direct.h>
#include <process.h>
#else
#include <cstdlib>
#include <unistd.h>
#endif

namespace eugraph::test {

#if defined(_WIN32)
inline int processId() {
    return ::_getpid();
}

inline int setEnv(const char* name, const char* value, int overwrite) {
    if (overwrite == 0 && std::getenv(name) != nullptr)
        return 0;
    return ::_putenv_s(name, value);
}

inline void unsetEnv(const char* name) {
    ::_putenv_s(name, "");
}

inline char* makeTempDirTemplate(char* tmpl) {
    static std::atomic<unsigned long> sequence{0};
    const size_t len = std::strlen(tmpl);
    if (len < 6 || std::strcmp(tmpl + len - 6, "XXXXXX") != 0)
        return nullptr;
    static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    const unsigned long pid = static_cast<unsigned long>(::_getpid());
    for (unsigned long attempt = 0; attempt < 1000; ++attempt) {
        unsigned long value = (pid * 1315423911UL) ^ (sequence.fetch_add(1) + attempt * 2654435761UL + 1);
        for (size_t i = 0; i < 6; ++i) {
            tmpl[len - 6 + i] = kAlphabet[value % (sizeof(kAlphabet) - 1)];
            value /= (sizeof(kAlphabet) - 1);
        }
        if (::_mkdir(tmpl) == 0)
            return tmpl;
        if (errno != EEXIST)
            return nullptr;
    }
    return nullptr;
}
#else
inline int processId() {
    return static_cast<int>(::getpid());
}

inline int setEnv(const char* name, const char* value, int overwrite) {
    return ::setenv(name, value, overwrite);
}

inline void unsetEnv(const char* name) {
    ::unsetenv(name);
}

inline char* makeTempDirTemplate(char* tmpl) {
    return ::mkdtemp(tmpl);
}
#endif

inline std::string tempPath(const std::string& prefix, const std::string& suffix = {}) {
    return (std::filesystem::temp_directory_path() / (prefix + std::to_string(processId()) + suffix)).string();
}

} // namespace eugraph::test
