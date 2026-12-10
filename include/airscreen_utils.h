#ifndef AIRSCREEN_UTILS_H
#define AIRSCREEN_UTILS_H

#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string>
#include <mutex>
#include <chrono>
#include <atomic>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <share.h>
#endif

namespace airscreen::util {

// High-resolution microsecond timestamp (QueryPerformanceCounter on Windows, steady_clock elsewhere)
inline uint64_t NowMicros() noexcept {
#ifdef _WIN32
    static LARGE_INTEGER freq = []() {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return static_cast<uint64_t>((counter.QuadPart * 1000000ULL) / freq.QuadPart);
#else
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
#endif
}

inline uint64_t NowMillis() noexcept {
    return NowMicros() / 1000ULL;
}

// Fast 32-bit FNV-1a hash for hardware cursor bitmap deduplication
inline uint32_t HashFnv1a32(const void* data, size_t len) noexcept {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    uint32_t hash = 0x811c9dc5u;
    for (size_t i = 0; i < len; ++i) {
        hash ^= bytes[i];
        hash *= 0x01000193u;
    }
    return hash;
}

// Thread-safe structured logger
class Logger {
public:
    static Logger& Instance() {
        static Logger instance;
        return instance;
    }

    void SetLogFile(const std::string& path) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_file) {
            fclose(m_file);
            m_file = nullptr;
        }
        if (!path.empty()) {
#ifdef _WIN32
            // Two things matter here. First, the path arrives as UTF-8, which fopen() cannot
            // resolve when the user profile contains non-ASCII characters - widen it and use
            // _wfopen. Second, open with read sharing so the user (and support) can tail the
            // log while the app is still running; an exclusive handle made that impossible.
            const int wideLen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
            if (wideLen > 0) {
                std::wstring widePath(static_cast<size_t>(wideLen), L'\0');
                MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &widePath[0], wideLen);
                m_file = _wfsopen(widePath.c_str(), L"a", _SH_DENYWR);
            }
#else
            m_file = fopen(path.c_str(), "a");
#endif
        }
    }

    void Log(const char* level, const char* module, const char* fmt, ...) {
        char buf[2048];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);

        uint64_t ms = NowMillis();
        std::lock_guard<std::mutex> lock(m_mutex);
        fprintf(stderr, "[%llu ms][%s][%s] %s\n",
                static_cast<unsigned long long>(ms), level, module, buf);
        if (m_file) {
            fprintf(m_file, "[%llu ms][%s][%s] %s\n",
                    static_cast<unsigned long long>(ms), level, module, buf);
            fflush(m_file);
        }
#ifdef _WIN32
        char dbg[2200];
        snprintf(dbg, sizeof(dbg), "[AirScreen][%s][%s] %s\n", level, module, buf);
        OutputDebugStringA(dbg);
#endif
    }

    ~Logger() {
        if (m_file) {
            fclose(m_file);
        }
    }

private:
    Logger() = default;
    std::mutex m_mutex;
    FILE* m_file = nullptr;
};

#define AS_LOG_INFO(mod, fmt, ...)  ::airscreen::util::Logger::Instance().Log("INFO",  mod, fmt, ##__VA_ARGS__)
#define AS_LOG_WARN(mod, fmt, ...)  ::airscreen::util::Logger::Instance().Log("WARN",  mod, fmt, ##__VA_ARGS__)
#define AS_LOG_ERROR(mod, fmt, ...) ::airscreen::util::Logger::Instance().Log("ERROR", mod, fmt, ##__VA_ARGS__)

#ifdef _WIN32
// Runtime OS build check (Windows 10 RTM Build 10240+ / 1607 14393+ / Windows 11 22000+)
inline uint32_t GetWindowsBuildNumber() noexcept {
    typedef LONG(WINAPI* RtlGetVersionPtr)(PRTL_OSVERSIONINFOW);
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (hNtdll) {
        auto pRtlGetVersion = reinterpret_cast<RtlGetVersionPtr>(
            GetProcAddress(hNtdll, "RtlGetVersion"));
        if (pRtlGetVersion) {
            RTL_OSVERSIONINFOW osvi = {};
            osvi.dwOSVersionInfoSize = sizeof(osvi);
            if (pRtlGetVersion(&osvi) == 0) {
                return osvi.dwBuildNumber;
            }
        }
    }
    return 17763;
}

inline std::wstring Utf8ToWide(const std::string& str) {
    if (str.empty()) return std::wstring();
    int sz = MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), nullptr, 0);
    std::wstring res(sz, 0);
    MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), res.data(), sz);
    return res;
}

inline std::string WideToUtf8(const std::wstring& wstr) {
    if (wstr.empty()) return std::string();
    int sz = WideCharToMultiByte(CP_UTF8, 0, wstr.data(), static_cast<int>(wstr.size()), nullptr, 0, nullptr, nullptr);
    std::string res(sz, 0);
    WideCharToMultiByte(CP_UTF8, 0, wstr.data(), static_cast<int>(wstr.size()), res.data(), sz, nullptr, nullptr);
    return res;
}
#endif

} // namespace airscreen::util

#endif // AIRSCREEN_UTILS_H
