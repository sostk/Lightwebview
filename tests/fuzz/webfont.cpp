// SPDX-License-Identifier: MIT
// Damages fonts and builds them, for a run under the address and undefined behaviour sanitizers (tests/fuzz/run.sh).
// What comes out is drawn with the kit's font code, which trusts it.
#include "render/webfont.hpp"
#include "wnk/render/font.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <random>

int main(int argc, char **argv) {
    std::mt19937 rnd(static_cast<unsigned>(std::atoi(argv[1])));
    const int rounds = std::atoi(argv[2]);
    int built = 0, refused = 0;
    double slowest = 0;
    for (int a = 3; a < argc; ++a) {
        std::ifstream in(argv[a], std::ios::binary);
        const std::string file((std::istreambuf_iterator<char>(in)), {});
        const auto whole = lwv::render::unpack_font(file, nullptr);
        for (int i = 0; i < rounds; ++i) {
            // One in eight is damaged as it came (packed), the rest inside.
            const bool packed = i % 8 == 0 || !whole;
            std::string d = packed ? file : std::string(whole->begin(), whole->end());
            const size_t tables = 12 + 16 * 24;
            if (i > 0)
                for (int n = 1 + static_cast<int>(rnd() % 12); n > 0; --n) {
                    const size_t at = rnd() % 3 == 0 ? rnd() % std::min(d.size(), tables) : rnd() % d.size();
                    static const unsigned char kOdd[] = {0, 1, 0x7F, 0x80, 0xFF};
                    d[at] = static_cast<char>(rnd() % 2 != 0 ? kOdd[rnd() % 5] : rnd());
                }
            if (rnd() % 20 == 0) d.resize(rnd() % d.size() + 1);
            const auto t0 = std::chrono::steady_clock::now();
            const auto font = packed ? lwv::render::unpack_font(d, nullptr) : std::make_shared<const std::vector<uint8_t>>(d.begin(), d.end());
            const auto ttf = font ? lwv::render::build_font(*font, static_cast<float>(rnd() % 1000), static_cast<float>(rnd() % 100), rnd() % 4 == 0, nullptr, nullptr) : nullptr;
            slowest = std::max(slowest, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            if (!ttf) {
                ++refused;
                continue;
            }
            ++built;
            const auto face = wnk::render::FontFace::from_bytes(*ttf);
            if (!face) {
                std::printf("a font built that does not open\n");
                return 1;
            }
            (void)face->measure("The quick fox \xD0\x96 1234", 20);
            for (int g = 0; g < 40; ++g) (void)face->rasterize(static_cast<int>(rnd() % 300), 24);
        }
    }
    std::printf("%d built, %d refused, slowest %.0f ms\n", built, refused, slowest);
}
