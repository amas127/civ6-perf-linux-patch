#pragma once

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <chrono>
#include <ctime>
#include <fstream>
#include <mutex>
#endif

namespace civ6perf {

// Thread-safe dual logger: writes timestamped lines to the host's own log file
// and optionally mirrors high-level lines to Civ6DllLoader's HookAPI::Log callback.
class Logger {
public:
    using LoaderLogFn = void (*)(const char* fmt, ...);

#ifdef _WIN32
    void Open(const std::wstring& filePath, LoaderLogFn loaderLog = nullptr) {
        AcquireSRWLockExclusive(&lock_);
        path_ = filePath;
        loaderLog_ = loaderLog;
        ReleaseSRWLockExclusive(&lock_);
    }

    const std::wstring& Path() const { return path_; }
#else
    void Open(const std::string& filePath, LoaderLogFn loaderLog = nullptr) {
        std::lock_guard<std::mutex> guard(lock_);
        path_ = filePath;
        loaderLog_ = loaderLog;
    }

    const std::string& Path() const { return path_; }
#endif

    void SetLoaderLog(LoaderLogFn loaderLog) { loaderLog_ = loaderLog; }

    // Write only to our dedicated log file (used for high-frequency turn/burst metrics).
    void FileLine(const char* fmt, ...) {
        char msg[2048];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
        WriteRawFileLine(msg);
    }

    // Write to BOTH Civ6DllLoader_Loader.log and our dedicated log file.
    void Say(const char* fmt, ...) {
        char msg[1800];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
        if (loaderLog_) loaderLog_("%s", msg);
        WriteRawFileLine(msg);
    }

    void ModuleSay(const char* modName, const char* fmt, ...) {
        char body[1650];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(body, sizeof body, fmt, ap);
        va_end(ap);
        char full[1800];
        snprintf(full, sizeof full, "[%s] %s", modName ? modName : "?", body);
        if (loaderLog_) loaderLog_("%s", full);
        WriteRawFileLine(full);
    }

    void ModuleFileLine(const char* modName, const char* fmt, ...) {
        char body[1850];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(body, sizeof body, fmt, ap);
        va_end(ap);
        char full[2048];
        snprintf(full, sizeof full, "[%s] %s", modName ? modName : "?", body);
        WriteRawFileLine(full);
    }

private:
    void WriteRawFileLine(const char* msg) {
        if (path_.empty()) return;
#ifdef _WIN32
        SYSTEMTIME st;
        GetLocalTime(&st);
        char line[2200];
        const int n = snprintf(line, sizeof line, "[%04u-%02u-%02u %02u:%02u:%02u.%03u] %s\r\n",
                               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                               st.wMilliseconds, msg);
        if (n <= 0) return;
        const DWORD len = static_cast<DWORD>(n < static_cast<int>(sizeof line) ? n : sizeof line - 1);
        AcquireSRWLockExclusive(&lock_);
        HANDLE h = CreateFileW(path_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(h, line, len, &written, nullptr);
            CloseHandle(h);
        }
        ReleaseSRWLockExclusive(&lock_);
#else
        std::lock_guard<std::mutex> guard(lock_);
        std::ofstream out(path_, std::ios::app);
        if (out) out << msg << "\n";
#endif
    }

    LoaderLogFn loaderLog_ = nullptr;
#ifdef _WIN32
    std::wstring path_;
    SRWLOCK lock_ = SRWLOCK_INIT;
#else
    std::string path_;
    std::mutex lock_;
#endif
};

}  // namespace civ6perf
