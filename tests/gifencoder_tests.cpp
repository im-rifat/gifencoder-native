// Regression tests for the GifEncoder C API.
// Output is decoded with a small independent GIF decoder below so the checks do not
// depend on encoder internals.

#include "GifEncoder.hpp"
#include "../src/FrameLimits.hpp"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <signal.h>
#include <unistd.h>
#define GIFENC_TESTS_HAVE_PIPE 1
#endif

#include <algorithm>
#include <cmath>
#include <thread>
#include <vector>

typedef std::vector<uint8_t> Bytes;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

// -------------------- Minimal GIF decoder --------------------

struct DecodedFrame {
    int x, y, w, h;
    int delay;       // hundredths of a second
    int dispose;
    int transparent; // transparent index, -1 if none
    Bytes palette;   // RGB triplets (local or global)
    Bytes indices;
};

struct DecodedGif {
    int width, height;
    int loop; // -1 if no NETSCAPE extension
    std::vector<DecodedFrame> frames;
};

static bool lzwDecode(const Bytes& data, int minCodeSize, size_t pixelCount, Bytes* out) {
    if (minCodeSize < 2 || minCodeSize > 8) return false;
    const int clearCode = 1 << minCodeSize;
    const int eoiCode = clearCode + 1;
    std::vector<int> prefix(4096, -1);
    Bytes suffix(4096, 0), first(4096, 0);
    for (int i = 0; i < clearCode; i++) { suffix[i] = (uint8_t)i; first[i] = (uint8_t)i; }

    int codeSize = minCodeSize + 1;
    int next = clearCode + 2;
    int prev = -1;
    size_t bitPos = 0;
    const size_t totalBits = data.size() * 8;
    Bytes stack;
    out->clear();

    while (bitPos + codeSize <= totalBits) {
        int code = 0;
        for (int b = 0; b < codeSize; b++, bitPos++) {
            if (data[bitPos >> 3] & (1 << (bitPos & 7))) code |= 1 << b;
        }
        if (code == clearCode) {
            codeSize = minCodeSize + 1;
            next = clearCode + 2;
            prev = -1;
            continue;
        }
        if (code == eoiCode) break;
        if (prev == -1) {
            if (code >= clearCode) return false;
            out->push_back((uint8_t)code);
            prev = code;
            continue;
        }
        uint8_t k;
        int walk;
        if (code < next) {
            k = first[code];
            walk = code;
            stack.clear();
        } else if (code == next) {
            k = first[prev];
            walk = prev;
            stack.assign(1, k);
        } else {
            return false;
        }
        while (walk != -1) { stack.push_back(suffix[walk]); walk = prefix[walk]; }
        for (size_t i = stack.size(); i-- > 0;) out->push_back(stack[i]);
        if (next < 4096) {
            prefix[next] = prev;
            suffix[next] = k;
            first[next] = first[prev];
            next++;
            if (next == (1 << codeSize) && codeSize < 12) codeSize++;
        }
        prev = code;
    }
    return out->size() == pixelCount;
}

static bool decodeGif(const Bytes& gif, DecodedGif* result) {
    size_t p = 0;
    const size_t n = gif.size();
    if (n < 13 || memcmp(&gif[0], "GIF89a", 6) != 0) return false;
    p = 6;
    result->width = gif[p] | (gif[p + 1] << 8);
    result->height = gif[p + 2] | (gif[p + 3] << 8);
    const int lsdFlags = gif[p + 4];
    p += 7;
    result->loop = -1;
    result->frames.clear();

    Bytes globalPalette;
    if (lsdFlags & 0x80) {
        size_t sz = 3u << ((lsdFlags & 7) + 1);
        if (p + sz > n) return false;
        globalPalette.assign(gif.begin() + p, gif.begin() + p + sz);
        p += sz;
    }

    int delay = 0, dispose = 0, transparent = -1;
    while (p < n) {
        const uint8_t block = gif[p++];
        if (block == 0x3B) return true;
        if (block == 0x21) {
            if (p >= n) return false;
            const uint8_t label = gif[p++];
            Bytes ext;
            while (p < n && gif[p] != 0) {
                size_t len = gif[p++];
                if (p + len > n) return false;
                ext.insert(ext.end(), gif.begin() + p, gif.begin() + p + len);
                p += len;
            }
            p++; // block terminator
            if (label == 0xF9 && ext.size() >= 4) {
                dispose = (ext[0] >> 2) & 7;
                delay = ext[1] | (ext[2] << 8);
                transparent = (ext[0] & 1) ? ext[3] : -1;
            } else if (label == 0xFF && ext.size() >= 14 && memcmp(&ext[0], "NETSCAPE2.0", 11) == 0) {
                result->loop = ext[12] | (ext[13] << 8);
            }
        } else if (block == 0x2C) {
            if (p + 9 > n) return false;
            DecodedFrame f;
            f.x = gif[p] | (gif[p + 1] << 8);
            f.y = gif[p + 2] | (gif[p + 3] << 8);
            f.w = gif[p + 4] | (gif[p + 5] << 8);
            f.h = gif[p + 6] | (gif[p + 7] << 8);
            const int flags = gif[p + 8];
            p += 9;
            if (flags & 0x40) return false; // interlace is never produced by this encoder
            if (flags & 0x80) {
                size_t sz = 3u << ((flags & 7) + 1);
                if (p + sz > n) return false;
                f.palette.assign(gif.begin() + p, gif.begin() + p + sz);
                p += sz;
            } else {
                f.palette = globalPalette;
            }
            if (p >= n) return false;
            const int minCodeSize = gif[p++];
            Bytes data;
            while (p < n && gif[p] != 0) {
                size_t len = gif[p++];
                if (p + len > n) return false;
                data.insert(data.end(), gif.begin() + p, gif.begin() + p + len);
                p += len;
            }
            p++;
            if (!lzwDecode(data, minCodeSize, (size_t)f.w * f.h, &f.indices)) return false;
            f.delay = delay;
            f.dispose = dispose;
            f.transparent = transparent;
            result->frames.push_back(f);
            delay = 0; dispose = 0; transparent = -1;
        } else {
            return false;
        }
    }
    return false; // missing trailer
}

// Expands a decoded frame to BGR so it can be compared with encoder input.
static Bytes frameToBgr(const DecodedFrame& f) {
    Bytes out((size_t)f.w * f.h * 3);
    for (size_t i = 0; i < f.indices.size(); i++) {
        const uint8_t* c = &f.palette[(size_t)f.indices[i] * 3];
        out[i * 3 + 0] = c[2];
        out[i * 3 + 1] = c[1];
        out[i * 3 + 2] = c[0];
    }
    return out;
}

// -------------------- Encoding helpers --------------------

struct EncodeOptions {
    int delayMs;
    int repeat;      // -1 = not set
    int transparent; // -1 = not set
    int quality;     // 0 = default
    int dither;      // -1 = not set
    int sizeW, sizeH; // 0 = not set
    EncodeOptions()
        : delayMs(100), repeat(0), transparent(-1), quality(0), dither(-1), sizeW(0), sizeH(0) {}
};

struct Frame {
    Bytes bgr;
    int w, h;
};

static bool readStream(FILE* f, Bytes* out) {
    if (fseek(f, 0, SEEK_END) != 0) return false;
    long size = ftell(f);
    if (size < 0 || fseek(f, 0, SEEK_SET) != 0) return false;
    out->resize((size_t)size);
    return size == 0 || fread(&(*out)[0], 1, (size_t)size, f) == (size_t)size;
}

// Encodes frames into memory. Returns false if any API call reports failure.
static bool encodeFrames(const std::vector<Frame>& frames, const EncodeOptions& opt, Bytes* out) {
    GifEncoder* e = GifEncoder_create();
    if (!e) return false;
    FILE* f = tmpfile();
    if (!f) { GifEncoder_destroy(e); return false; }
    if (opt.sizeW > 0) GifEncoder_setSize(e, opt.sizeW, opt.sizeH);
    GifEncoder_setDelay(e, opt.delayMs);
    if (opt.repeat >= 0) GifEncoder_setRepeat(e, opt.repeat);
    if (opt.transparent >= 0) GifEncoder_setTransparent(e, opt.transparent);
    if (opt.quality > 0) GifEncoder_setQuality(e, opt.quality);
#ifndef GIFENC_TESTS_BASELINE_API
    if (opt.dither >= 0) GifEncoder_setDither(e, opt.dither);
#endif
    bool ok = GifEncoder_startStream(e, f) == 1;
    for (size_t i = 0; ok && i < frames.size(); i++) {
        Bytes copy(frames[i].bgr); // the API takes a non-const pointer
        ok = GifEncoder_addFrame(e, copy.empty() ? NULL : &copy[0], frames[i].w, frames[i].h) == 1;
    }
    ok = (GifEncoder_finish(e) == 1) && ok;
    ok = ok && readStream(f, out);
    fclose(f);
    GifEncoder_destroy(e);
    return ok;
}

static uint64_t fnv1a(const Bytes& b) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < b.size(); i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}

// -------------------- Fixtures (integer-only, platform independent) --------------------

static Frame makeGradient(int w, int h) {
    Frame f; f.w = w; f.h = h; f.bgr.resize((size_t)w * h * 3);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t* p = &f.bgr[((size_t)y * w + x) * 3];
            p[0] = (uint8_t)(h > 1 ? y * 255 / (h - 1) : 0);
            p[1] = (uint8_t)(w > 1 ? x * 255 / (w - 1) : 0);
            p[2] = (uint8_t)(255 - p[1]);
        }
    return f;
}

static Frame makeNoise(int w, int h, uint32_t seed) {
    Frame f; f.w = w; f.h = h; f.bgr.resize((size_t)w * h * 3);
    uint32_t s = seed;
    for (size_t i = 0; i < f.bgr.size(); i += 3) {
        const int x = (int)((i / 3) % w), y = (int)((i / 3) / w);
        s = s * 1103515245u + 12345u;
        const int n = (int)((s >> 16) % 33) - 16;
        int v[3] = { x * 4 + n, (x + y) * 3 + n, 200 - y * 5 + n };
        for (int c = 0; c < 3; c++) f.bgr[i + c] = (uint8_t)(v[c] < 0 ? 0 : v[c] > 255 ? 255 : v[c]);
    }
    return f;
}

static Frame makeSolid(int w, int h, uint8_t b, uint8_t g, uint8_t r) {
    Frame f; f.w = w; f.h = h; f.bgr.resize((size_t)w * h * 3);
    for (size_t i = 0; i < f.bgr.size(); i += 3) { f.bgr[i] = b; f.bgr[i + 1] = g; f.bgr[i + 2] = r; }
    return f;
}

static Frame makeChecker(int w, int h) {
    Frame f; f.w = w; f.h = h; f.bgr.resize((size_t)w * h * 3);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) memset(&f.bgr[((size_t)y * w + x) * 3], ((x + y) & 1) ? 255 : 0, 3);
    return f;
}

// Gradient with a solid green (0x00FF00) border and a solid green block, for transparency.
static Frame makeKeyed(int w, int h) {
    Frame f = makeGradient(w, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            bool key = x < 3 || y < 3 || x >= w - 3 || y >= h - 3 ||
                       (x >= w / 3 && x < w / 2 && y >= h / 3 && y < h / 2);
            if (key) { uint8_t* p = &f.bgr[((size_t)y * w + x) * 3]; p[0] = 0; p[1] = 255; p[2] = 0; }
        }
    return f;
}

struct GoldenCase {
    const char* name;
    std::vector<Frame> frames;
    EncodeOptions opt;
};

static std::vector<GoldenCase> goldenCases() {
    std::vector<GoldenCase> cases;
    GoldenCase c;

    c = GoldenCase(); c.name = "gradient_64x48"; c.frames.push_back(makeGradient(64, 48));
    cases.push_back(c);

    c = GoldenCase(); c.name = "noise_33x17_3frames"; c.opt.delayMs = 40; c.opt.quality = 5;
    c.frames.push_back(makeNoise(33, 17, 1)); c.frames.push_back(makeNoise(33, 17, 2));
    c.frames.push_back(makeNoise(33, 17, 3));
    cases.push_back(c);

    c = GoldenCase(); c.name = "single_1x1"; c.opt.repeat = -1; c.frames.push_back(makeSolid(1, 1, 10, 20, 30));
    cases.push_back(c);

    c = GoldenCase(); c.name = "row_7x1"; c.frames.push_back(makeNoise(7, 1, 9));
    cases.push_back(c);
    c = GoldenCase(); c.name = "col_1x7"; c.frames.push_back(makeNoise(1, 7, 9));
    cases.push_back(c);

    c = GoldenCase(); c.name = "checker_16x16"; c.frames.push_back(makeChecker(16, 16));
    cases.push_back(c);

    c = GoldenCase(); c.name = "keyed_transparent_40x30"; c.opt.transparent = 0x00FF00;
    c.frames.push_back(makeKeyed(40, 30)); c.frames.push_back(makeGradient(40, 30));
    cases.push_back(c);

    return cases;
}

#ifndef GIFENC_PRINT_GOLDEN
// FNV-1a hashes of the default (no dither) output produced by the encoder at commit
// ede3d12, before any dithering support. Default output must stay byte-identical.
struct GoldenHash { const char* name; uint64_t hash; };
static const GoldenHash kGoldenHashes[] = {
#include "golden_hashes.inc"
};

// -------------------- Tests --------------------

static void testGoldenDefaultOutput() {
    std::vector<GoldenCase> cases = goldenCases();
    const size_t count = sizeof(kGoldenHashes) / sizeof(kGoldenHashes[0]);
    CHECK(cases.size() == count);
    for (size_t i = 0; i < cases.size() && i < count; i++) {
        Bytes gif;
        CHECK(encodeFrames(cases[i].frames, cases[i].opt, &gif));
        CHECK(strcmp(cases[i].name, kGoldenHashes[i].name) == 0);
        if (fnv1a(gif) != kGoldenHashes[i].hash) {
            fprintf(stderr, "golden mismatch: %s\n", cases[i].name);
        }
        CHECK(fnv1a(gif) == kGoldenHashes[i].hash);
    }
}
#endif

static void testDecodedStructure() {
    std::vector<Frame> frames;
    frames.push_back(makeGradient(20, 10));
    frames.push_back(makeNoise(20, 10, 4));
    frames.push_back(makeChecker(20, 10));
    EncodeOptions opt; opt.delayMs = 70; opt.repeat = 3;
    Bytes gif;
    CHECK(encodeFrames(frames, opt, &gif));
    DecodedGif d;
    CHECK(decodeGif(gif, &d));
    CHECK(d.width == 20 && d.height == 10);
    CHECK(d.loop == 3);
    CHECK(d.frames.size() == 3);
    for (size_t i = 0; i < d.frames.size(); i++) {
        CHECK(d.frames[i].w == 20 && d.frames[i].h == 10);
        CHECK(d.frames[i].delay == 7);
        CHECK(d.frames[i].transparent == -1);
        CHECK(d.frames[i].palette.size() == 768);
    }
}

static void testEdgeDimensions() {
    const int dims[][2] = { {1, 1}, {1, 9}, {9, 1}, {17, 9}, {3, 5}, {255, 1} };
    for (size_t i = 0; i < sizeof(dims) / sizeof(dims[0]); i++) {
        std::vector<Frame> frames(1, makeNoise(dims[i][0], dims[i][1], 7));
        Bytes gif;
        CHECK(encodeFrames(frames, EncodeOptions(), &gif));
        DecodedGif d;
        CHECK(decodeGif(gif, &d));
        CHECK(d.width == dims[i][0] && d.height == dims[i][1]);
        CHECK(d.frames.size() == 1);
    }
}

static void testInvalidArguments() {
    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    uint8_t px[3] = { 1, 2, 3 };

    CHECK(GifEncoder_addFrame(NULL, px, 1, 1) == 0);
    CHECK(GifEncoder_addFrame(e, px, 1, 1) == 0); // not started

    FILE* f = tmpfile();
    CHECK(f != NULL);
    if (!f) { GifEncoder_destroy(e); return; }
    CHECK(GifEncoder_startStream(e, f) == 1);
    CHECK(GifEncoder_addFrame(e, NULL, 1, 1) == 0);
    CHECK(GifEncoder_addFrame(e, px, 0, 1) == 0);
    CHECK(GifEncoder_addFrame(e, px, 1, -5) == 0);
    CHECK(GifEncoder_addFrame(e, px, 70000, 1) == 0);    // beyond GIF's 16-bit limit
    CHECK(GifEncoder_addFrame(e, px, 40000, 40000) == 0); // w*h*3 overflows int
    CHECK(GifEncoder_addFrame(e, px, 1, 1) == 1);         // still usable afterwards
    CHECK(GifEncoder_finish(e) == 1);
    Bytes gif;
    CHECK(readStream(f, &gif));
    DecodedGif d;
    CHECK(decodeGif(gif, &d));
    CHECK(d.frames.size() == 1);
    fclose(f);

    // An oversized encoder size must be rejected rather than allocated.
    f = tmpfile();
    CHECK(f != NULL);
    if (!f) { GifEncoder_destroy(e); return; }
    GifEncoder_setSize(e, 70000, 10);
    CHECK(GifEncoder_startStream(e, f) == 1);
    CHECK(GifEncoder_addFrame(e, px, 1, 1) == 0);
    GifEncoder_finish(e);
    fclose(f);
    GifEncoder_destroy(e);
}

static int absDiff(int a, int b) { return a > b ? a - b : b - a; }

// setSize larger than the frame: the frame is padded with black instead of reading past it.
static void testFrameSmallerThanSize() {
    std::vector<Frame> frames(1, makeSolid(8, 4, 200, 200, 200));
    EncodeOptions opt; opt.sizeW = 16; opt.sizeH = 12;
    Bytes gif;
    CHECK(encodeFrames(frames, opt, &gif));
    DecodedGif d;
    CHECK(decodeGif(gif, &d));
    CHECK(d.width == 16 && d.height == 12 && d.frames.size() == 1);
    if (d.frames.size() != 1) return;
    Bytes bgr = frameToBgr(d.frames[0]);
    int maxErrInside = 0, maxErrPad = 0;
    for (int y = 0; y < 12; y++)
        for (int x = 0; x < 16; x++)
            for (int c = 0; c < 3; c++) {
                int v = bgr[((size_t)y * 16 + x) * 3 + c];
                if (x < 8 && y < 4) maxErrInside = std::max(maxErrInside, absDiff(v, 200));
                else maxErrPad = std::max(maxErrPad, v);
            }
    CHECK(maxErrInside <= 8);
    CHECK(maxErrPad <= 8);
}

// setSize smaller than the frame: the top-left region is kept using the frame's row stride.
// Only the kept region is colour A, so reading the frame contiguously would leak colour B.
static void testFrameLargerThanSize() {
    Frame src = makeSolid(32, 32, 0, 0, 255);
    for (int y = 0; y < 6; y++)
        for (int x = 0; x < 10; x++) {
            uint8_t* p = &src.bgr[((size_t)y * 32 + x) * 3];
            p[0] = 200; p[1] = 100; p[2] = 50;
        }
    std::vector<Frame> frames(1, src);
    EncodeOptions opt; opt.sizeW = 10; opt.sizeH = 6;
    Bytes gif;
    CHECK(encodeFrames(frames, opt, &gif));
    DecodedGif d;
    CHECK(decodeGif(gif, &d));
    CHECK(d.width == 10 && d.height == 6 && d.frames.size() == 1);
    if (d.frames.size() != 1) return;
    Bytes bgr = frameToBgr(d.frames[0]);
    const int expected[3] = { 200, 100, 50 };
    int maxErr = 0;
    for (size_t i = 0; i < bgr.size(); i++) maxErr = std::max(maxErr, absDiff(bgr[i], expected[i % 3]));
    CHECK(maxErr <= 8);
}

static void testDeterminismAcrossThreads(int dither) {
    std::vector<Frame> frames;
    frames.push_back(makeNoise(48, 40, 11));
    frames.push_back(makeGradient(48, 40));
    EncodeOptions opt; opt.dither = dither;
    Bytes a, b, t1, t2;
    CHECK(encodeFrames(frames, opt, &a));
    CHECK(encodeFrames(frames, opt, &b));
    CHECK(a == b);
    bool ok1 = false, ok2 = false;
    std::thread th1([&]() { ok1 = encodeFrames(frames, opt, &t1); });
    std::thread th2([&]() { ok2 = encodeFrames(frames, opt, &t2); });
    th1.join();
    th2.join();
    CHECK(ok1 && ok2);
    CHECK(t1 == a && t2 == a);
}


// -------------------- Dithering --------------------

#ifndef GIFENC_PRINT_GOLDEN
// PSNR over BGR images; radius > 0 compares box-blurred images, which approximates how
// banding is perceived and rewards dithering that preserves local average colour.
static double psnr(const Bytes& a, const Bytes& b, int w, int h, int radius) {
    double se = 0;
    long count = 0;
    for (int y = radius; y < h - radius; y++)
        for (int x = radius; x < w - radius; x++)
            for (int c = 0; c < 3; c++) {
                long sa = 0, sb = 0;
                for (int dy = -radius; dy <= radius; dy++)
                    for (int dx = -radius; dx <= radius; dx++) {
                        size_t k = ((size_t)(y + dy) * w + (x + dx)) * 3 + c;
                        sa += a[k];
                        sb += b[k];
                    }
                const double n = (2.0 * radius + 1) * (2.0 * radius + 1);
                const double d = (sa - sb) / n;
                se += d * d;
                count++;
            }
    if (se == 0) return 99.0;
    return 10.0 * log10(255.0 * 255.0 / (se / count));
}

static bool encodeAndDecodeSingle(const Frame& f, const EncodeOptions& opt, DecodedGif* d, Bytes* bgr) {
    Bytes gif;
    if (!encodeFrames(std::vector<Frame>(1, f), opt, &gif)) return false;
    if (!decodeGif(gif, d) || d->frames.size() != 1) return false;
    *bgr = frameToBgr(d->frames[0]);
    return true;
}

static void testSetDitherModes() {
    std::vector<Frame> frames(1, makeGradient(64, 48));
    Bytes base, unknown, none, fs;
    EncodeOptions opt;
    CHECK(encodeFrames(frames, opt, &base));
    opt.dither = 99;
    CHECK(encodeFrames(frames, opt, &unknown));
    opt.dither = GIFENC_DITHER_NONE;
    CHECK(encodeFrames(frames, opt, &none));
    opt.dither = GIFENC_DITHER_FLOYD_STEINBERG;
    CHECK(encodeFrames(frames, opt, &fs));
    CHECK(unknown == base);
    CHECK(none == base);
    CHECK(fs != base);

    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    CHECK(e->dither == GIFENC_DITHER_NONE);
    GifEncoder_setDither(e, GIFENC_DITHER_FLOYD_STEINBERG);
    CHECK(e->dither == GIFENC_DITHER_FLOYD_STEINBERG);
    GifEncoder_setDither(e, -3);
    CHECK(e->dither == GIFENC_DITHER_NONE);
    GifEncoder_setDither(e, GIFENC_DITHER_FLOYD_STEINBERG);
    FILE* f = tmpfile();
    CHECK(f != NULL);
    if (f) {
        GifEncoder_startStream(e, f);
        GifEncoder_finish(e);
        CHECK(e->dither == GIFENC_DITHER_FLOYD_STEINBERG); // finish keeps settings
        fclose(f);
    }
    GifEncoder_destroy(e);
}

static void testDitherStructureAndEdgeDimensions() {
    std::vector<Frame> frames;
    frames.push_back(makeGradient(21, 13));
    frames.push_back(makeNoise(21, 13, 5));
    EncodeOptions opt; opt.dither = GIFENC_DITHER_FLOYD_STEINBERG; opt.delayMs = 50; opt.repeat = 2;
    Bytes gif;
    CHECK(encodeFrames(frames, opt, &gif));
    DecodedGif d;
    CHECK(decodeGif(gif, &d));
    CHECK(d.width == 21 && d.height == 13 && d.loop == 2 && d.frames.size() == 2);
    for (size_t i = 0; i < d.frames.size(); i++) CHECK(d.frames[i].delay == 5);

    const int dims[][2] = { {1, 1}, {1, 9}, {9, 1}, {17, 9}, {3, 5}, {255, 2} };
    for (size_t i = 0; i < sizeof(dims) / sizeof(dims[0]); i++) {
        DecodedGif dd;
        Bytes bgr;
        CHECK(encodeAndDecodeSingle(makeNoise(dims[i][0], dims[i][1], 3), opt, &dd, &bgr));
        CHECK(dd.width == dims[i][0] && dd.height == dims[i][1]);
    }
}

// Extreme inputs exercise clamping before the palette lookup.
static void testDitherExtremeInputs() {
    EncodeOptions opt; opt.dither = GIFENC_DITHER_FLOYD_STEINBERG;
    const Frame inputs[] = { makeSolid(31, 17, 0, 0, 0), makeSolid(31, 17, 255, 255, 255),
                             makeChecker(31, 17) };
    for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
        DecodedGif d;
        Bytes bgr;
        CHECK(encodeAndDecodeSingle(inputs[i], opt, &d, &bgr));
        if (bgr.size() != inputs[i].bgr.size()) continue;
        double drift[3] = { 0, 0, 0 };
        for (size_t k = 0; k < bgr.size(); k++) drift[k % 3] += (int)bgr[k] - (int)inputs[i].bgr[k];
        const double n = (double)inputs[i].w * inputs[i].h;
        for (int c = 0; c < 3; c++) CHECK(fabs(drift[c] / n) < 8.0);
    }
}

static void testDitherReducesBanding() {
    const int w = 256, h = 128;
    Frame src = makeGradient(w, h);
    EncodeOptions none, fs;
    fs.dither = GIFENC_DITHER_FLOYD_STEINBERG;
    DecodedGif d1, d2;
    Bytes plain, dithered;
    CHECK(encodeAndDecodeSingle(src, none, &d1, &plain));
    CHECK(encodeAndDecodeSingle(src, fs, &d2, &dithered));
    if (plain.size() != src.bgr.size() || dithered.size() != src.bgr.size()) return;

    const double blurNone = psnr(src.bgr, plain, w, h, 2);
    const double blurFs = psnr(src.bgr, dithered, w, h, 2);
    const double rawFs = psnr(src.bgr, dithered, w, h, 0);
    if (blurFs <= blurNone + 1.0 || rawFs < 24.0) {
        fprintf(stderr, "dither quality: blur none %.2f fs %.2f, raw fs %.2f\n", blurNone, blurFs, rawFs);
    }
    CHECK(blurFs > blurNone + 1.0);
    CHECK(rawFs >= 24.0);

    double drift[3] = { 0, 0, 0 };
    for (size_t k = 0; k < src.bgr.size(); k++) drift[k % 3] += (int)dithered[k] - (int)src.bgr[k];
    for (int c = 0; c < 3; c++) CHECK(fabs(drift[c] / ((double)w * h)) < 1.0);
}

static void testDitherTransparency() {
    const int w = 40, h = 30;
    std::vector<Frame> frames;
    frames.push_back(makeKeyed(w, h));
    frames.push_back(makeGradient(w, h)); // contains no key-coloured pixels
    EncodeOptions opt; opt.dither = GIFENC_DITHER_FLOYD_STEINBERG; opt.transparent = 0x00FF00;
    Bytes gif;
    CHECK(encodeFrames(frames, opt, &gif));
    DecodedGif d;
    CHECK(decodeGif(gif, &d));
    CHECK(d.frames.size() == 2);
    if (d.frames.size() != 2) return;
    for (size_t f = 0; f < 2; f++) {
        const DecodedFrame& fr = d.frames[f];
        CHECK(fr.transparent >= 0);
        int mismatches = 0;
        for (size_t i = 0; i < fr.indices.size(); i++) {
            const uint8_t* p = &frames[f].bgr[i * 3];
            const bool key = p[0] == 0 && p[1] == 255 && p[2] == 0;
            if (key != (fr.indices[i] == fr.transparent)) mismatches++;
        }
        CHECK(mismatches == 0);
    }
}

// The size predicate uses only int arithmetic, so checking it against a 64-bit reference
// here also covers 32-bit size_t targets such as wasm32.
static void testFrameSizePredicate() {
    const int hs[] = { 1, 2, 3, 7, 255, 256, 4096, 10922, 10923, 21845, 21846, 32768, 65534, 65535 };
    for (size_t i = 0; i < sizeof(hs) / sizeof(hs[0]); i++) {
        const int h = hs[i];
        const int edge = (int)((uint64_t)INT_MAX / (3u * (uint64_t)h));
        const int ws[] = { 1, edge - 1, edge, edge + 1, 65535, 65536, -1, 0 };
        for (size_t j = 0; j < sizeof(ws) / sizeof(ws[0]); j++) {
            const int w = ws[j];
            const bool expected = w > 0 && w <= 65535 && (uint64_t)w * (uint64_t)h * 3u <= (uint64_t)INT_MAX;
            CHECK((isValidFrameSize(w, h) != 0) == expected);
            CHECK((isValidFrameSize(h, w) != 0) == expected);
        }
    }
    // 65535 x 21846 x 3 wraps to 65534 in 32-bit arithmetic; it must still be rejected.
    CHECK((uint32_t)(65535u * 21846u * 3u) == 65534u);
    CHECK(!isValidFrameSize(65535, 21846));

    GifEncoder* e = GifEncoder_create();
    FILE* f = tmpfile();
    CHECK(e != NULL && f != NULL);
    if (e && f) {
        uint8_t px[3] = { 0, 0, 0 };
        CHECK(GifEncoder_startStream(e, f) == 1);
        CHECK(GifEncoder_addFrame(e, px, 65535, 21846) == 0);
        GifEncoder_setSize(e, 65535, 21846);
        CHECK(GifEncoder_addFrame(e, px, 1, 1) == 0);
        GifEncoder_finish(e);
    }
    if (f) fclose(f);
    GifEncoder_destroy(e);
}

// Crop and pad with dithering on or off and an optional transparent colour. The frame's
// top-left w x h region is green (the transparent key when enabled); the encoder canvas
// is canvasW x canvasH, so padding (if any) is black and must never become transparent.
static void testCropPadMode(int dither, bool transparent, int canvasW, int canvasH) {
    const int fw = 8, fh = 6;
    Frame src = makeSolid(fw, fh, 0, 255, 0);
    if (canvasW < fw || canvasH < fh) {
        // Larger frame: only the kept region is green; the rest is red and must be cropped.
        src = makeSolid(fw, fh, 0, 0, 255);
        for (int y = 0; y < std::min(fh, canvasH); y++)
            for (int x = 0; x < std::min(fw, canvasW); x++) {
                uint8_t* p = &src.bgr[((size_t)y * fw + x) * 3];
                p[0] = 0; p[1] = 255; p[2] = 0;
            }
    }
    EncodeOptions opt;
    opt.dither = dither;
    opt.sizeW = canvasW;
    opt.sizeH = canvasH;
    opt.quality = 1;
    if (transparent) opt.transparent = 0x00FF00;
    DecodedGif d;
    Bytes bgr;
    CHECK(encodeAndDecodeSingle(src, opt, &d, &bgr));
    if (d.frames.size() != 1) return;
    const DecodedFrame& fr = d.frames[0];
    CHECK(fr.w == canvasW && fr.h == canvasH);
    CHECK(transparent == (fr.transparent >= 0));
    int badColour = 0, badTransparency = 0;
    for (int y = 0; y < canvasH; y++)
        for (int x = 0; x < canvasW; x++) {
            const size_t i = (size_t)y * canvasW + x;
            const bool inside = x < fw && y < fh;
            const int expected[3] = { 0, inside ? 255 : 0, 0 };
            for (int c = 0; c < 3; c++)
                if (absDiff(bgr[i * 3 + c], expected[c]) > 16) badColour++;
            if (transparent && ((fr.indices[i] == fr.transparent) != inside)) badTransparency++;
        }
    if (badColour || badTransparency) {
        fprintf(stderr, "crop/pad dither=%d transparent=%d canvas=%dx%d: colour %d, transparency %d\n",
                dither, (int)transparent, canvasW, canvasH, badColour, badTransparency);
    }
    CHECK(badColour == 0);
    CHECK(badTransparency == 0);
}

static void testCropPadModes() {
    const int modes[] = { GIFENC_DITHER_NONE, GIFENC_DITHER_FLOYD_STEINBERG };
    for (size_t m = 0; m < 2; m++)
        for (int t = 0; t < 2; t++) {
            testCropPadMode(modes[m], t != 0, 16, 12); // frame smaller than canvas
            testCropPadMode(modes[m], t != 0, 5, 4);   // frame larger than canvas
        }
}

// A stream that cannot be written fails at the header, before any frame is written, and
// addFrame and finish keep reporting failure.
static void testWriteFailureBeforeAnyFrame() {
    FILE* f = fopen("/dev/null", "r"); // writes fail and set the error indicator
    if (!f) {
        fprintf(stderr, "skipping write-failure test: /dev/null unavailable\n");
        return;
    }
    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (e) {
        Frame fr = makeGradient(8, 8);
        CHECK(GifEncoder_startStream(e, f) == 1);
        CHECK(GifEncoder_addFrame(e, &fr.bgr[0], 8, 8) == 0);
        CHECK(GifEncoder_addFrame(e, &fr.bgr[0], 8, 8) == 0);
        CHECK(GifEncoder_finish(e) == 0);
        GifEncoder_destroy(e);
    }
    fclose(f);
}

#ifdef GIFENC_TESTS_HAVE_PIPE
// Write end of a pipe that nobody reads. Writes succeed while the data fits in the pipe;
// once the read end is closed they fail with EPIPE (SIGPIPE is ignored by the caller).
struct PipeStream {
    FILE* stream;
    int readFd;
};

static bool openPipeStream(PipeStream* p, int bufferMode) {
    int fds[2];
    if (pipe(fds) != 0) return false;
    p->readFd = fds[0];
    p->stream = fdopen(fds[1], "wb");
    if (!p->stream) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    if (bufferMode == _IONBF) setvbuf(p->stream, NULL, _IONBF, 0);
    else setvbuf(p->stream, NULL, _IOFBF, 1 << 16);
    return true;
}

static void breakPipe(PipeStream* p) {
    if (p->readFd >= 0) close(p->readFd);
    p->readFd = -1;
}

static void closePipeStream(PipeStream* p) {
    breakPipe(p);
    fclose(p->stream); // may report the broken pipe again; irrelevant here
}

// A frame whose write fails after earlier frames succeeded: that addFrame returns 0 and
// later addFrame and finish calls keep returning 0.
static void testWriteFailureAfterFrame(const Frame& fr) {
    PipeStream p;
    if (!openPipeStream(&p, _IONBF)) {
        fprintf(stderr, "skipping write-failure-after-frame test: pipe unavailable\n");
        return;
    }
    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (e) {
        Bytes px(fr.bgr);
        CHECK(GifEncoder_startStream(e, p.stream) == 1);
        CHECK(GifEncoder_addFrame(e, &px[0], fr.w, fr.h) == 1);
        breakPipe(&p);
        CHECK(GifEncoder_addFrame(e, &px[0], fr.w, fr.h) == 0);
        CHECK(GifEncoder_addFrame(e, &px[0], fr.w, fr.h) == 0);
        CHECK(GifEncoder_finish(e) == 0);
        GifEncoder_destroy(e);
    }
    closePipeStream(&p);
}

// With full buffering, frames succeed while their bytes sit in the stdio buffer; finish
// must flush the caller's stream and report the failure.
static void testBufferedWriteFailureAtFinish(const Frame& fr) {
    PipeStream p;
    if (!openPipeStream(&p, _IOFBF)) {
        fprintf(stderr, "skipping buffered write-failure test: pipe unavailable\n");
        return;
    }
    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (e) {
        Bytes px(fr.bgr);
        CHECK(GifEncoder_startStream(e, p.stream) == 1);
        CHECK(GifEncoder_addFrame(e, &px[0], fr.w, fr.h) == 1);
        CHECK(GifEncoder_addFrame(e, &px[0], fr.w, fr.h) == 1);
        breakPipe(&p);
        CHECK(GifEncoder_finish(e) == 0);
        GifEncoder_destroy(e);
    }
    closePipeStream(&p);
}
#endif

static void testWriteFailures() {
    testWriteFailureBeforeAnyFrame();
#ifdef GIFENC_TESTS_HAVE_PIPE
    void (*previous)(int) = signal(SIGPIPE, SIG_IGN);
    // Small frames keep all output well below the pipe's capacity, so writes never block.
    testWriteFailureAfterFrame(makeGradient(8, 8));
    testBufferedWriteFailureAtFinish(makeGradient(8, 8));
    signal(SIGPIPE, previous);
#else
    fprintf(stderr, "skipping pipe-based write-failure tests on this platform\n");
#endif
}
#endif

#ifdef GIFENC_PRINT_GOLDEN
int main() {
    std::vector<GoldenCase> cases = goldenCases();
    for (size_t i = 0; i < cases.size(); i++) {
        Bytes gif;
        if (!encodeFrames(cases[i].frames, cases[i].opt, &gif)) return 1;
        printf("    { \"%s\", 0x%016llxULL },\n", cases[i].name, (unsigned long long)fnv1a(gif));
    }
    return 0;
}
#else
int main() {
    testGoldenDefaultOutput();
    testDecodedStructure();
    testEdgeDimensions();
    testInvalidArguments();
    testFrameSmallerThanSize();
    testFrameLargerThanSize();
    testDeterminismAcrossThreads(-1);
    testDeterminismAcrossThreads(GIFENC_DITHER_FLOYD_STEINBERG);
    testSetDitherModes();
    testDitherStructureAndEdgeDimensions();
    testDitherExtremeInputs();
    testDitherReducesBanding();
    testDitherTransparency();
    testFrameSizePredicate();
    testCropPadModes();
    testWriteFailures();

    if (g_failures) {
        fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("All %d checks passed\n", g_checks);
    return 0;
}
#endif
