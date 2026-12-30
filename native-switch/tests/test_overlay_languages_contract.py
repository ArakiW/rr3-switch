"""Contract and host C++ unit tests for 4-language L+R+- Switch overlay:
- Simplified Chinese (zh_cn / zh)
- Traditional Chinese (zh_tw / tc / zh_hant)
- English (en)
- Japanese (ja / jp)
- Multi-face FreeType + Horizon OS Shared Font (pl:u) fallback with zero std::mutex
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
SWITCH_PLATFORM_HPP = REPO / "native-switch" / "include" / "rr3" / "switch_platform.hpp"
SWITCH_RECORDER_HPP = REPO / "native-switch" / "include" / "rr3" / "switch_recorder.hpp"
GUEST_CURRENCY_CPP = REPO / "native-switch" / "source" / "guest_currency.cpp"
CONF_EXAMPLE = REPO / "native-switch" / "card" / "rr3-switch.conf.example"


def find_host_cxx() -> str | None:
    for name in ("g++", "clang++", "c++"):
        found = shutil.which(name)
        if found:
            return found
    for rel in (
        ".tools/devkitPro/msys64/ucrt64/bin/g++.exe",
        ".tools/devkitPro/msys64/usr/bin/g++.exe",
    ):
        cand = REPO / rel
        if cand.is_file():
            return str(cand)
    return None


def strip_cpp_comments(text: str) -> str:
    out_lines = []
    for line in text.splitlines():
        idx = line.find("//")
        out_lines.append(line[:idx] if idx >= 0 else line)
    return "\n".join(out_lines)


class OverlayLanguagesContractTest(unittest.TestCase):
    def test_multi_font_fallback_and_four_language_wiring(self):
        cur_cpp = GUEST_CURRENCY_CPP.read_text(encoding="utf-8")
        cur_code = strip_cpp_comments(cur_cpp)
        for token in (
            "PlSharedFontType_Standard",
            "PlSharedFontType_ChineseTraditional",
            "PlSharedFontType_ChineseSimplified",
            "PlSharedFontType_ExtChineseSimplified",
            "FT_New_Memory_Face",
            "FT_Get_Char_Index",
            "stepOverlayLanguage",
            "setOverlayLanguage",
            "overlayLanguageDisplayName",
            "1:货币修改",
            "1:貨幣修改",
            "1:MONEY",
            "1:通貨",
            "2:系统画质",
            "2:系統畫質",
            "2:SWITCH",
            "2:システム",
            "3:驾驶改键",
            "3:駕駛改鍵",
            "3:CONTROLS",
            "3:操作設定",
            "4:Next画质",
            "4:Next畫質",
            "4:NEXT GFX",
            "4:Next画質",
            "5:赛事MOD",
            "5:賽事MOD",
            "5:RACE/MOD",
            "5:レース",
            "6:存档槽位",
            "6:存檔槽位",
            "6:SAVES",
            "6:セーブ枠",
        ):
            self.assertIn(token, cur_cpp, f"Missing token in guest_currency.cpp: {token}")

        self.assertNotIn("std::mutex", cur_code)
        self.assertNotIn("#include <mutex>", cur_code)

        conf_text = CONF_EXAMPLE.read_text(encoding="utf-8")
        for token in ("zh_cn", "zh_tw", "en", "ja"):
            self.assertIn(token, conf_text)

    def test_host_cpp_four_language_config_and_helpers(self):
        cxx = find_host_cxx()
        if cxx is None:
            self.skipTest("No host C++ compiler found")

        cpp_src = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

#include "rr3/mod_i18n_catalog.hpp"
#include "rr3/stock_track_layouts.hpp"
#include "rr3/switch_platform.hpp"
#include "rr3/switch_recorder.hpp"

using namespace rr3::platform;

int main() {
    // 1. Default is Simplified Chinese
    SwitchSettings def{};
    assert(def.overlayLanguage == OverlayLanguage::ZhHans);
    assert(def.overlayChinese == true);
    assert(effectiveOverlayLanguage(def) == OverlayLanguage::ZhHans);

    // 2. Cycle forward and backward across all 4 languages
    assert(stepOverlayLanguage(OverlayLanguage::ZhHans, 1) == OverlayLanguage::ZhHant);
    assert(stepOverlayLanguage(OverlayLanguage::ZhHant, 1) == OverlayLanguage::En);
    assert(stepOverlayLanguage(OverlayLanguage::En, 1) == OverlayLanguage::Ja);
    assert(stepOverlayLanguage(OverlayLanguage::Ja, 1) == OverlayLanguage::ZhHans);
    assert(stepOverlayLanguage(OverlayLanguage::ZhHans, -1) == OverlayLanguage::Ja);
    assert(stepOverlayLanguage(OverlayLanguage::Ja, -1) == OverlayLanguage::En);

    // 3. Round-trip all 4 languages through formatSwitchConfig -> parseSwitchConfigLine
    const OverlayLanguage langs[4] = {
        OverlayLanguage::ZhHans,
        OverlayLanguage::ZhHant,
        OverlayLanguage::En,
        OverlayLanguage::Ja,
    };
    const char* expectedCodes[4] = {"zh_cn", "zh_tw", "en", "ja"};
    for (int i = 0; i < 4; ++i) {
        SwitchSettings s{};
        setOverlayLanguage(s, langs[i]);
        assert(std::strcmp(overlayLanguageName(langs[i]), expectedCodes[i]) == 0);
        assert(overlayLanguageDisplayName(langs[i])[0] != '\0');

        char buf[2048]{};
        const size_t n = formatSwitchConfig(s, buf, sizeof(buf));
        assert(n > 100);
        std::string needle = std::string("overlay_lang=") + expectedCodes[i] + "\n";
        assert(std::strstr(buf, needle.c_str()) != nullptr);

        SwitchSettings parsed{};
        const char* p = buf;
        while (*p != '\0') {
            const char* nl = std::strchr(p, '\n');
            std::string line = nl ? std::string(p, static_cast<size_t>(nl - p)) : std::string(p);
            parseSwitchConfigLine(line.c_str(), parsed);
            p = nl ? (nl + 1) : (p + line.size());
        }
        assert(parsed.overlayLanguage == langs[i]);
        assert(effectiveOverlayLanguage(parsed) == langs[i]);
        const bool expectZh = (langs[i] == OverlayLanguage::ZhHans ||
                               langs[i] == OverlayLanguage::ZhHant);
        assert(parsed.overlayChinese == expectZh);
    }

    // 4. Legacy aliases & legacy overlayChinese=false compatibility
    {
        SwitchSettings s{};
        parseSwitchConfigLine("overlay_lang=zh", s);
        assert(s.overlayLanguage == OverlayLanguage::ZhHans);
        parseSwitchConfigLine("overlay_lang=tc", s);
        assert(s.overlayLanguage == OverlayLanguage::ZhHant);
        parseSwitchConfigLine("overlay_lang=zh-hant", s);
        assert(s.overlayLanguage == OverlayLanguage::ZhHant);
        parseSwitchConfigLine("overlay_lang=jp", s);
        assert(s.overlayLanguage == OverlayLanguage::Ja);
        parseSwitchConfigLine("overlay_lang=ja-jp", s);
        assert(s.overlayLanguage == OverlayLanguage::Ja);
        parseSwitchConfigLine("overlay_lang=0", s);
        assert(s.overlayLanguage == OverlayLanguage::En);
        assert(s.overlayChinese == false);

        SwitchSettings legacy{};
        legacy.overlayChinese = false;
        assert(effectiveOverlayLanguage(legacy) == OverlayLanguage::En);
    }

    // 5. Button display names & recorder duration labels in all 4 languages
    for (OverlayLanguage l : langs) {
        for (int b = 0; b <= static_cast<int>(SwitchBindButton::Minus); ++b) {
            const char* dn = switchBindButtonDisplayName(static_cast<SwitchBindButton>(b), l);
            assert(dn != nullptr && dn[0] != '\0');
        }
        for (int sec : {60, 180, 300, 600, 0}) {
            const char* dl = rr3::recorder::recordDurationLabel(sec, l);
            assert(dl != nullptr && dl[0] != '\0');
        }
    }
    assert(std::strcmp(switchBindButtonDisplayName(SwitchBindButton::None, OverlayLanguage::ZhHant),
                       switchBindButtonDisplayName(SwitchBindButton::None, OverlayLanguage::ZhHans)) != 0);
    assert(std::strcmp(switchBindButtonDisplayName(SwitchBindButton::DpadUp, OverlayLanguage::Ja),
                       "D-UP") != 0);

    // 6. Stock track localization (Singapore vs Yas Marina + UTF-8 umlaut/eszett + Monte Carlo)
    assert(std::strcmp(rr3::inferStockVenueKey("", "Marina Bay Street Circuit"), "singapore") == 0);
    assert(std::strcmp(rr3::inferStockVenueKey("", "Singapore Grand Prix"), "singapore") == 0);
    assert(std::strcmp(rr3::inferStockVenueKey("", "Yas Marina Circuit"), "yasmarina") == 0);
    assert(std::strcmp(rr3::inferStockVenueKey("", "N\xC3\xBCrburgring GP"), "nuerburgring") == 0);
    assert(std::strcmp(rr3::inferStockVenueKey("", "Circuit de Monte Carlo"), "monaco") == 0);
    assert(std::strcmp(rr3::inferStockVariantKey("", "Gro\xC3\x9F" "er Kurs"), "groberkurs") == 0);
    assert(std::strcmp(rr3::inferStockVariantKey("", "M\xC3\xBCllenbachschleife"), "mullenbach") == 0);

    // 7. Mod 4-language catalog completeness & clean JA/TW/EN quality invariants
    assert(rr3::kModTrackI18nCount == 305);
    assert(rr3::kModCarI18nCount == 242);
    for (int i = 0; i < rr3::kModTrackI18nCount; ++i) {
        const auto& t = rr3::kModTrackI18n[i];
        assert(t.id && t.id[0] != '\0');
        assert(t.zhCn && t.zhCn[0] != '\0');
        assert(t.zhTw && t.zhTw[0] != '\0');
        assert(t.en && t.en[0] != '\0');
        assert(t.ja && t.ja[0] != '\0');
        assert(std::strstr(t.ja, "(コース)") == nullptr);
        assert(std::strstr(t.ja, "(サーキット)") == nullptr);
        assert(std::strstr(t.ja, "ヒョンデ大賞賽") == nullptr);
        assert(std::strstr(t.zhTw, "築波") == nullptr);
    }
    for (int i = 0; i < rr3::kModCarI18nCount; ++i) {
        const auto& c = rr3::kModCarI18n[i];
        assert(c.id && c.id[0] != '\0');
        assert(c.zhCn && c.zhCn[0] != '\0');
        assert(c.zhTw && c.zhTw[0] != '\0');
        assert(c.en && c.en[0] != '\0');
        assert(c.ja && c.ja[0] != '\0');
        assert(std::strstr(c.ja, "寶馬") == nullptr);
        assert(std::strstr(c.brandJa, "寶馬") == nullptr);
        assert(std::strstr(c.ja, "(車両)") == nullptr);
    }
    assert(std::strcmp(rr3::localizedModCarBrand("bmw_m4_gt3_sim_dream", "", 3), "BMW") == 0);
    assert(std::strcmp(rr3::localizedModTrackName("ks_nurburgring_layout_gp_a", "", 3),
                       "ニュルブルクリンク GP コース") == 0);

    std::printf("ALL 4-LANGUAGE OVERLAY TESTS PASSED!\n");
    return 0;
}
'''
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as td:
            src = Path(td) / "test_langs.cpp"
            exe = Path(td) / "test_langs.exe"
            src.write_text(cpp_src, encoding="utf-8")
            inc = REPO / "native-switch" / "include"
            subprocess.run(
                [cxx, "-std=c++17", f"-I{inc}", str(src), "-o", str(exe)],
                check=True,
                capture_output=True,
                text=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("ALL 4-LANGUAGE OVERLAY TESTS PASSED!", res.stdout)


if __name__ == "__main__":
    unittest.main()
