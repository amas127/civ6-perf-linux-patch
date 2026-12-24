#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace civ6perf::load_fast {

struct AllowedLanguages {
    static constexpr size_t kMaxLangs = 8;
    char langs[kMaxLangs][32]{};
    size_t count = 0;

    void Clear() { count = 0; }

    bool Add(std::string_view lang) {
        while (!lang.empty() && std::isspace(static_cast<unsigned char>(lang.front()))) lang.remove_prefix(1);
        while (!lang.empty() && std::isspace(static_cast<unsigned char>(lang.back()))) lang.remove_suffix(1);
        if (lang.empty() || lang.size() >= sizeof(langs[0])) return false;
        if (Contains(lang)) return true;
        if (count >= kMaxLangs) return false;
        std::memcpy(langs[count], lang.data(), lang.size());
        langs[count][lang.size()] = '\0';
        ++count;
        return true;
    }

    static bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    }

    bool Contains(std::string_view lang) const {
        for (size_t i = 0; i < count; ++i) {
            if (EqualsIgnoreCase(std::string_view(langs[i]), lang)) return true;
        }
        return false;
    }
};

struct FilterStats {
    size_t rowsKept = 0;
    size_t rowsSkipped = 0;
    size_t bytesIn = 0;
    size_t bytesOut = 0;
};

namespace detail {

inline bool IsXmlSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline bool IsTagBoundary(char c) {
    return IsXmlSpace(c) || c == '>' || c == '/';
}

inline bool StartsWithLiteral(const char* p, const char* end, const char* lit, size_t litLen) {
    return static_cast<size_t>(end - p) >= litLen && std::memcmp(p, lit, litLen) == 0;
}

inline const char* FindBytes(const char* p, const char* end, const char* needle, size_t nlen) {
    if (nlen == 0) return p;
    while (p + nlen <= end) {
        const void* hit = std::memchr(p, static_cast<unsigned char>(needle[0]), static_cast<size_t>(end - p - nlen + 1));
        if (!hit) return nullptr;
        const char* cand = static_cast<const char*>(hit);
        if (std::memcmp(cand, needle, nlen) == 0) return cand;
        p = cand + 1;
    }
    return nullptr;
}

// Finds the closing '>' of an XML start tag starting after '<tagName', respecting quoted attribute values.
// Extracts Language="..." or Language='...' attribute if present.
// Sets *selfClosing = true if tag ends with '/>'. Returns pointer to '>' or nullptr if malformed.
inline const char* ParseStartTagAttributes(const char* p, const char* end,
                                           std::string_view& outLang, bool& outHasLang,
                                           bool& outSelfClosing) {
    outLang = {};
    outHasLang = false;
    outSelfClosing = false;

    while (p < end) {
        while (p < end && IsXmlSpace(*p)) ++p;
        if (p >= end) return nullptr;
        if (*p == '>') {
            return p;
        }
        if (*p == '/') {
            if (p + 1 < end && p[1] == '>') {
                outSelfClosing = true;
                return p + 1;
            }
            return nullptr;
        }
        // Attribute name
        const char* nameStart = p;
        while (p < end && !IsXmlSpace(*p) && *p != '=' && *p != '>' && *p != '/') ++p;
        const std::string_view attrName(nameStart, static_cast<size_t>(p - nameStart));
        if (attrName.empty()) return nullptr;

        while (p < end && IsXmlSpace(*p)) ++p;
        if (p >= end || *p != '=') return nullptr;
        ++p;
        while (p < end && IsXmlSpace(*p)) ++p;
        if (p >= end || (*p != '"' && *p != '\'')) return nullptr;
        const char quote = *p++;
        const char* valStart = p;
        const void* qEnd = std::memchr(p, static_cast<unsigned char>(quote), static_cast<size_t>(end - p));
        if (!qEnd) return nullptr;
        const char* valEnd = static_cast<const char*>(qEnd);
        if (AllowedLanguages::EqualsIgnoreCase(attrName, "Language")) {
            outLang = std::string_view(valStart, static_cast<size_t>(valEnd - valStart));
            outHasLang = true;
        }
        p = valEnd + 1;
    }
    return nullptr;
}

// Skips from right after opening '>' of <tagName ...> until right after matching </tagName>.
// Respects comments and CDATA. Returns nullptr if malformed or unexpectedly nested with same tagName.
inline const char* SkipElementBody(const char* p, const char* end, const char* tagName, size_t tagLen) {
    while (p < end) {
        const void* lt = std::memchr(p, '<', static_cast<size_t>(end - p));
        if (!lt) return nullptr;
        p = static_cast<const char*>(lt);

        if (StartsWithLiteral(p, end, "<!--", 4)) {
            const char* ce = FindBytes(p + 4, end, "-->", 3);
            if (!ce) return nullptr;
            p = ce + 3;
            continue;
        }
        if (StartsWithLiteral(p, end, "<![CDATA[", 9)) {
            const char* ce = FindBytes(p + 9, end, "]]>", 3);
            if (!ce) return nullptr;
            p = ce + 3;
            continue;
        }
        if (StartsWithLiteral(p, end, "<?", 2)) {
            const char* pe = FindBytes(p + 2, end, "?>", 2);
            if (!pe) return nullptr;
            p = pe + 2;
            continue;
        }
        if (p + 2 + tagLen < end && p[1] == '/' &&
            std::memcmp(p + 2, tagName, tagLen) == 0) {
            const char* q = p + 2 + tagLen;
            while (q < end && IsXmlSpace(*q)) ++q;
            if (q < end && *q == '>') {
                return q + 1;
            }
        }
        // Fail-closed if an unexpected nested element of the same tag name appears.
        if (p + 1 + tagLen < end && std::memcmp(p + 1, tagName, tagLen) == 0 &&
            IsTagBoundary(p[1 + tagLen])) {
            return nullptr;
        }
        ++p;
    }
    return nullptr;
}

}  // namespace detail

// Filters <Replace ... Language="X">...</Replace> and <Row ... Language="X">...</Row> elements
// inside <LocalizedText>...</LocalizedText> sections when X is not in `allowed`.
//
// Strictly fail-closed:
//   - Never touches anything outside <LocalizedText>...</LocalizedText> (e.g. BaseGameText, EnglishText).
//   - Never touches <Delete>, <Update>, or <Row>/<Replace> without an explicit Language attribute.
//   - Returns false (caller must use original unmodified XML) if nothing was skipped or if any
//     unexpected/malformed XML construct is encountered.
inline bool FilterLocalizedTextXml(std::string_view xml,
                                   const AllowedLanguages& allowed,
                                   std::string& out,
                                   FilterStats* stats = nullptr) {
    FilterStats localStats{};
    localStats.bytesIn = xml.size();
    localStats.bytesOut = xml.size();
    if (stats) *stats = localStats;

    if (xml.size() < 64 || allowed.count == 0) return false;

    const char* const begin = xml.data();
    const char* const end = begin + xml.size();

    // Quick pre-check: must contain "<LocalizedText" somewhere.
    if (!detail::FindBytes(begin, end, "<LocalizedText", 14)) {
        return false;
    }

    out.clear();
    // Reserve ~25% of input (typically 1-2 of 12 languages survive -> ~15-20% size).
    out.reserve(xml.size() / 4 + 4096);

    const char* p = begin;
    const char* copyFrom = begin;
    bool inLocalizedText = false;

    while (p < end) {
        const void* lt = std::memchr(p, '<', static_cast<size_t>(end - p));
        if (!lt) break;
        p = static_cast<const char*>(lt);

        // Pass comments, CDATA, processing instructions verbatim.
        if (detail::StartsWithLiteral(p, end, "<!--", 4)) {
            const char* ce = detail::FindBytes(p + 4, end, "-->", 3);
            if (!ce) { out.clear(); return false; }
            p = ce + 3;
            continue;
        }
        if (detail::StartsWithLiteral(p, end, "<![CDATA[", 9)) {
            const char* ce = detail::FindBytes(p + 9, end, "]]>", 3);
            if (!ce) { out.clear(); return false; }
            p = ce + 3;
            continue;
        }
        if (detail::StartsWithLiteral(p, end, "<?", 2)) {
            const char* pe = detail::FindBytes(p + 2, end, "?>", 2);
            if (!pe) { out.clear(); return false; }
            p = pe + 2;
            continue;
        }

        if (!inLocalizedText) {
            if (detail::StartsWithLiteral(p, end, "<LocalizedText", 14) &&
                p + 14 < end && detail::IsTagBoundary(p[14])) {
                std::string_view dummyLang;
                bool dummyHas = false;
                bool selfClosing = false;
                const char* gt = detail::ParseStartTagAttributes(p + 14, end, dummyLang, dummyHas, selfClosing);
                if (!gt) { out.clear(); return false; }
                if (!selfClosing) {
                    inLocalizedText = true;
                }
                p = gt + 1;
                continue;
            }
            ++p;
            continue;
        }

        // Inside <LocalizedText>...</LocalizedText>
        if (detail::StartsWithLiteral(p, end, "</LocalizedText", 15)) {
            const char* q = p + 15;
            while (q < end && detail::IsXmlSpace(*q)) ++q;
            if (q >= end || *q != '>') { out.clear(); return false; }
            inLocalizedText = false;
            p = q + 1;
            continue;
        }

        // Check for <Replace ...> or <Row ...>
        const char* tagName = nullptr;
        size_t tagLen = 0;
        if (detail::StartsWithLiteral(p, end, "<Replace", 8) &&
            p + 8 < end && detail::IsXmlSpace(p[8])) {
            tagName = "Replace";
            tagLen = 7;
        } else if (detail::StartsWithLiteral(p, end, "<Row", 4) &&
                   p + 4 < end && detail::IsXmlSpace(p[4])) {
            tagName = "Row";
            tagLen = 3;
        }

        if (tagName) {
            std::string_view lang;
            bool hasLang = false;
            bool selfClosing = false;
            const char* gt = detail::ParseStartTagAttributes(p + 1 + tagLen, end, lang, hasLang, selfClosing);
            if (!gt) { out.clear(); return false; }

            if (hasLang && !allowed.Contains(lang)) {
                const char* afterElem = selfClosing
                    ? (gt + 1)
                    : detail::SkipElementBody(gt + 1, end, tagName, tagLen);
                if (!afterElem) { out.clear(); return false; }

                // Flush everything up to the start of this skipped element.
                // Also trim trailing spaces/tabs on the same line before `<` if preceded by newline,
                // keeping line structure clean without touching any XML tokens.
                const char* flushEnd = p;
                if (flushEnd > copyFrom) {
                    out.append(copyFrom, static_cast<size_t>(flushEnd - copyFrom));
                }
                // Consume a single trailing \r\n or \n after the skipped closing tag if present.
                if (afterElem < end && *afterElem == '\r') ++afterElem;
                if (afterElem < end && *afterElem == '\n') ++afterElem;

                copyFrom = afterElem;
                p = afterElem;
                ++localStats.rowsSkipped;
                continue;
            }

            ++localStats.rowsKept;
            p = gt + 1;
            continue;
        }

        ++p;
    }

    if (inLocalizedText) {
        // Unclosed <LocalizedText> -> fail closed and let vanilla parser handle/report it.
        out.clear();
        return false;
    }

    if (localStats.rowsSkipped == 0) {
        out.clear();
        if (stats) *stats = localStats;
        return false;
    }

    if (end > copyFrom) {
        out.append(copyFrom, static_cast<size_t>(end - copyFrom));
    }
    localStats.bytesOut = out.size();
    if (stats) *stats = localStats;
    return true;
}

}  // namespace civ6perf::load_fast
