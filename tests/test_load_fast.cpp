#include "modules/global/load_fast/LocalizedTextFilter.h"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace civ6perf::load_fast;

static int g_failures = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

static void TestBasicMultiLanguageFilter() {
    const std::string xml =
        "\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<GameData>\n"
        "  <BaseGameText>\n"
        "    <Row Tag=\"LOC_BASE_1\"><Text>English base</Text></Row>\n"
        "  </BaseGameText>\n"
        "  <LocalizedText>\n"
        "    <Replace Tag=\"LOC_A\" Language=\"de_DE\">\n"
        "      <Text>Deutsch</Text>\n"
        "    </Replace>\n"
        "    <Replace Tag=\"LOC_A\" Language=\"zh_Hans_CN\">\n"
        "      <Text>\xE4\xB8\xAD\xE6\x96\x87</Text>\n"
        "    </Replace>\n"
        "    <Replace Tag=\"LOC_A\" Language=\"fr_FR\">\n"
        "      <Text>Fran\xC3\xA7" "ais</Text>\n"
        "    </Replace>\n"
        "    <Row Tag=\"LOC_B\" Language=\"en_US\">\n"
        "      <Text>English</Text>\n"
        "    </Row>\n"
        "    <Row Tag=\"LOC_B\" Language=\"ja_JP\">\n"
        "      <Text>\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E</Text>\n"
        "    </Row>\n"
        "    <Row Tag=\"LOC_NOLANG\"><Text>No lang attr</Text></Row>\n"
        "    <Delete Tag=\"LOC_OLD\" />\n"
        "  </LocalizedText>\n"
        "</GameData>\n";

    AllowedLanguages allowed;
    allowed.Add("en_US");
    allowed.Add("zh_Hans_CN");

    std::string out;
    FilterStats st{};
    const bool ok = FilterLocalizedTextXml(xml, allowed, out, &st);
    CHECK(ok, "expected filtering to succeed");
    CHECK(st.rowsSkipped == 3, "expected 3 skipped rows (de_DE, fr_FR, ja_JP)");
    CHECK(st.rowsKept == 3, "expected 3 kept rows (zh_Hans_CN, en_US, no-lang)");
    CHECK(out.find("LOC_BASE_1") != std::string::npos, "BaseGameText must remain");
    CHECK(out.find("zh_Hans_CN") != std::string::npos, "active language must remain");
    CHECK(out.find("en_US") != std::string::npos, "en_US must remain");
    CHECK(out.find("LOC_NOLANG") != std::string::npos, "row without Language attr must remain");
    CHECK(out.find("LOC_OLD") != std::string::npos, "Delete element must remain");
    CHECK(out.find("de_DE") == std::string::npos, "de_DE must be filtered out");
    CHECK(out.find("fr_FR") == std::string::npos, "fr_FR must be filtered out");
    CHECK(out.find("ja_JP") == std::string::npos, "ja_JP must be filtered out");
    CHECK(out.rfind("\xEF\xBB\xBF", 0) == 0, "UTF-8 BOM must be preserved");
}

static void TestSelfClosingAndSingleQuotesAndCase() {
    const std::string xml =
        "<GameData><LocalizedText>\n"
        "  <Replace Tag='LOC_1' language='DE_de' Text='Hallo' />\n"
        "  <Replace Tag='LOC_1' LANGUAGE='ZH_HANS_CN' Text='NiHao' />\n"
        "  <Row Tag=\"LOC_2\" Language=\"ru_RU\" Text=\"Privet\"/>\n"
        "  <Row Tag=\"LOC_2\" Language=\"en_us\" Text=\"Hello\"/>\n"
        "</LocalizedText></GameData>";

    AllowedLanguages allowed;
    allowed.Add("en_US");
    allowed.Add("zh_Hans_CN");

    std::string out;
    FilterStats st{};
    CHECK(FilterLocalizedTextXml(xml, allowed, out, &st), "self-closing & case-insensitive filter");
    CHECK(st.rowsSkipped == 2, "expected 2 self-closing rows skipped");
    CHECK(st.rowsKept == 2, "expected 2 self-closing rows kept");
    CHECK(out.find("ZH_HANS_CN") != std::string::npos, "case-insensitive active lang kept");
    CHECK(out.find("en_us") != std::string::npos, "case-insensitive en_US kept");
    CHECK(out.find("DE_de") == std::string::npos, "DE_de skipped");
    CHECK(out.find("ru_RU") == std::string::npos, "ru_RU skipped");
}

static void TestCommentsAndCdataPreserved() {
    const std::string xml =
        "<GameData>\n"
        "  <!-- <LocalizedText><Replace Language=\"de_DE\"><Text>Commented</Text></Replace></LocalizedText> -->\n"
        "  <LocalizedText>\n"
        "    <Replace Tag=\"LOC_C\" Language=\"de_DE\">\n"
        "      <!-- </Replace> inside comment must not end element early -->\n"
        "      <Text><![CDATA[</Replace> inside CDATA]]></Text>\n"
        "    </Replace>\n"
        "    <Replace Tag=\"LOC_C\" Language=\"en_US\">\n"
        "      <Text>Keep me</Text>\n"
        "    </Replace>\n"
        "  </LocalizedText>\n"
        "</GameData>\n";

    AllowedLanguages allowed;
    allowed.Add("en_US");

    std::string out;
    FilterStats st{};
    CHECK(FilterLocalizedTextXml(xml, allowed, out, &st), "comments/CDATA filter");
    CHECK(st.rowsSkipped == 1, "1 de_DE row with comment+CDATA skipped cleanly");
    CHECK(st.rowsKept == 1, "1 en_US row kept");
    CHECK(out.find("Commented") != std::string::npos, "outer comment untouched");
    CHECK(out.find("Keep me") != std::string::npos, "en_US text kept");
    CHECK(out.find("inside CDATA") == std::string::npos, "skipped CDATA removed completely");
}

static void TestFailClosedOnMalformedXml() {
    AllowedLanguages allowed;
    allowed.Add("en_US");

    // Unclosed <LocalizedText>
    {
        const std::string bad =
            "<GameData><LocalizedText><Replace Tag=\"A\" Language=\"de_DE\"><Text>X</Text></Replace>";
        std::string out;
        CHECK(!FilterLocalizedTextXml(bad, allowed, out), "unclosed LocalizedText must fail closed");
    }
    // Unclosed </Replace>
    {
        const std::string bad =
            "<GameData><LocalizedText><Replace Tag=\"A\" Language=\"de_DE\"><Text>X</Text></LocalizedText></GameData>";
        std::string out;
        CHECK(!FilterLocalizedTextXml(bad, allowed, out), "unclosed Replace must fail closed");
    }
    // Nested same tag inside skipped element
    {
        const std::string bad =
            "<GameData><LocalizedText><Replace Tag=\"A\" Language=\"de_DE\"><Replace Tag=\"B\"><Text>X</Text></Replace></Replace></LocalizedText></GameData>";
        std::string out;
        CHECK(!FilterLocalizedTextXml(bad, allowed, out), "nested Replace must fail closed");
    }
    // File with no LocalizedText
    {
        const std::string other =
            "<GameData><BaseGameText><Row Tag=\"A\"><Text>Hello</Text></Row></BaseGameText></GameData>";
        std::string out;
        CHECK(!FilterLocalizedTextXml(other, allowed, out), "non-LocalizedText returns false (no copy)");
    }
}

static void TestNoSkippedRowsReturnsFalse() {
    const std::string xml =
        "<GameData><LocalizedText>\n"
        "  <Replace Tag=\"LOC_1\" Language=\"en_US\"><Text>Hi</Text></Replace>\n"
        "  <Replace Tag=\"LOC_2\" Language=\"zh_Hans_CN\"><Text>NiHao</Text></Replace>\n"
        "</LocalizedText></GameData>";

    AllowedLanguages allowed;
    allowed.Add("en_US");
    allowed.Add("zh_Hans_CN");

    std::string out;
    FilterStats st{};
    CHECK(!FilterLocalizedTextXml(xml, allowed, out, &st), "returns false when zero rows skipped");
    CHECK(st.rowsKept == 2 && st.rowsSkipped == 0, "stats report kept=2 skipped=0");
}

int main() {
    TestBasicMultiLanguageFilter();
    TestSelfClosingAndSingleQuotesAndCase();
    TestCommentsAndCdataPreserved();
    TestFailClosedOnMalformedXml();
    TestNoSkippedRowsReturnsFalse();

    if (g_failures == 0) {
        std::printf("PASS: test_load_fast (all LocalizedText XML filter tests passed)\n");
        return 0;
    }
    std::fprintf(stderr, "FAILED: %d check(s)\n", g_failures);
    return 1;
}
