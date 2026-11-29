// Host test for src/jpeg_dc_luma.cpp. Built and run by run.sh (with ASan/UBSan).
//
//  1. Accuracy: every <name>.jpg in the sample directory is decoded and compared
//     with <name>.dc (libjpeg's own 1/8 DC-only decode, must match within 1) and
//     <name>.avg (8x8 mean of the full decode; differs only where the IDCT clips).
//  2. Robustness: truncations, bit flips, byte overwrites, inserted markers and
//     deleted chunks of every sample, decoded into an output buffer of EXACTLY the
//     reported size on the heap, so ASan flags any out-of-bounds read or write.
//     The only requirement there is "no crash, a valid result code".
//  3. Speed: decode time per sample (meaningful only in the non-sanitized build),
//     optionally against tjpgd R0.01b (the decoder behind the ESP32 ROM / esp_jpeg)
//     when built with -DWITH_TJPGD, see run.sh.

#include "jpeg_dc_luma.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <random>
#include <string>
#include <vector>

#ifdef WITH_TJPGD
extern "C" {
#include "tjpgd.h"
}
#endif

static int g_fail = 0;
#define CHECK(cond, ...) do { if (!(cond)) { std::printf("FAIL: " __VA_ARGS__); std::printf("\n"); g_fail++; } } while (0)

static bool readFile(const std::string& p, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out.resize((size_t)n);
    bool ok = std::fread(out.data(), 1, (size_t)n, f) == (size_t)n;
    std::fclose(f);
    return ok;
}

static bool readRef(const std::string& p, int& w, int& h, std::vector<uint8_t>& px) {
    std::vector<uint8_t> raw;
    if (!readFile(p, raw) || raw.size() < 8) return false;
    uint32_t ww, hh;
    std::memcpy(&ww, raw.data(), 4);
    std::memcpy(&hh, raw.data() + 4, 4);
    w = (int)ww; h = (int)hh;
    px.assign(raw.begin() + 8, raw.end());
    return px.size() == (size_t)w * (size_t)h;
}

static std::vector<std::string> listJpegs(const std::string& dir) {
    std::vector<std::string> v;
    DIR* d = opendir(dir.c_str());
    if (!d) return v;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n.size() > 4 && n.substr(n.size() - 4) == ".jpg") v.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(v.begin(), v.end());
    return v;
}

static JpegDcWork g_work;

// Decode into a heap buffer of exactly the size the header announces (ASan bound).
static JpegDcResult decodeExact(const std::vector<uint8_t>& jpg, std::vector<uint8_t>* keep,
                                int* w, int* h) {
    // First pass with a big buffer only to learn the size; second pass bounded.
    static std::vector<uint8_t> big(4096 * 4096);
    int ow = 0, oh = 0;
    JpegDcResult r = jpegDcLumaDecode(jpg.data(), jpg.size(), big.data(), big.size(), &ow, &oh, &g_work);
    if (ow <= 0 || oh <= 0 || (size_t)ow * oh > big.size()) {
        if (w) *w = ow;
        if (h) *h = oh;
        return r;
    }
    size_t n = (size_t)ow * (size_t)oh;
    uint8_t* exact = (uint8_t*)std::malloc(n);
    // The input also lives in an exact-size heap block so over-reads are caught.
    uint8_t* in = (uint8_t*)std::malloc(jpg.size() ? jpg.size() : 1);
    if (!jpg.empty()) std::memcpy(in, jpg.data(), jpg.size());
    r = jpegDcLumaDecode(in, jpg.size(), exact, n, &ow, &oh, &g_work);
    if (keep) keep->assign(exact, exact + n);
    std::free(in);
    std::free(exact);
    if (w) *w = ow;
    if (h) *h = oh;
    return r;
}

// skipEdge: leave out the last row and column. When the image size is not a
// multiple of 8 those blocks are partial: the encoder fills them with replicated
// edge pixels, which the DC mean includes and an average of the real pixels does not.
static void compare(const char* what, const std::string& name, const std::vector<uint8_t>& got,
                    const std::vector<uint8_t>& ref, int w, int h, bool skipEdge,
                    int maxAllowed, double meanAllowed) {
    int maxd = 0;
    double sum = 0;
    size_t over1 = 0;
    size_t cnt = 0;
    for (size_t i = 0; i < ref.size(); i++) {
        if (skipEdge && ((int)(i % w) == w - 1 || (int)(i / w) == h - 1)) continue;
        cnt++;
        int d = std::abs((int)got[i] - (int)ref[i]);
        if (d > maxd) maxd = d;
        if (d > 1) over1++;
        sum += d;
    }
    double mean = cnt ? sum / (double)cnt : 0;
    std::printf("    vs %-4s max|d|=%3d mean|d|=%.3f  >1: %zu of %zu\n", what, maxd, mean, over1, cnt);
    CHECK(maxd <= maxAllowed, "%s: max diff %d vs %s > %d", name.c_str(), maxd, what, maxAllowed);
    CHECK(mean <= meanAllowed, "%s: mean diff %.3f vs %s > %.3f", name.c_str(), mean, what, meanAllowed);
}

#ifdef WITH_TJPGD
struct TjIo { const uint8_t* p; size_t len, pos; uint8_t* out; int ow; };
static UINT tjIn(JDEC* jd, BYTE* buf, UINT n) {
    TjIo* io = (TjIo*)jd->device;
    size_t left = io->len - io->pos;
    if (n > left) n = (UINT)left;
    if (buf) std::memcpy(buf, io->p + io->pos, n);
    io->pos += n;
    return n;
}
static UINT tjOut(JDEC* jd, void* bmp, JRECT* r) {
    // RGB888 -> luma, like esp_jpeg's RGB565 callback does per pixel (cost class).
    TjIo* io = (TjIo*)jd->device;
    const uint8_t* s = (const uint8_t*)bmp;
    for (int y = r->top; y <= r->bottom; y++)
        for (int x = r->left; x <= r->right; x++, s += 3)
            if (x < io->ow) io->out[y * io->ow + x] = (uint8_t)((77 * s[0] + 150 * s[1] + 29 * s[2]) >> 8);
    return 1;
}
static double benchTjpgd(const std::vector<uint8_t>& jpg, int ow, int oh, int iters) {
    std::vector<uint8_t> out((size_t)ow * oh + 64);
    // esp_jpeg passes 3100 B on the ESP32; tjpgd R0.01 sizes its tables with `long`,
    // which is 64-bit on the host, so give it room.
    alignas(8) static uint8_t pool[8192];
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < iters; i++) {
        TjIo io{jpg.data(), jpg.size(), 0, out.data(), ow};
        JDEC jd;
        if (jd_prepare(&jd, tjIn, pool, sizeof(pool), &io) != JDR_OK) return -1;
        if (jd_decomp(&jd, tjOut, 3) != JDR_OK) return -1;
    }
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / iters;
}
#endif

static void fuzz(const std::string& name, const std::vector<uint8_t>& jpg, std::mt19937& rng, int rounds) {
    size_t counts[4] = {0, 0, 0, 0};
    auto run = [&](const std::vector<uint8_t>& v) {
        int w, h;
        JpegDcResult r = decodeExact(v, nullptr, &w, &h);
        CHECK(r >= JDC_OK && r <= JDC_TOO_BIG, "%s: bad result code %d", name.c_str(), (int)r);
        counts[r]++;
    };
    // Truncation at many points, including inside the headers.
    size_t step = jpg.size() / 64 + 1;
    for (size_t n = 0; n < jpg.size(); n += step) run(std::vector<uint8_t>(jpg.begin(), jpg.begin() + n));
    for (size_t n = 0; n < 700 && n < jpg.size(); n += 3) run(std::vector<uint8_t>(jpg.begin(), jpg.begin() + n));
    run(std::vector<uint8_t>(jpg.begin(), jpg.end() - 2));   // no EOI
    for (int i = 0; i < rounds; i++) {
        std::vector<uint8_t> v = jpg;
        int kind = (int)(rng() % 6);
        // Bias half the mutations into the header (first ~700 bytes), where a
        // single wrong byte changes table layout, dimensions or segment lengths.
        size_t lim = (rng() & 1) ? std::min<size_t>(v.size(), 700) : v.size();
        size_t at = rng() % lim;
        switch (kind) {
            case 0: v[at] ^= (uint8_t)(1u << (rng() % 8)); break;
            case 1: for (int k = 0; k < 8; k++) v[rng() % lim] = (uint8_t)rng(); break;
            case 2: v.insert(v.begin() + at, {0xFF, (uint8_t)(0xC0 + rng() % 0x40)}); break;
            case 3: { size_t n = std::min<size_t>(rng() % 4096 + 1, v.size() - at);
                      v.erase(v.begin() + at, v.begin() + at + n); } break;
            case 4: v[at] = 0xFF; break;
            case 5: { size_t a = rng() % v.size(), b = rng() % v.size();   // swap two chunks
                      for (int k = 0; k < 64 && a + k < v.size() && b + k < v.size(); k++)
                          std::swap(v[a + k], v[b + k]); } break;
        }
        run(v);
    }
    std::printf("    fuzz: ok=%zu unsupported=%zu corrupt=%zu too_big=%zu\n",
                counts[0], counts[1], counts[2], counts[3]);
}

int main(int argc, char** argv) {
    std::string dir = argc > 1 ? argv[1] : "out";
    int fuzzRounds = argc > 2 ? std::atoi(argv[2]) : 2000;
    bool bench = argc > 3 && std::string(argv[3]) == "bench";

    std::vector<std::string> files = listJpegs(dir);
    for (auto& f : listJpegs(dir + "/extra")) files.push_back(f);
    CHECK(!files.empty(), "no samples in %s (run gen_samples.py)", dir.c_str());
    std::mt19937 rng(12345);

    for (const std::string& f : files) {
        std::string base = f.substr(0, f.size() - 4);
        std::vector<uint8_t> jpg;
        CHECK(readFile(f, jpg), "cannot read %s", f.c_str());
        std::string exp;
        { std::vector<uint8_t> e; if (readFile(base + ".exp", e)) exp.assign(e.begin(), e.end()); }
        bool expectOk = exp.rfind("ok", 0) == 0;

        std::vector<uint8_t> got;
        int w = 0, h = 0;
        JpegDcResult r = decodeExact(jpg, &got, &w, &h);
        std::printf("%s (%zu B): %s %dx%d\n", f.c_str(), jpg.size(), jpegDcResultName(r), w, h);
        if (!expectOk) {
            CHECK(r == JDC_UNSUPPORTED, "%s: expected unsupported, got %s", f.c_str(), jpegDcResultName(r));
        } else {
            CHECK(r == JDC_OK, "%s: expected ok, got %s", f.c_str(), jpegDcResultName(r));
            int rw, rh;
            std::vector<uint8_t> ref;
            if (r == JDC_OK && readRef(base + ".dc", rw, rh, ref)) {
                CHECK(rw == w && rh == h, "%s: size %dx%d vs ref %dx%d", f.c_str(), w, h, rw, rh);
                if (rw == w && rh == h) compare("dc", f, got, ref, w, h, false, 1, 0.05);
            }
            if (r == JDC_OK && readRef(base + ".avg", rw, rh, ref) && rw == w && rh == h) {
                // Same quantity up to IDCT clipping/rounding: tight mean, loose max
                // (a block straddling pure black/white loses what the IDCT clips).
                compare("avg", f, got, ref, w, h, w > 1 && h > 1, 40, 1.0);
            }
            // Too-small output buffer must be refused, not overrun.
            if (r == JDC_OK && (size_t)w * h > 1) {
                std::vector<uint8_t> small((size_t)w * h - 1);
                JpegDcResult r2 = jpegDcLumaDecode(jpg.data(), jpg.size(), small.data(), small.size(),
                                                   nullptr, nullptr, &g_work);
                CHECK(r2 == JDC_TOO_BIG, "%s: small buffer gave %s", f.c_str(), jpegDcResultName(r2));
            }
        }

        if (bench && r == JDC_OK) {
            int iters = jpg.size() > 100000 ? 20 : 100;
            std::vector<uint8_t> out((size_t)w * h);
            auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < iters; i++)
                jpegDcLumaDecode(jpg.data(), jpg.size(), out.data(), out.size(), nullptr, nullptr, &g_work);
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / iters;
#ifdef WITH_TJPGD
            double tj = benchTjpgd(jpg, w, h, iters);
            if (tj > 0) std::printf("    bench: dc %.2f ms, tjpgd 1/8 %.2f ms, ratio %.1fx\n", ms, tj, tj / ms);
            else        std::printf("    bench: dc %.2f ms, tjpgd failed on this file\n", ms);
#else
            std::printf("    bench: dc %.2f ms\n", ms);
#endif
        }

        if (fuzzRounds > 0) fuzz(f, jpg, rng, fuzzRounds);
    }

    // Degenerate inputs.
    uint8_t tiny[4] = {0xFF, 0xD8, 0xFF, 0xD9};
    uint8_t o[4];
    CHECK(jpegDcLumaDecode(tiny, 4, o, 4, nullptr, nullptr, &g_work) == JDC_CORRUPT, "SOI+EOI");
    CHECK(jpegDcLumaDecode(nullptr, 0, o, 4, nullptr, nullptr, &g_work) == JDC_CORRUPT, "null");
    CHECK(jpegDcLumaDecode(tiny, 2, o, 4, nullptr, nullptr, &g_work) == JDC_CORRUPT, "2 bytes");

    std::printf(g_fail ? "\n%d FAILURES\n" : "\nALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}
