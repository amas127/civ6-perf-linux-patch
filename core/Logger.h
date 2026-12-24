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
#include <fstream>
#include <mutex>
#endif

namespace civ6perf {

// Thread-safe dual logger with a persistent open file handle:
// - Eliminates per-line CreateFileW/CloseHandle wineserver IPC under Proton.
// - Opens WITHOUT FILE_SHARE_DELETE on Windows so Civ 6's early-boot log cleanup
//   cannot delete Civ6PerfLinux_Global.log between Stage A and main().
class Logger {
public:
    using LoaderLogFn = void (*)(const char* fmt, ...);

    ~Logger() { Close(); }

#ifdef _WIN32
    void Open(const std::wstring& filePath, LoaderLogFn loaderLog = nullptr, bool truncate = false) {
        AcquireSRWLockExclusive(&lock_);
        CloseLocked();
        path_ = filePath;
        loaderLog_ = loaderLog;
        if (!path_.empty()) {
            EnsureParentDir(path_);
            const DWORD disp = truncate ? CREATE_ALWAYS : OPEN_ALWAYS;
            const DWORD access = truncate ? GENERIC_WRITE : FILE_APPEND_DATA;
            hFile_ = CreateFileW(path_.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile_ != INVALID_HANDLE_VALUE && !truncate) {
                SetFilePointer(hFile_, 0, nullptr, FILE_END);
            }
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    void Close() {
        AcquireSRWLockExclusive(&lock_);
        CloseLocked();
        ReleaseSRWLockExclusive(&lock_);
    }

    const std::wstring& Path() const { return path_; }
#else
    void Open(const std::string& filePath, LoaderLogFn loaderLog = nullptr, bool truncate = false) {
        std::lock_guard<std::mutex> guard(lock_);
        if (file_.is_open()) file_.close();
        path_ = filePath;
        loaderLog_ = loaderLog;
        if (!path_.empty()) {
            const auto mode = std::ios::out | (truncate ? std::ios::trunc : std::ios::app);
            file_.open(path_, mode);
        }
    }

    void Close() {
        std::lock_guard<std::mutex> guard(lock_);
        if (file_.is_open()) file_.close();
    }

    const std::string& Path() const { return path_; }
#endif

    void SetLoaderLog(LoaderLogFn loaderLog) { loaderLog_ = loaderLog; }

    void FileLine(const char* fmt, ...) {
        char msg[2048];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
        WriteRawFileLine(msg);
    }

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
#ifdef _WIN32
    static void EnsureParentDir(const std::wstring& filePath) {
        const size_t slash = filePath.find_last_of(L"\\/");
        if (slash == std::wstring::npos || slash == 0) return;
        std::wstring dir = filePath.substr(0, slash);
        if (GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES) return;
        for (size_t i = 3; i < dir.size(); ++i) {
            if (dir[i] == L'\\' || dir[i] == L'/') {
                const wchar_t saved = dir[i];
                dir[i] = L'\0';
                CreateDirectoryW(dir.c_str(), nullptr);
                dir[i] = saved;
            }
        }
        CreateDirectoryW(dir.c_str(), nullptr);
    }

    void CloseLocked() {
        if (hFile_ != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile_);
            hFile_ = INVALID_HANDLE_VALUE;
        }
    }
#endif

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
        if (hFile_ == INVALID_HANDLE_VALUE) {
            hFile_ = CreateFileW(path_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile_ != INVALID_HANDLE_VALUE) SetFilePointer(hFile_, 0, nullptr, FILE_END);
        }
        if (hFile_ != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(hFile_, line, len, &written, nullptr);
        }
        ReleaseSRWLockExclusive(&lock_);
#else
        std::lock_guard<std::mutex> guard(lock_);
        if (file_.is_open()) {
            file_ << msg << "\n";
            file_.flush();
        }
#endif
    }

    LoaderLogFn loaderLog_ = nullptr;
#ifdef _WIN32
    std::wstring path_;
    HANDLE hFile_ = INVALID_HANDLE_VALUE;
    SRWLOCK lock_ = SRWLOCK_INIT;
#else
    std::string path_;
    std::ofstream file_;
    std::mutex lock_;
#endif
};

}  // namespace civ6perf
