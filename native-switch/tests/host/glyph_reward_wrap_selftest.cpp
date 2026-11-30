// Body and signed near-zero width from 1118b guest-view:87314-87317.
// Advances below are deterministic test inputs, not measurements of the font.
#include "rr3/glyph_wrap.hpp"
#include <cassert>
#include <cstdio>

int main() {
    using namespace rr3::glyphwrap;
    constexpr char32_t body[] = U"恭喜 - 您获取了 4 金币！";
    constexpr size_t n = sizeof(body) / sizeof(body[0]) - 1;
    Item items[n];
    for (size_t i = 0; i < n; ++i)
        items[i] = {static_cast<uint32_t>(body[i]), body[i] == ' ' ? 35.f : 140.f, body[i] == ' '};
    Line lines[n];
    const float narrow[] = {0.f, -0.f, -38.f, 0.9f};
    for (float raw : narrow) {
        auto spec = wrapSpec(true, raw);
        assert(spec.wrap && spec.width == 0.f);
        const size_t count = breakLines(items, n, spec.width, spec.wrap, lines, n);
        size_t seen = 0;
        for (size_t l = 0; l < count; ++l) {
            while (seen < n && items[seen].isSpace) ++seen;
            assert(lines[l].first == seen && lines[l].end == seen + 1);
            assert(lines[l].width == 140.f);
            ++seen;
        }
        assert(seen == n && count == 11);
    }

    auto plain = wrapSpec(false, 0.f);
    assert(!plain.wrap && breakLines(items, n, plain.width, plain.wrap, lines, n) == 1);
    assert(lines[0].first == 0 && lines[0].end == n && lines[0].width == 1680.f);
    assert(!wrapSpec(true, kMaxWrapWidth).wrap);

    // A word that exceeds a positive width must not repeat the preceding chunk.
    Item latin[] = {{'A', 5.f, false}, {'B', 5.f, false}, {'C', 5.f, false}, {'D', 5.f, false}};
    auto normal = wrapSpec(true, 10.9f);
    assert(normal.wrap && normal.width == 10.f);
    assert(breakLines(latin, 4, normal.width, normal.wrap, lines, n) == 2);
    for (size_t l = 0; l < 2; ++l)
        assert(lines[l].first == l * 2 && lines[l].end == l * 2 + 2 && lines[l].width == 10.f);

    Item hard[] = {{'A', 5.f, false}, {'\r', 0.f, true}, {'\n', 0.f, true}, {'\n', 0.f, true},
                   {'B', 5.f, false}, {'\n', 0.f, true}};
    assert(breakLines(hard, 6, 10.f, true, lines, n) == 4);
    const Line expected[] = {{0, 1, 5.f}, {3, 3, 0.f}, {4, 5, 5.f}, {6, 6, 0.f}};
    for (size_t l = 0; l < 4; ++l)
        assert(lines[l].first == expected[l].first && lines[l].end == expected[l].end &&
               lines[l].width == expected[l].width);
    std::puts("PASS: reward paragraph widths, plain labels, emergency and hard line breaks");
}
