#pragma once

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace civ6perf {

// Section-aware UTF-8 / UTF-16LE INI configuration loader.
// Keys and section names are matched ASCII case-insensitively.
// Supports ';' and '#' comment lines, inline ';' comments, BOM stripping,
// and structured parse warnings.
class Config {
public:
    bool fileFound = false;
    std::vector<std::string> warnings;

    static std::string Trim(const std::string& s) {
        size_t b = 0;
        size_t e = s.size();
        while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
        while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
        return s.substr(b, e - b);
    }

    static std::string Lower(std::string s) {
        for (char& c : s) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return s;
    }

    static bool ParseBool(const std::string& text, bool* out) {
        const std::string v = Lower(Trim(text));
        if (v == "1" || v == "true" || v == "on" || v == "yes") {
            *out = true;
            return true;
        }
        if (v == "0" || v == "false" || v == "off" || v == "no") {
            *out = false;
            return true;
        }
        return false;
    }

    static bool ParseInt64(const std::string& text, int64_t* out) {
        const std::string v = Trim(text);
        if (v.empty() || v.size() > 19) return false;
        size_t idx = 0;
        bool neg = false;
        if (v[0] == '-') {
            neg = true;
            idx = 1;
        } else if (v[0] == '+') {
            idx = 1;
        }
        if (idx >= v.size()) return false;
        uint64_t acc = 0;
        for (; idx < v.size(); ++idx) {
            const char ch = v[idx];
            if (ch < '0' || ch > '9') return false;
            acc = acc * 10u + static_cast<uint64_t>(ch - '0');
            if (acc > 9000000000000000000ull) return false;
        }
        *out = neg ? -static_cast<int64_t>(acc) : static_cast<int64_t>(acc);
        return true;
    }

    static Config Parse(const std::string& rawText) {
        Config cfg;
        std::string text = rawText;
        if (text.size() >= 3 &&
            static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB &&
            static_cast<unsigned char>(text[2]) == 0xBF) {
            text.erase(0, 3);
        }

        std::string currentSection;
        size_t pos = 0;
        while (pos <= text.size()) {
            size_t nl = text.find('\n', pos);
            if (nl == std::string::npos) nl = text.size();
            const std::string line = Trim(text.substr(pos, nl - pos));
            pos = nl + 1;

            if (line.empty() || line[0] == ';' || line[0] == '#') continue;

            if (line[0] == '[') {
                const size_t close = line.find(']');
                if (close == std::string::npos) {
                    cfg.warnings.push_back("malformed section header: " + line);
                    continue;
                }
                currentSection = Lower(Trim(line.substr(1, close - 1)));
                cfg.sections_[currentSection];  // record section existence
                continue;
            }

            const size_t eq = line.find('=');
            if (eq == std::string::npos) {
                cfg.warnings.push_back("ignored line without '=': " + line);
                continue;
            }

            const std::string key = Lower(Trim(line.substr(0, eq)));
            std::string val = line.substr(eq + 1);
            const size_t sc = val.find(';');
            if (sc != std::string::npos) val = val.substr(0, sc);
            val = Trim(val);

            cfg.sections_[currentSection][key] = val;
        }
        return cfg;
    }

#ifdef _WIN32
    static bool ReadTextFile(const std::wstring& path, std::string* out) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        std::string data;
        char buf[4096];
        DWORD got = 0;
        while (ReadFile(h, buf, sizeof buf, &got, nullptr) && got > 0) {
            data.append(buf, got);
            if (data.size() > (1u << 20)) break;
        }
        CloseHandle(h);
        if (data.size() >= 2 &&
            static_cast<unsigned char>(data[0]) == 0xFF &&
            static_cast<unsigned char>(data[1]) == 0xFE) {
            const int wlen = static_cast<int>((data.size() - 2) / 2);
            std::wstring w(reinterpret_cast<const wchar_t*>(data.data() + 2), static_cast<size_t>(wlen));
            const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), wlen, nullptr, 0, nullptr, nullptr);
            std::string u(static_cast<size_t>(n > 0 ? n : 0), '\0');
            if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), wlen, &u[0], n, nullptr, nullptr);
            data.swap(u);
        }
        *out = std::move(data);
        return true;
    }

    static Config LoadFile(const std::wstring& path) {
        std::string text;
        if (!ReadTextFile(path, &text)) return Config{};
        Config c = Parse(text);
        c.fileFound = true;
        return c;
    }
#else
    static Config LoadFile(const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in) return Config{};
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        Config c = Parse(text);
        c.fileFound = true;
        return c;
    }
#endif

    bool HasSection(const char* section) const {
        return sections_.find(Lower(section ? section : "")) != sections_.end();
    }

    const std::string* FindRaw(const char* section, const char* key) const {
        const auto sit = sections_.find(Lower(section ? section : ""));
        if (sit == sections_.end()) return nullptr;
        const auto kit = sit->second.find(Lower(key ? key : ""));
        if (kit == sit->second.end()) return nullptr;
        return &kit->second;
    }

    bool GetBool(const char* section, const char* key, bool defaultVal, std::string* warnOut = nullptr) const {
        const std::string* raw = FindRaw(section, key);
        if (!raw) return defaultVal;
        bool v = defaultVal;
        if (ParseBool(*raw, &v)) return v;
        if (warnOut) {
            *warnOut = std::string("[") + (section ? section : "") + "] " + (key ? key : "") +
                       ": invalid bool '" + *raw + "', keeping default";
        }
        return defaultVal;
    }

    int64_t GetInt64(const char* section, const char* key, int64_t defaultVal, std::string* warnOut = nullptr) const {
        const std::string* raw = FindRaw(section, key);
        if (!raw) return defaultVal;
        int64_t v = defaultVal;
        if (ParseInt64(*raw, &v)) return v;
        if (warnOut) {
            *warnOut = std::string("[") + (section ? section : "") + "] " + (key ? key : "") +
                       ": invalid integer '" + *raw + "', keeping default";
        }
        return defaultVal;
    }

    int GetInt(const char* section, const char* key, int defaultVal, std::string* warnOut = nullptr) const {
        return static_cast<int>(GetInt64(section, key, static_cast<int64_t>(defaultVal), warnOut));
    }

    std::string GetString(const char* section, const char* key, const std::string& defaultVal = {}) const {
        const std::string* raw = FindRaw(section, key);
        return raw ? *raw : defaultVal;
    }

private:
    std::map<std::string, std::map<std::string, std::string>> sections_;
};

}  // namespace civ6perf
