#!/usr/bin/env python3
"""Generate native-switch/include/rr3/stock_track_layouts.hpp from RR3 tracks.romfs .spline files.

Extracts all 59 unique stock RR3 track layouts (covering all 167 TOD tracks) into compact
64-point 2D circuit polygons + lap lengths + full zh-CN / zh-TW / ja-JP localization helpers.
"""
from __future__ import annotations

import math
import struct
import sys
from pathlib import Path
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_allinone_romfs as rb

TRACKS_ROMFS = Path(r"E:\Eden\user\sdmc\switch\rr3-native-rehost\data\tracks.romfs")
OUT_HPP = Path(r"E:\AI\RealRacing3-switch\native-switch\include\rr3\stock_track_layouts.hpp")
NUM_PTS = 64


def parse_spline_points(data: bytes) -> tuple[np.ndarray, float]:
    """Parse centre_spline (or start_spline) XZ points in meters from RR3 .spline binary."""
    off = 0
    if len(data) < 16:
        raise ValueError("Truncated spline")
    magic, ver, guid_len = struct.unpack_from("<HHI", data, 0)
    off = 8 + guid_len
    chunk_cnt = struct.unpack_from("<H", data, off)[0]
    off += 2

    chunks: dict[str, np.ndarray] = {}
    for _ in range(chunk_cnt):
        if off + 6 > len(data):
            break
        nlen = struct.unpack_from("<I", data, off)[0]
        off += 4
        cname = data[off : off + nlen].decode("ascii", errors="ignore")
        off += nlen
        ncnt = struct.unpack_from("<H", data, off)[0]
        off += 2
        # Node struct size depends on version: v10 = 26 bytes (<3i5hI), older v8/v9 may vary
        # Verify by peeking whether next chunk name length looks sane or using 26 bytes
        stride = 26
        if ver <= 9:
            # Auto-detect stride (22 or 26)
            for cand in (26, 22, 24, 28, 30):
                end_p = off + ncnt * cand
                if end_p <= len(data):
                    if end_p + 4 <= len(data):
                        nxt_len = struct.unpack_from("<I", data, end_p)[0]
                        if 4 <= nxt_len <= 32:
                            stride = cand
                            break
        pts = np.zeros((ncnt, 2), dtype=np.float64)
        for i in range(ncnt):
            ix, iy = struct.unpack_from("<2i", data, off + i * stride)
            pts[i, 0] = ix / 16.0
            pts[i, 1] = iy / 16.0
        off += ncnt * stride
        chunks[cname] = pts

    pts = chunks.get("centre_spline")
    if pts is None or len(pts) < 4:
        pts = chunks.get("start_spline")
    if pts is None or len(pts) < 4:
        pts = next(iter(chunks.values()))
    # Compute closed loop perimeter in meters
    closed = np.vstack([pts, pts[0:1]])
    segs = np.linalg.norm(np.diff(closed, axis=0), axis=1)
    total_m = float(segs.sum())
    return pts, total_m


def resample_normalized_polygon(pts: np.ndarray, num_pts: int = NUM_PTS) -> list[tuple[int, int]]:
    closed = np.vstack([pts, pts[0:1]])
    segs = np.linalg.norm(np.diff(closed, axis=0), axis=1)
    cum = np.concatenate([[0.0], np.cumsum(segs)])
    total = float(cum[-1])
    if total < 1.0:
        return [(0, 0)] * num_pts
    s_grid = np.linspace(0.0, total, num_pts, endpoint=False)
    rx = np.interp(s_grid, cum, closed[:, 0])
    ry = np.interp(s_grid, cum, closed[:, 1])

    # Preserve aspect ratio; fit cleanly inside [-96, +96] x [-96, +96]
    # Rotate 90 deg if tall-vertical (h > 1.35 * w) so horizontal 256x144 card fills nicely!
    x0, x1 = float(rx.min()), float(rx.max())
    y0, y1 = float(ry.min()), float(ry.max())
    w = max(x1 - x0, 1e-3)
    h = max(y1 - y0, 1e-3)
    cx = 0.5 * (x0 + x1)
    cy = 0.5 * (y0 + y1)
    nx = rx - cx
    ny = ry - cy
    if h > w * 1.28:
        nx, ny = ny, -nx
        w, h = h, w

    # Card drawing box aspect is ~1.85:1 (width ~220px, height ~88px) -> normalize both axes by uniform scale
    # so true circuit geometry is NEVER distorted!
    scale = 96.0 / max(w * 0.5, h * 0.5)
    out = []
    for x, y in zip(nx, ny):
        qx = max(-100, min(100, int(round(x * scale))))
        qy = max(-100, min(100, int(round(y * scale))))
        out.append((qx, qy))
    return out


# Venue folder (lowercased) -> (zh-CN, zh-TW, ja-JP, aliases_csv)
VENUE_LOC = {
    "bathurst": ("巴瑟斯特 · 帕诺拉马山", "巴瑟斯特 · 帕諾拉馬山", "マウントパノラマ (バサースト)", "bathurst,panorama"),
    "brands_hatch": ("布兰兹哈奇赛道", "布蘭茲哈奇賽道", "ブランズハッチ", "brands hatch,brands_hatch"),
    "circuit_de_catalunya": ("巴塞罗那 · 加泰罗尼亚", "巴塞隆納 · 加泰隆尼亞", "カタロニア・サーキット", "catalunya,barcelona"),
    "daytona": ("代托纳国际赛道", "代托納國際賽道", "デイトナ・インターナショナル", "daytona"),
    "dubai_autodrome": ("迪拜赛车场", "杜拜賽車場", "ドバイ・オートドローム", "dubai"),
    "hockenheim": ("霍根海姆赛道", "霍根海姆賽道", "ホッケンハイムリンク", "hockenheim"),
    "hongkong": ("香港中环街道赛", "香港中環街道賽", "香港セントラル市街地", "hongkong,hong kong"),
    "indianapolis": ("印第安纳波利斯赛道", "印第安納波利斯賽道", "インディアナポリス", "indianapolis,indy"),
    "laguna_seca": ("拉古纳塞卡赛道", "拉古納塞卡賽道", "ラグナ・セカ", "laguna seca,laguna_seca"),
    "leipzig": ("保时捷莱比锡试车道", "保時捷萊比錫試車道", "ポルシェ・ライプツィヒ", "leipzig,porsche test"),
    "melbourne": ("墨尔本街道赛", "墨爾本街道賽", "メルボルン市街地", "melbourne"),
    "monza": ("蒙扎国家赛车场", "蒙札國家賽車場", "モンツァ・サーキット", "monza"),
    "newyork": ("纽约布鲁克林街道赛", "紐約布魯克林街道賽", "ニューヨーク市街地", "newyork,new york"),
    "newyork2021": ("纽约街道赛 2021", "紐約街道賽 2021", "ニューヨーク市街地 2021", "newyork2021,new york 2021"),
    "nuerburgring": ("纽博格林赛道", "紐柏林賽道", "ニュルブルクリンク", "nuerburgring,nurburgring,nürburgring"),
    "richmond": ("里士满椭圆形赛道", "里士滿橢圓形賽道", "リッチモンド・レースウェイ", "richmond"),
    "silverstone": ("银石赛道", "銀石賽道", "シルバーストン", "silverstone"),
    "suzuka": ("铃鹿国际赛车场", "鈴鹿國際賽車場", "鈴鹿サーキット", "suzuka"),
    "yasmarina": ("阿布扎比 · 亚斯码头", "阿布達比 · 亞斯碼頭", "ヤス・マリーナ", "yasmarina,yas marina"),
    "brazil": ("圣保罗 · 因特拉格斯", "聖保羅 · 因特拉格斯", "インテルラゴス (ブラジル)", "brazil,interlagos"),
    "cota": ("奥斯汀 · 美洲赛道", "奧斯汀 · 美洲賽道", "サーキット・オブ・ジ・アメリカズ", "cota,americas"),
    "lemans": ("勒芒 24 小时赛道", "利曼 24 小時賽道", "ル・マン 24時間コース", "lemans,le mans,24 heures,sarthe"),
    "limerock": ("莱姆罗克公园赛道", "萊姆羅克公園賽道", "ライムロック・パーク", "limerock,lime rock"),
    "monaco": ("摩纳哥蒙特卡洛赛道", "摩納哥蒙特卡洛賽道", "モナコ市街地コース", "monaco"),
    "r3berlin": ("柏林滕珀尔霍夫赛道", "柏林滕珀爾霍夫賽道", "ベルリン・テンペルホーフ", "r3berlin,berlin"),
    "redbull": ("奥地利 · 红牛环赛道", "奧地利 · 紅牛環賽道", "レッドブル・リンク", "redbull,red bull"),
    "sebring": ("赛百灵国际赛道", "賽百靈國際賽道", "セブリング・インターナショナル", "sebring"),
    "singapore": ("新加坡滨海湾赛道", "新加坡濱海灣賽道", "シンガポール・マリーナベイ", "singapore,marina bay"),
    "spa": ("斯帕-弗朗科尔尚赛道", "斯帕-弗朗科爾尚賽道", "スパ・フランコルシャン", "spa"),
}

VARIANT_LOC = {
    "circuit": ("全程赛道", "全程賽道", "フルコース"),
    "gp": ("大奖赛全程", "大獎賽全程", "GPフル"),
    "indy": ("印地短道", "印地短道", "インディ"),
    "club": ("俱乐部赛道", "俱樂部賽道", "クラブ"),
    "national": ("国家赛段", "國家賽段", "ナショナル"),
    "international": ("国际赛段", "國際賽段", "インターナショナル"),
    "short": ("短道布局", "短道佈局", "ショート"),
    "east": ("东赛道", "東賽道", "東コース"),
    "west": ("西赛道", "西賽道", "西コース"),
    "south": ("南赛道", "南賽道", "南コース"),
    "southern": ("南部赛段", "南部賽段", "サザン"),
    "bridge": ("经典大桥GP", "經典大橋GP", "ブリッジGP"),
    "sprint": ("冲刺赛道", "衝刺賽道", "スプリント"),
    "mullenbach": ("米伦巴赫短道", "米倫巴赫短道", "ミューレンバッハ"),
    "roadcourse": ("公路赛道", "公路賽道", "ロードコース"),
    "speedway": ("高速椭圆环道", "高速橢圓環道", "スピードウェイ"),
    "motogp": ("摩托GP布局", "摩托GP佈局", "MotoGP"),
    "hill": ("山地赛段", "山地賽段", "ヒル"),
    "oval": ("椭圆形赛道", "橢圓形賽道", "オーバル"),
    "jnr": ("青年短道", "青年短道", "ジュニア"),
    "sarthe": ("拉萨特24小时", "拉薩特24小時", "サルト24時間"),
    "dynamischkurs": ("动态测试道", "動態測試道", "ダイナミック"),
    "groberkurs": ("大环测试道", "大環測試道", "ロングコース"),
    "kleinerkurs": ("短环测试道", "短環測試道", "ショートコース"),
    "johnson": ("约翰逊俱乐部", "約翰遜俱樂部", "ジョンソン"),
    "school": ("学院短道", "學院短道", "スクール"),
    "tute": ("教学赛段", "教學賽段", "チュートリアル"),
    "formulae": ("电动方程式FE", "電動方程式FE", "フォーミュラE"),
}


def main() -> int:
    entries = rb.parse_romfs_entries(TRACKS_ROMFS)
    layouts = []
    with TRACKS_ROMFS.open("rb") as f:
        for rel, off, sz in sorted(entries):
            rl = rel.lower()
            if not rl.endswith(".spline"):
                continue
            parts = rel.split("/")
            # files/.depot/Tracks/<Venue>/<Variant>/<file>.spline
            if len(parts) < 6:
                continue
            venue = parts[3]
            variant = parts[4]
            if variant.lower() == "processed":
                continue
            f.seek(off)
            raw = f.read(sz)
            try:
                pts, length_m = parse_spline_points(raw)
                poly = resample_normalized_polygon(pts, NUM_PTS)
            except Exception as e:
                print(f"[WARN] Failed parsing {rel}: {e}")
                continue
            layouts.append((venue.lower(), variant.lower(), int(round(length_m)), poly))

    print(f"Extracted {len(layouts)} unique stock track layouts from {TRACKS_ROMFS.name}")

    lines = [
        "#pragma once",
        "// Auto-generated from stock RR3 tracks.romfs .spline files by tools/gen_stock_track_layouts.py.",
        "// Provides genuine 64-point 2D circuit layout polygons + exact lengths + Chinese/Japanese localization",
        "// for all 59 stock RR3 layouts (covering all 167 TOD tracks) with zero runtime disk I/O.",
        "#include <cctype>",
        "#include <cstdint>",
        "#include <cstdio>",
        "#include <cstring>",
        "",
        "namespace rr3 {",
        "",
        f"constexpr int kStockTrackPolyPts = {NUM_PTS};",
        "",
        "struct StockTrackLayoutData {",
        "    const char* venueLower;",
        "    const char* variantLower;",
        "    uint16_t lengthMeters;",
        f"    int8_t pts[{NUM_PTS} * 2];  // interleaved (x, y) in [-100, +100]",
        "};",
        "",
        "constexpr StockTrackLayoutData kStockTrackLayouts[] = {",
    ]

    for v_l, var_l, len_m, poly in layouts:
        flat = ",".join(f"{x},{y}" for x, y in poly)
        lines.append(f'    {{"{v_l}", "{var_l}", {len_m}u, {{{flat}}}}},')

    lines += [
        "};",
        "constexpr int kStockTrackLayoutCount = static_cast<int>(sizeof(kStockTrackLayouts) / sizeof(kStockTrackLayouts[0]));",
        "",
        "struct StockVenueLoc {",
        "    const char* venueLower;",
        "    const char* zhCn;",
        "    const char* zhTw;",
        "    const char* jaJp;",
        "};",
        "constexpr StockVenueLoc kStockVenueLocs[] = {",
    ]
    for vk, (cn, tw, jp, _al) in sorted(VENUE_LOC.items()):
        lines.append(f'    {{"{vk}", "{cn}", "{tw}", "{jp}"}},')
    lines += [
        "};",
        "constexpr int kStockVenueLocCount = static_cast<int>(sizeof(kStockVenueLocs) / sizeof(kStockVenueLocs[0]));",
        "",
        "struct StockVariantLoc {",
        "    const char* variantLower;",
        "    const char* zhCn;",
        "    const char* zhTw;",
        "    const char* jaJp;",
        "};",
        "constexpr StockVariantLoc kStockVariantLocs[] = {",
    ]
    for vk, (cn, tw, jp) in sorted(VARIANT_LOC.items()):
        lines.append(f'    {{"{vk}", "{cn}", "{tw}", "{jp}"}},')

    lines += [
        "};",
        "constexpr int kStockVariantLocCount = static_cast<int>(sizeof(kStockVariantLocs) / sizeof(kStockVariantLocs[0]));",
        "",
        "inline bool stockStrContainsCi(const char* hay, const char* needle) {",
        "    if (hay == nullptr || needle == nullptr || needle[0] == '\\0') return false;",
        "    const size_t nlen = std::strlen(needle);",
        "    for (const char* p = hay; *p != '\\0'; ++p) {",
        "        size_t k = 0;",
        "        while (k < nlen && p[k] != '\\0' &&",
        "               std::tolower(static_cast<unsigned char>(p[k])) ==",
        "                   std::tolower(static_cast<unsigned char>(needle[k]))) {",
        "            ++k;",
        "        }",
        "        if (k == nlen) return true;",
        "    }",
        "    return false;",
        "}",
        "",
        "inline bool stockStrEqCi(const char* a, const char* b) {",
        "    if (a == nullptr || b == nullptr) return false;",
        "    while (*a != '\\0' && *b != '\\0') {",
        "        if (std::tolower(static_cast<unsigned char>(*a)) !=",
        "            std::tolower(static_cast<unsigned char>(*b))) return false;",
        "        ++a; ++b;",
        "    }",
        "    return *a == '\\0' && *b == '\\0';",
        "}",
        "",
        "// Infer canonical (venueLower, variantLower) from TrackManager raw strings or English display name.",
        "inline const char* inferStockVenueKey(const char* rawVenue, const char* engName) {",
        "    if (rawVenue != nullptr && rawVenue[0] != '\\0') {",
        "        for (int i = 0; i < kStockVenueLocCount; ++i) {",
        "            if (stockStrEqCi(rawVenue, kStockVenueLocs[i].venueLower)) return kStockVenueLocs[i].venueLower;",
        "        }",
        "    }",
        "    const char* s = (engName != nullptr && engName[0] != '\\0') ? engName : (rawVenue ? rawVenue : \"\");",
        "    if (stockStrContainsCi(s, \"newyork2021\") || stockStrContainsCi(s, \"new york 2021\")) return \"newyork2021\";",
        "    if (stockStrContainsCi(s, \"new york\") || stockStrContainsCi(s, \"newyork\")) return \"newyork\";",
        "    if (stockStrContainsCi(s, \"brands\") || stockStrContainsCi(s, \"hatch\")) return \"brands_hatch\";",
        "    if (stockStrContainsCi(s, \"bathurst\") || stockStrContainsCi(s, \"panorama\")) return \"bathurst\";",
        "    if (stockStrContainsCi(s, \"catalunya\") || stockStrContainsCi(s, \"barcelona\")) return \"circuit_de_catalunya\";",
        "    if (stockStrContainsCi(s, \"daytona\")) return \"daytona\";",
        "    if (stockStrContainsCi(s, \"dubai\")) return \"dubai_autodrome\";",
        "    if (stockStrContainsCi(s, \"hockenheim\")) return \"hockenheim\";",
        "    if (stockStrContainsCi(s, \"hong kong\") || stockStrContainsCi(s, \"hongkong\")) return \"hongkong\";",
        "    if (stockStrContainsCi(s, \"indianapolis\")) return \"indianapolis\";",
        "    if (stockStrContainsCi(s, \"laguna\") || stockStrContainsCi(s, \"seca\")) return \"laguna_seca\";",
        "    if (stockStrContainsCi(s, \"leipzig\") || stockStrContainsCi(s, \"porsche test\")) return \"leipzig\";",
        "    if (stockStrContainsCi(s, \"melbourne\")) return \"melbourne\";",
        "    if (stockStrContainsCi(s, \"monza\")) return \"monza\";",
        "    if (stockStrContainsCi(s, \"nurburgring\") || stockStrContainsCi(s, \"nuerburgring\") || stockStrContainsCi(s, \"n\\xC3\\xBCrburgring\") || stockStrContainsCi(s, \"n\\xC3\\x9Crburgring\")) return \"nuerburgring\";",
        "    if (stockStrContainsCi(s, \"richmond\")) return \"richmond\";",
        "    if (stockStrContainsCi(s, \"silverstone\")) return \"silverstone\";",
        "    if (stockStrContainsCi(s, \"suzuka\")) return \"suzuka\";",
        "    if (stockStrContainsCi(s, \"singapore\") || stockStrContainsCi(s, \"marina bay\")) return \"singapore\";",
        "    if (stockStrContainsCi(s, \"yas\") || stockStrContainsCi(s, \"marina\") || stockStrContainsCi(s, \"abu dhabi\")) return \"yasmarina\";",
        "    if (stockStrContainsCi(s, \"brazil\") || stockStrContainsCi(s, \"interlagos\")) return \"brazil\";",
        "    if (stockStrContainsCi(s, \"cota\") || stockStrContainsCi(s, \"americas\")) return \"cota\";",
        "    if (stockStrContainsCi(s, \"le mans\") || stockStrContainsCi(s, \"lemans\") || stockStrContainsCi(s, \"24 heures\") || stockStrContainsCi(s, \"sarthe\")) return \"lemans\";",
        "    if (stockStrContainsCi(s, \"lime rock\") || stockStrContainsCi(s, \"limerock\")) return \"limerock\";",
        "    if (stockStrContainsCi(s, \"monaco\") || stockStrContainsCi(s, \"monte carlo\")) return \"monaco\";",
        "    if (stockStrContainsCi(s, \"berlin\")) return \"r3berlin\";",
        "    if (stockStrContainsCi(s, \"red bull\") || stockStrContainsCi(s, \"redbull\")) return \"redbull\";",
        "    if (stockStrContainsCi(s, \"sebring\")) return \"sebring\";",
        "    if (stockStrContainsCi(s, \"spa\")) return \"spa\";",
        "    return nullptr;",
        "}",
        "",
        "inline const char* inferStockVariantKey(const char* rawVar, const char* engName) {",
        "    if (rawVar != nullptr && rawVar[0] != '\\0') {",
        "        for (int i = 0; i < kStockVariantLocCount; ++i) {",
        "            if (stockStrEqCi(rawVar, kStockVariantLocs[i].variantLower)) return kStockVariantLocs[i].variantLower;",
        "        }",
        "    }",
        "    const char* s = (engName != nullptr && engName[0] != '\\0') ? engName : (rawVar ? rawVar : \"\");",
        "    if (stockStrContainsCi(s, \"sarthe\") || stockStrContainsCi(s, \"24 heures\")) return \"sarthe\";",
        "    if (stockStrContainsCi(s, \"mullenbach\") || stockStrContainsCi(s, \"m\\xC3\\xBCllenbach\") || stockStrContainsCi(s, \"m\\xC3\\x9Cllenbach\")) return \"mullenbach\";",
        "    if (stockStrContainsCi(s, \"sprint\")) return \"sprint\";",
        "    if (stockStrContainsCi(s, \"bridge\")) return \"bridge\";",
        "    if (stockStrContainsCi(s, \"southern\")) return \"southern\";",
        "    if (stockStrContainsCi(s, \"international\")) return \"international\";",
        "    if (stockStrContainsCi(s, \"national\")) return \"national\";",
        "    if (stockStrContainsCi(s, \"motogp\")) return \"motogp\";",
        "    if (stockStrContainsCi(s, \"road course\") || stockStrContainsCi(s, \"roadcourse\")) return \"roadcourse\";",
        "    if (stockStrContainsCi(s, \"speedway\")) return \"speedway\";",
        "    if (stockStrContainsCi(s, \"dynamisch\") || stockStrContainsCi(s, \"dynamic\")) return \"dynamischkurs\";",
        "    if (stockStrContainsCi(s, \"grober\") || stockStrContainsCi(s, \"gro\\xC3\\x9F\" \"er\") || stockStrContainsCi(s, \"long\")) return \"groberkurs\";",
        "    if (stockStrContainsCi(s, \"kleiner\")) return \"kleinerkurs\";",
        "    if (stockStrContainsCi(s, \"johnson\")) return \"johnson\";",
        "    if (stockStrContainsCi(s, \"school\")) return \"school\";",
        "    if (stockStrContainsCi(s, \"formula e\") || stockStrContainsCi(s, \"formulae\")) return \"formulae\";",
        "    if (stockStrContainsCi(s, \"club\")) return \"club\";",
        "    if (stockStrContainsCi(s, \"short\")) return \"short\";",
        "    if (stockStrContainsCi(s, \"east\")) return \"east\";",
        "    if (stockStrContainsCi(s, \"west\")) return \"west\";",
        "    if (stockStrContainsCi(s, \"south\")) return \"south\";",
        "    if (stockStrContainsCi(s, \"hill\")) return \"hill\";",
        "    if (stockStrContainsCi(s, \"oval\")) return \"oval\";",
        "    if (stockStrContainsCi(s, \"junior\") || stockStrContainsCi(s, \"jnr\")) return \"jnr\";",
        "    if (stockStrContainsCi(s, \"indy\")) return \"indy\";",
        "    if (stockStrContainsCi(s, \"tute\") || stockStrContainsCi(s, \"tutorial\")) return \"tute\";",
        "    if (stockStrContainsCi(s, \"gp\") || stockStrContainsCi(s, \"grand prix\")) return \"gp\";",
        "    return \"circuit\";",
        "}",
        "",
        "inline const StockTrackLayoutData* findStockTrackLayout(const char* rawVenue,",
        "                                                        const char* rawVariant,",
        "                                                        const char* engName) {",
        "    const char* vk = inferStockVenueKey(rawVenue, engName);",
        "    if (vk == nullptr) return nullptr;",
        "    const char* varK = inferStockVariantKey(rawVariant, engName);",
        "    // 1. Exact venue + variant match",
        "    for (int i = 0; i < kStockTrackLayoutCount; ++i) {",
        "        if (std::strcmp(kStockTrackLayouts[i].venueLower, vk) == 0 &&",
        "            std::strcmp(kStockTrackLayouts[i].variantLower, varK) == 0) {",
        "            return &kStockTrackLayouts[i];",
        "        }",
        "    }",
        "    // 2. Special case: Monza Road Course -> monza/circuit; Le Mans -> lemans/sarthe",
        "    if (std::strcmp(vk, \"monza\") == 0 && std::strcmp(varK, \"roadcourse\") == 0) {",
        "        for (int i = 0; i < kStockTrackLayoutCount; ++i) {",
        "            if (std::strcmp(kStockTrackLayouts[i].venueLower, \"monza\") == 0 &&",
        "                std::strcmp(kStockTrackLayouts[i].variantLower, \"circuit\") == 0) return &kStockTrackLayouts[i];",
        "        }",
        "    }",
        "    // 3. Fallback: first layout belonging to the same venue (e.g. gp or circuit)",
        "    for (int i = 0; i < kStockTrackLayoutCount; ++i) {",
        "        if (std::strcmp(kStockTrackLayouts[i].venueLower, vk) == 0) {",
        "            return &kStockTrackLayouts[i];",
        "        }",
        "    }",
        "    return nullptr;",
        "}",
        "",
        "// Format localized stock track display name (langIdx: 0=zhCN, 1=zhTW, 2=En, 3=Ja).",
        "inline void formatLocalizedStockTrackName(const char* rawVenue, const char* rawVariant,",
        "                                          const char* engName, int langIdx,",
        "                                          char* out, size_t outSize) {",
        "    if (out == nullptr || outSize == 0) return;",
        "    if (langIdx == 2) {",
        "        std::snprintf(out, outSize, \"%s\", engName != nullptr ? engName : \"\");",
        "        return;",
        "    }",
        "    const char* vk = inferStockVenueKey(rawVenue, engName);",
        "    if (vk == nullptr) {",
        "        std::snprintf(out, outSize, \"%s\", engName != nullptr ? engName : \"\");",
        "        return;",
        "    }",
        "    const char* venueLoc = nullptr;",
        "    for (int i = 0; i < kStockVenueLocCount; ++i) {",
        "        if (std::strcmp(kStockVenueLocs[i].venueLower, vk) == 0) {",
        "            venueLoc = (langIdx == 1) ? kStockVenueLocs[i].zhTw",
        "                                      : (langIdx == 3 ? kStockVenueLocs[i].jaJp : kStockVenueLocs[i].zhCn);",
        "            break;",
        "        }",
        "    }",
        "    if (venueLoc == nullptr) {",
        "        std::snprintf(out, outSize, \"%s\", engName != nullptr ? engName : \"\");",
        "        return;",
        "    }",
        "    const char* varK = inferStockVariantKey(rawVariant, engName);",
        "    const char* varLoc = nullptr;",
        "    // Omit redundant '全程赛道' when venue only has one single layout",
        "    int venueLayoutCnt = 0;",
        "    for (int i = 0; i < kStockTrackLayoutCount; ++i) {",
        "        if (std::strcmp(kStockTrackLayouts[i].venueLower, vk) == 0) ++venueLayoutCnt;",
        "    }",
        "    if (venueLayoutCnt > 1 || std::strcmp(varK, \"circuit\") != 0) {",
        "        for (int i = 0; i < kStockVariantLocCount; ++i) {",
        "            if (std::strcmp(kStockVariantLocs[i].variantLower, varK) == 0) {",
        "                varLoc = (langIdx == 1) ? kStockVariantLocs[i].zhTw",
        "                                        : (langIdx == 3 ? kStockVariantLocs[i].jaJp : kStockVariantLocs[i].zhCn);",
        "                break;",
        "            }",
        "        }",
        "    }",
        "    // Detect Time of Day suffix from English name",
        "    const char* todLoc = nullptr;",
        "    if (stockStrContainsCi(engName, \"night\")) {",
        "        todLoc = (langIdx == 1) ? \"夜間\" : (langIdx == 3 ? \"夜間\" : \"夜间\");",
        "    } else if (stockStrContainsCi(engName, \"sunset\") || stockStrContainsCi(engName, \"evening\") || stockStrContainsCi(engName, \"dusk\")) {",
        "        todLoc = (langIdx == 1) ? \"黃昏\" : (langIdx == 3 ? \"夕暮れ\" : \"黄昏\");",
        "    } else if (stockStrContainsCi(engName, \"morning\") || stockStrContainsCi(engName, \"dawn\")) {",
        "        todLoc = (langIdx == 1) ? \"清晨\" : (langIdx == 3 ? \"早朝\" : \"清晨\");",
        "    } else if (stockStrContainsCi(engName, \"overcast\")) {",
        "        todLoc = (langIdx == 1) ? \"陰天\" : (langIdx == 3 ? \"曇天\" : \"阴天\");",
        "    } else if (stockStrContainsCi(engName, \"afternoon\")) {",
        "        todLoc = (langIdx == 1) ? \"午後\" : (langIdx == 3 ? \"午後\" : \"午后\");",
        "    }",
        "    if (varLoc != nullptr && todLoc != nullptr) {",
        "        std::snprintf(out, outSize, \"%s · %s (%s)\", venueLoc, varLoc, todLoc);",
        "    } else if (varLoc != nullptr) {",
        "        std::snprintf(out, outSize, \"%s · %s\", venueLoc, varLoc);",
        "    } else if (todLoc != nullptr) {",
        "        std::snprintf(out, outSize, \"%s (%s)\", venueLoc, todLoc);",
        "    } else {",
        "        std::snprintf(out, outSize, \"%s\", venueLoc);",
        "    }",
        "}",
        "",
        "}  // namespace rr3",
        "",
    ]

    OUT_HPP.write_text("\n".join(lines), encoding="utf-8")
    print(f"Wrote {OUT_HPP} ({OUT_HPP.stat().st_size:,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
