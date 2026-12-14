// Regression tests for the GifEncoder C API.
// Output is decoded with a small independent GIF decoder below so the checks do not
// depend on encoder internals.

#include "GifEncoder.hpp"
#include "lzwencoder.hpp"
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
    bool localTable; // frame carries its own colour table
    Bytes palette;   // RGB triplets (local or global)
    Bytes indices;
};

struct DecodedGif {
    int width, height;
    int loop; // -1 if no NETSCAPE extension
    bool globalTable;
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
    result->globalTable = (lsdFlags & 0x80) != 0;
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
            f.localTable = (flags & 0x80) != 0;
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

// Composites decoded frames as a viewer shows them: each frame is drawn at its offset over
// the canvas, skipping its transparent index, and its disposal (0/1 keep, 2 clear to
// transparent, 3 restore the previous canvas) is applied before the next frame. Canvases
// are BGR, with an opacity map (0 = transparent, shown as black). Returns false if a frame
// lies outside the logical screen.
struct Composited {
    std::vector<Bytes> bgr;
    std::vector<Bytes> opaque;
};

static bool compositeGif(const DecodedGif& d, Composited* out) {
    const size_t n = (size_t)d.width * d.height;
    Bytes canvas(n * 3, 0), opaque(n, 0), savedCanvas, savedOpaque;
    out->bgr.clear();
    out->opaque.clear();
    for (size_t i = 0; i < d.frames.size(); i++) {
        const DecodedFrame& f = d.frames[i];
        if (f.x + f.w > d.width || f.y + f.h > d.height) return false;
        if (f.dispose == 3) { savedCanvas = canvas; savedOpaque = opaque; }
        for (int y = 0; y < f.h; y++)
            for (int x = 0; x < f.w; x++) {
                const int index = f.indices[(size_t)y * f.w + x];
                if (index == f.transparent) continue;
                if ((size_t)index * 3 + 2 >= f.palette.size()) return false;
                const size_t p = (size_t)(f.y + y) * d.width + f.x + x;
                canvas[p * 3 + 0] = f.palette[(size_t)index * 3 + 2];
                canvas[p * 3 + 1] = f.palette[(size_t)index * 3 + 1];
                canvas[p * 3 + 2] = f.palette[(size_t)index * 3 + 0];
                opaque[p] = 1;
            }
        out->bgr.push_back(canvas);
        out->opaque.push_back(opaque);
        if (f.dispose == 2) {
            for (int y = 0; y < f.h; y++)
                for (int x = 0; x < f.w; x++) {
                    const size_t p = (size_t)(f.y + y) * d.width + f.x + x;
                    memset(&canvas[p * 3], 0, 3);
                    opaque[p] = 0;
                }
        } else if (f.dispose == 3) {
            canvas = savedCanvas;
            opaque = savedOpaque;
        }
    }
    return true;
}

// -------------------- Encoding helpers --------------------

struct Frame {
    Bytes bgr;
    int w, h;
};

struct EncodeOptions {
    int delayMs;
    int repeat;      // -1 = not set
    int transparent; // -1 = not set
    int quality;     // 0 = default
    int dither;      // -1 = not set
    int sizeW, sizeH; // 0 = not set
    int paletteMode;  // -1 = not set
    const std::vector<Frame>* paletteSamples; // passed to addPaletteSample before frames
    int frameDiff;    // -1 = not set
    int diffTolerance;
    int transparentReserve; // -1 = not set
    int dispose;      // -1 = not set
    EncodeOptions()
        : delayMs(100), repeat(0), transparent(-1), quality(0), dither(-1), sizeW(0), sizeH(0),
          paletteMode(-1), paletteSamples(NULL), frameDiff(-1), diffTolerance(0),
          transparentReserve(-1), dispose(-1) {}
};

// Reorders a BGR buffer (the internal/decoded representation used by the fixtures and the
// decoder) into the RGBA input the encoder now takes. Alpha is opaque and ignored.
static Bytes bgrToRgba(const Bytes& bgr) {
    Bytes out(bgr.size() / 3 * 4);
    for (size_t i = 0, j = 0; i + 3 <= bgr.size(); i += 3, j += 4) {
        out[j] = bgr[i + 2];     // R
        out[j + 1] = bgr[i + 1]; // G
        out[j + 2] = bgr[i];     // B
        out[j + 3] = 255;        // A (ignored)
    }
    return out;
}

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
    if (opt.dispose >= 0) GifEncoder_setDispose(e, opt.dispose);
#ifndef GIFENC_TESTS_BASELINE_API
    if (opt.dither >= 0) GifEncoder_setDither(e, opt.dither);
#endif
    bool ok = GifEncoder_startStream(e, f) == 1;
#ifndef GIFENC_TESTS_BASELINE_API
    if (opt.frameDiff >= 0) ok = ok && GifEncoder_setFrameDiff(e, opt.frameDiff, opt.diffTolerance) == 1;
    if (opt.transparentReserve >= 0) ok = ok && GifEncoder_setTransparentReserve(e, opt.transparentReserve) == 1;
#endif
#ifndef GIFENC_TESTS_BASELINE_API
    if (opt.paletteMode >= 0) ok = ok && GifEncoder_setPaletteMode(e, opt.paletteMode) == 1;
    for (size_t i = 0; ok && opt.paletteSamples && i < opt.paletteSamples->size(); i++) {
        const Frame& sf = (*opt.paletteSamples)[i];
        Bytes rgba = bgrToRgba(sf.bgr);
        ok = GifEncoder_addPaletteSample(e, &rgba[0], sf.w, sf.h) == 1;
    }
#endif
    for (size_t i = 0; ok && i < frames.size(); i++) {
        Bytes rgba = bgrToRgba(frames[i].bgr); // the API takes a non-const RGBA pointer
        ok = GifEncoder_addFrame(e, rgba.empty() ? NULL : &rgba[0], frames[i].w, frames[i].h) == 1;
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

// Smooth warm (red/orange) or cool (blue/teal) scene; the two share no colours.
static Frame makeScene(int w, int h, bool warm) {
    Frame f; f.w = w; f.h = h; f.bgr.resize((size_t)w * h * 3);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int a = w > 1 ? x * 255 / (w - 1) : 0;
            const int b = h > 1 ? y * 255 / (h - 1) : 0;
            uint8_t* p = &f.bgr[((size_t)y * w + x) * 3];
            if (warm) { p[0] = (uint8_t)(b / 6); p[1] = (uint8_t)(a / 2); p[2] = (uint8_t)(160 + b * 95 / 255); }
            else { p[0] = (uint8_t)(160 + a * 95 / 255); p[1] = (uint8_t)(60 + b / 2); p[2] = (uint8_t)(a / 8); }
        }
    return f;
}

// Gradient with a small square that moves 5 px right per frame; everything else is static.
static Frame makeMovingSquare(int w, int h, int t) {
    Frame f = makeGradient(w, h);
    for (int y = 0; y < 6; y++)
        for (int x = 0; x < 6; x++) {
            uint8_t* p = &f.bgr[((size_t)(h / 3 + y) * w + (4 + 5 * t + x)) * 3];
            p[0] = 40; p[1] = 220; p[2] = 250;
        }
    return f;
}

struct GoldenCase {
    const char* name;
    std::vector<Frame> frames;
    std::vector<Frame> samples; // palette samples, GIFENC_PALETTE_GLOBAL cases only
    EncodeOptions opt;
};

static EncodeOptions caseOptions(const GoldenCase& c) {
    EncodeOptions opt = c.opt;
    if (!c.samples.empty()) opt.paletteSamples = &c.samples;
    return opt;
}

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

    // Shared palette: first-frame fallback, samples, a reservoir overflow, and dithering.
    c = GoldenCase(); c.name = "global_noise_33x17_3frames"; c.opt.paletteMode = GIFENC_PALETTE_GLOBAL;
    c.frames.push_back(makeNoise(33, 17, 1)); c.frames.push_back(makeNoise(33, 17, 2));
    c.frames.push_back(makeNoise(33, 17, 3));
    cases.push_back(c);

    c = GoldenCase(); c.name = "global_samples_scenes_48x40"; c.opt.paletteMode = GIFENC_PALETTE_GLOBAL;
    c.samples.push_back(makeScene(48, 40, true)); c.samples.push_back(makeScene(23, 11, false));
    c.frames.push_back(makeScene(48, 40, true)); c.frames.push_back(makeScene(48, 40, false));
    cases.push_back(c);

    c = GoldenCase(); c.name = "global_samples_reservoir_40x30"; c.opt.paletteMode = GIFENC_PALETTE_GLOBAL;
    for (uint32_t seed = 1; seed <= 3; seed++) c.samples.push_back(makeNoise(512, 256, seed)); // > 2^18 pixels
    c.frames.push_back(makeNoise(40, 30, 9)); c.frames.push_back(makeGradient(40, 30));
    cases.push_back(c);

    // Fewer samples than frame pixels: training lowers the quality factor (to 1 here).
    c = GoldenCase(); c.name = "global_small_samples_40x30"; c.opt.paletteMode = GIFENC_PALETTE_GLOBAL;
    c.samples.push_back(makeScene(20, 10, false));
    c.frames.push_back(makeScene(40, 30, true)); c.frames.push_back(makeScene(40, 30, false));
    cases.push_back(c);

    // 500 sampled pixels for 1200-pixel frames: the factor drops from 10 to 4 (rounded down).
    c = GoldenCase(); c.name = "global_mid_factor_samples_40x30"; c.opt.paletteMode = GIFENC_PALETTE_GLOBAL;
    c.samples.push_back(makeScene(25, 20, false));
    c.frames.push_back(makeScene(40, 30, true)); c.frames.push_back(makeScene(40, 30, false));
    cases.push_back(c);

    c = GoldenCase(); c.name = "global_fs_keyed_samples_40x30"; c.opt.paletteMode = GIFENC_PALETTE_GLOBAL;
    c.opt.dither = GIFENC_DITHER_FLOYD_STEINBERG; c.opt.transparent = 0x00FF00;
    c.samples.push_back(makeKeyed(40, 30)); c.samples.push_back(makeNoise(40, 30, 6));
    c.frames.push_back(makeKeyed(40, 30)); c.frames.push_back(makeNoise(40, 30, 6));
    cases.push_back(c);

    // Frame differencing: moving square plus a repeated (unchanged) frame.
    c = GoldenCase(); c.name = "diff_global_moving_48x32"; c.opt.paletteMode = GIFENC_PALETTE_GLOBAL;
    c.opt.frameDiff = GIFENC_FRAMEDIFF_ON;
    for (int t = 0; t < 4; t++) c.frames.push_back(makeMovingSquare(48, 32, t));
    c.frames.push_back(makeMovingSquare(48, 32, 3));
    cases.push_back(c);

    c = GoldenCase(); c.name = "diff_local_fs_moving_48x32"; c.opt.frameDiff = GIFENC_FRAMEDIFF_ON;
    c.opt.dither = GIFENC_DITHER_FLOYD_STEINBERG;
    for (int t = 0; t < 4; t++) c.frames.push_back(makeMovingSquare(48, 32, t));
    c.frames.push_back(makeMovingSquare(48, 32, 3));
    cases.push_back(c);

    c = GoldenCase(); c.name = "diff_tolerance_noise_33x17"; c.opt.frameDiff = GIFENC_FRAMEDIFF_ON;
    c.opt.diffTolerance = 40;
    c.frames.push_back(makeNoise(33, 17, 1)); c.frames.push_back(makeNoise(33, 17, 2));
    c.frames.push_back(makeGradient(33, 17));
    cases.push_back(c);

    // Reserved transparent slot, local and shared palettes.
    c = GoldenCase(); c.name = "reserve_keyed_40x30"; c.opt.transparent = 0x00FF00;
    c.opt.transparentReserve = 1;
    c.frames.push_back(makeKeyed(40, 30)); c.frames.push_back(makeGradient(40, 30));
    cases.push_back(c);

    c = GoldenCase(); c.name = "reserve_global_fs_keyed_40x30"; c.opt.paletteMode = GIFENC_PALETTE_GLOBAL;
    c.opt.dither = GIFENC_DITHER_FLOYD_STEINBERG; c.opt.transparent = 0x00FF00; c.opt.transparentReserve = 1;
    c.frames.push_back(makeKeyed(40, 30)); c.frames.push_back(makeNoise(40, 30, 6));
    cases.push_back(c);

    return cases;
}

#ifndef GIFENC_PRINT_GOLDEN
// FNV-1a hashes of each golden case. The default-mode entries were produced by the encoder
// at commit ede3d12, before any dithering support, and must stay byte-identical; the
// global_* entries pin GIFENC_PALETTE_GLOBAL output, including the sample reservoir, and the
// diff_* and reserve_* entries pin frame differencing and the reserved transparent slot.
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
        CHECK(encodeFrames(cases[i].frames, caseOptions(cases[i]), &gif));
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
    uint8_t px[4] = { 1, 2, 3, 255 };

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

static void testDeterminismAcrossThreads(int dither, int paletteMode = -1,
                                         const std::vector<Frame>* samples = NULL) {
    std::vector<Frame> frames;
    frames.push_back(makeNoise(48, 40, 11));
    frames.push_back(makeGradient(48, 40));
    EncodeOptions opt; opt.dither = dither; opt.paletteMode = paletteMode; opt.paletteSamples = samples;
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
        Bytes rgba = bgrToRgba(fr.bgr);
        CHECK(GifEncoder_startStream(e, f) == 1);
        CHECK(GifEncoder_addFrame(e, &rgba[0], 8, 8) == 0);
        CHECK(GifEncoder_addFrame(e, &rgba[0], 8, 8) == 0);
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
        Bytes px = bgrToRgba(fr.bgr);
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
        Bytes px = bgrToRgba(fr.bgr);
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

#ifndef GIFENC_PRINT_GOLDEN
// -------------------- Shared (global) palette --------------------

static bool encodeAndDecode(const std::vector<Frame>& frames, const EncodeOptions& opt, DecodedGif* d) {
    Bytes gif;
    return encodeFrames(frames, opt, &gif) && decodeGif(gif, d) && d->frames.size() == frames.size();
}

static void testGlobalPaletteStructure() {
    std::vector<Frame> frames;
    frames.push_back(makeGradient(30, 20));
    frames.push_back(makeNoise(30, 20, 3));
    frames.push_back(makeChecker(30, 20));
    const int dithers[] = { GIFENC_DITHER_NONE, GIFENC_DITHER_FLOYD_STEINBERG };
    for (int k = 0; k < 2; k++) {
        EncodeOptions opt;
        opt.paletteMode = GIFENC_PALETTE_GLOBAL; opt.dither = dithers[k]; opt.delayMs = 60; opt.repeat = 1;
        DecodedGif d;
        CHECK(encodeAndDecode(frames, opt, &d));
        if (d.frames.size() != frames.size()) continue;
        CHECK(d.globalTable && d.width == 30 && d.height == 20 && d.loop == 1);
        for (size_t i = 0; i < d.frames.size(); i++) {
            CHECK(!d.frames[i].localTable);
            CHECK(d.frames[i].w == 30 && d.frames[i].h == 20 && d.frames[i].delay == 6);
            CHECK(d.frames[i].palette.size() == 768 && d.frames[i].palette == d.frames[0].palette);
        }
    }

    // Default mode: the first frame uses the global table, later frames carry local tables.
    DecodedGif d;
    CHECK(encodeAndDecode(frames, EncodeOptions(), &d));
    for (size_t i = 0; i < d.frames.size(); i++) CHECK(d.frames[i].localTable == (i > 0));
}

// Without samples the shared palette is the first frame's own palette, so a single frame
// encodes exactly as in the default mode; selecting LOCAL explicitly changes nothing.
static void testGlobalPaletteDefaultsAndFirstFrame() {
    for (int dither = 0; dither <= 1; dither++) {
        std::vector<Frame> one(1, makeGradient(64, 48));
        EncodeOptions local, global;
        local.dither = global.dither = dither;
        global.paletteMode = GIFENC_PALETTE_GLOBAL;
        Bytes a, b;
        CHECK(encodeFrames(one, local, &a));
        CHECK(encodeFrames(one, global, &b));
        CHECK(a == b);
    }
    std::vector<GoldenCase> cases = goldenCases();
    for (size_t i = 0; i < cases.size(); i++) {
        if (cases[i].opt.paletteMode >= 0) continue; // default-mode cases only
        EncodeOptions explicitLocal = cases[i].opt;
        explicitLocal.paletteMode = GIFENC_PALETTE_LOCAL;
        Bytes a, b;
        CHECK(encodeFrames(cases[i].frames, cases[i].opt, &a));
        CHECK(encodeFrames(cases[i].frames, explicitLocal, &b));
        CHECK(a == b);
    }
}

// With a fixed palette and no dithering, unchanged input pixels keep the same index.
static void testGlobalPaletteStaticPixelsStable() {
    const int w = 64, h = 48, n = 8;
    std::vector<Frame> frames;
    for (int t = 0; t < n; t++) frames.push_back(makeMovingSquare(w, h, t));
    EncodeOptions opt; opt.paletteMode = GIFENC_PALETTE_GLOBAL;
    DecodedGif d;
    CHECK(encodeAndDecode(frames, opt, &d));
    if (d.frames.size() != frames.size()) return;
    long staticPixels = 0, changed = 0;
    for (int t = 1; t < n; t++)
        for (size_t i = 0; i < (size_t)w * h; i++) {
            if (memcmp(&frames[t].bgr[i * 3], &frames[t - 1].bgr[i * 3], 3) != 0) continue;
            staticPixels++;
            if (d.frames[t].indices[i] != d.frames[t - 1].indices[i]) changed++;
        }
    CHECK(staticPixels > (long)(n - 1) * w * h / 2);
    CHECK(changed == 0);
}

// Floyd-Steinberg on the shared palette still reduces banding on every frame.
static void testGlobalPaletteDither() {
    const int w = 256, h = 128;
    std::vector<Frame> frames(2, makeGradient(w, h));
    for (size_t i = 0; i < frames[1].bgr.size(); i += 3) frames[1].bgr[i] = (uint8_t)(frames[1].bgr[i] / 2);
    EncodeOptions none, fs;
    none.paletteMode = fs.paletteMode = GIFENC_PALETTE_GLOBAL;
    fs.dither = GIFENC_DITHER_FLOYD_STEINBERG;
    DecodedGif dn, df;
    CHECK(encodeAndDecode(frames, none, &dn));
    CHECK(encodeAndDecode(frames, fs, &df));
    if (dn.frames.size() != 2 || df.frames.size() != 2) return;
    for (int t = 0; t < 2; t++) {
        const Bytes plain = frameToBgr(dn.frames[t]), dithered = frameToBgr(df.frames[t]);
        const double blurNone = psnr(frames[t].bgr, plain, w, h, 2);
        const double blurFs = psnr(frames[t].bgr, dithered, w, h, 2);
        if (blurFs <= blurNone + 1.0) fprintf(stderr, "global dither frame %d: blur none %.2f fs %.2f\n", t, blurNone, blurFs);
        CHECK(blurFs > blurNone + 1.0);
    }
}

static double meanPsnr(const std::vector<Frame>& frames, const DecodedGif& d, size_t from, size_t to) {
    double sum = 0;
    for (size_t i = from; i < to; i++) sum += psnr(frames[i].bgr, frameToBgr(d.frames[i]), frames[i].w, frames[i].h, 0);
    return sum / (double)(to - from);
}

// Training on samples of both scenes keeps quality after a scene cut, whereas the
// first-frame fallback only knows the first scene.
static void testGlobalPaletteSamples() {
    const int w = 48, h = 40;
    std::vector<Frame> frames;
    frames.push_back(makeScene(w, h, true));
    frames.push_back(makeScene(w, h, true));
    frames.push_back(makeScene(w, h, false));
    frames.push_back(makeScene(w, h, false));
    std::vector<Frame> samples;
    samples.push_back(makeScene(w, h, true));
    samples.push_back(makeScene(w, h, false));
    std::vector<Frame> otherSize; // samples need not match the frame size
    otherSize.push_back(makeScene(23, 11, true));
    otherSize.push_back(makeScene(23, 11, false));

    EncodeOptions plain, sampled, sampledOther;
    plain.paletteMode = sampled.paletteMode = sampledOther.paletteMode = GIFENC_PALETTE_GLOBAL;
    sampled.paletteSamples = &samples;
    sampledOther.paletteSamples = &otherSize;
    DecodedGif dp, ds, dz;
    CHECK(encodeAndDecode(frames, plain, &dp));
    CHECK(encodeAndDecode(frames, sampled, &ds));
    CHECK(encodeAndDecode(frames, sampledOther, &dz));
    if (dp.frames.size() != 4 || ds.frames.size() != 4 || dz.frames.size() != 4) return;
    const double coolPlain = meanPsnr(frames, dp, 2, 4);
    const double coolSampled = meanPsnr(frames, ds, 2, 4);
    const double warmSampled = meanPsnr(frames, ds, 0, 2);
    const double coolOther = meanPsnr(frames, dz, 2, 4);
    if (coolSampled < coolPlain + 10.0 || coolSampled < 28.0 || warmSampled < 28.0 || coolOther < coolPlain + 10.0) {
        fprintf(stderr, "palette samples: cool plain %.2f sampled %.2f other-size %.2f, warm sampled %.2f\n",
                coolPlain, coolSampled, coolOther, warmSampled);
    }
    CHECK(coolSampled >= coolPlain + 10.0);
    CHECK(coolSampled >= 28.0);
    CHECK(warmSampled >= 28.0);
    CHECK(coolOther >= coolPlain + 10.0);
    for (size_t i = 0; i < ds.frames.size(); i++) CHECK(!ds.frames[i].localTable);
}

// More samples than the reservoir holds exercise the replacement path deterministically.
static void testGlobalPaletteLargeReservoir() {
    std::vector<Frame> samples;
    for (uint32_t s = 1; s <= 3; s++) samples.push_back(makeNoise(512, 256, s)); // 393216 pixels
    std::vector<Frame> frames(1, makeNoise(40, 30, 9));
    EncodeOptions opt; opt.paletteMode = GIFENC_PALETTE_GLOBAL; opt.paletteSamples = &samples;
    Bytes a, b;
    CHECK(encodeFrames(frames, opt, &a));
    CHECK(encodeFrames(frames, opt, &b));
    CHECK(!a.empty() && a == b);
    DecodedGif d;
    CHECK(decodeGif(a, &d) && d.frames.size() == 1);
}

static void testGlobalPaletteTransparency() {
    const int w = 40, h = 30;
    std::vector<Frame> frames;
    frames.push_back(makeKeyed(w, h));
    frames.push_back(makeGradient(w, h));
    frames.push_back(makeKeyed(w, h));
    for (int dither = 0; dither <= 1; dither++) {
        EncodeOptions opt;
        opt.paletteMode = GIFENC_PALETTE_GLOBAL; opt.transparent = 0x00FF00; opt.dither = dither;
        DecodedGif d;
        CHECK(encodeAndDecode(frames, opt, &d));
        if (d.frames.size() != frames.size()) continue;
        for (size_t f = 0; f < d.frames.size(); f++) {
            const DecodedFrame& fr = d.frames[f];
            CHECK(fr.transparent >= 0 && !fr.localTable);
            CHECK(fr.dispose == 2);
            int keyMisses = 0, wrongTransparent = 0;
            for (size_t i = 0; i < fr.indices.size(); i++) {
                const uint8_t* p = &frames[f].bgr[i * 3];
                const bool key = p[0] == 0 && p[1] == 255 && p[2] == 0;
                if (key && fr.indices[i] != fr.transparent) keyMisses++;
                if (!key && fr.indices[i] == fr.transparent) wrongTransparent++;
            }
            CHECK(keyMisses == 0);
            // Only dithering reserves the transparent index for key pixels.
            if (dither) CHECK(wrongTransparent == 0);
        }
    }
}

static void testPaletteModeArguments() {
    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    uint8_t px[2 * 2 * 4] = { 10, 20, 30, 255, 40, 50, 60, 255,
                              70, 80, 90, 255, 100, 110, 120, 255 };

    CHECK(e->paletteMode == GIFENC_PALETTE_LOCAL);
    CHECK(GifEncoder_setPaletteMode(NULL, GIFENC_PALETTE_GLOBAL) == 0);
    CHECK(GifEncoder_setPaletteMode(e, 2) == 0);
    CHECK(GifEncoder_setPaletteMode(e, -1) == 0);
    CHECK(e->paletteMode == GIFENC_PALETTE_LOCAL);
    CHECK(GifEncoder_addPaletteSample(e, px, 2, 2) == 0); // LOCAL mode takes no samples

    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1);
    CHECK(GifEncoder_addPaletteSample(NULL, px, 2, 2) == 0);
    CHECK(GifEncoder_addPaletteSample(e, NULL, 2, 2) == 0);
    CHECK(GifEncoder_addPaletteSample(e, px, 0, 2) == 0);
    CHECK(GifEncoder_addPaletteSample(e, px, 2, -1) == 0);
    CHECK(GifEncoder_addPaletteSample(e, px, 70000, 1) == 0);
    CHECK(GifEncoder_addPaletteSample(e, px, 40000, 40000) == 0);
    CHECK(e->paletteSamples == NULL);
    CHECK(GifEncoder_addPaletteSample(e, px, 2, 2) == 1); // allowed before the stream starts
    CHECK(e->paletteSamples != NULL);
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_LOCAL) == 1); // discards samples
    CHECK(e->paletteSamples == NULL);
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1);

    FILE* f = tmpfile();
    CHECK(f != NULL);
    if (!f) { GifEncoder_destroy(e); return; }
    CHECK(GifEncoder_startStream(e, f) == 1);
    CHECK(GifEncoder_addPaletteSample(e, px, 2, 2) == 1);
    CHECK(GifEncoder_addFrame(e, px, 0, 2) == 0);                    // failed frame: nothing fixed yet
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1);
    CHECK(e->paletteSamples != NULL);
    CHECK(GifEncoder_addFrame(e, px, 2, 2) == 1);
    CHECK(e->paletteSamples == NULL && e->globalPalette != NULL); // samples consumed
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_LOCAL) == 0);
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 0);
    CHECK(GifEncoder_addPaletteSample(e, px, 2, 2) == 0);
    CHECK(GifEncoder_addFrame(e, px, 2, 2) == 1);
    CHECK(GifEncoder_finish(e) == 1);
    CHECK(e->paletteMode == GIFENC_PALETTE_GLOBAL); // the mode persists like other settings
    CHECK(e->paletteSamples == NULL && e->globalPalette == NULL);
    Bytes gif;
    CHECK(readStream(f, &gif));
    fclose(f);
    DecodedGif d;
    CHECK(decodeGif(gif, &d) && d.frames.size() == 2);
    if (d.frames.size() == 2) CHECK(!d.frames[1].localTable);
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_LOCAL) == 1); // a new stream may change it
    GifEncoder_destroy(e);

    // Destroying an encoder that still holds samples releases them (checked by sanitizers).
    e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1);
    CHECK(GifEncoder_addPaletteSample(e, px, 2, 2) == 1);
    GifEncoder_destroy(e);
}

// Streams frames on an existing encoder with the settings encodeFrames uses by default.
static bool streamOnEncoder(GifEncoder* e, const std::vector<Frame>& frames,
                            const std::vector<Frame>* samples, Bytes* out) {
    FILE* f = tmpfile();
    if (!f) return false;
    bool ok = GifEncoder_startStream(e, f) == 1;
    for (size_t i = 0; ok && samples && i < samples->size(); i++) {
        Bytes rgba = bgrToRgba((*samples)[i].bgr);
        ok = GifEncoder_addPaletteSample(e, &rgba[0], (*samples)[i].w, (*samples)[i].h) == 1;
    }
    for (size_t i = 0; ok && i < frames.size(); i++) {
        Bytes rgba = bgrToRgba(frames[i].bgr);
        ok = GifEncoder_addFrame(e, &rgba[0], frames[i].w, frames[i].h) == 1;
    }
    ok = (GifEncoder_finish(e) == 1) && ok;
    ok = ok && readStream(f, out);
    fclose(f);
    return ok;
}

// finish() discards the samples and the shared palette, so a reused encoder starts fresh.
static void testGlobalPaletteReuseAfterFinish() {
    std::vector<Frame> frames;
    frames.push_back(makeScene(32, 24, true));
    frames.push_back(makeScene(32, 24, false));
    std::vector<Frame> samples(1, makeScene(32, 24, false));
    EncodeOptions withSamples, without;
    withSamples.paletteMode = without.paletteMode = GIFENC_PALETTE_GLOBAL;
    withSamples.paletteSamples = &samples;
    Bytes expect1, expect2;
    CHECK(encodeFrames(frames, withSamples, &expect1));
    CHECK(encodeFrames(frames, without, &expect2));
    CHECK(expect1 != expect2);

    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    GifEncoder_setDelay(e, 100);
    GifEncoder_setRepeat(e, 0);
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1);
    Bytes s1, s2;
    CHECK(streamOnEncoder(e, frames, &samples, &s1));
    CHECK(streamOnEncoder(e, frames, NULL, &s2));
    CHECK(s1 == expect1);
    CHECK(s2 == expect2);
    GifEncoder_destroy(e);
}

// finish() on an encoder whose stream never started still discards collected samples.
static void testFinishWithoutStreamDiscardsSamples() {
    std::vector<Frame> frames;
    frames.push_back(makeScene(32, 24, true));
    frames.push_back(makeScene(32, 24, false));
    std::vector<Frame> stale(1, makeScene(32, 24, true));
    std::vector<Frame> fresh(1, makeScene(32, 24, false));
    EncodeOptions opt; opt.paletteMode = GIFENC_PALETTE_GLOBAL; opt.paletteSamples = &fresh;
    Bytes expected;
    CHECK(encodeFrames(frames, opt, &expected));

    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    GifEncoder_setDelay(e, 100);
    GifEncoder_setRepeat(e, 0);
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1);
    Bytes staleRgba = bgrToRgba(stale[0].bgr);
    CHECK(GifEncoder_addPaletteSample(e, &staleRgba[0], stale[0].w, stale[0].h) == 1);
    CHECK(GifEncoder_startFile(e, "/nonexistent-gifencoder-dir/out.gif") == 0);
    CHECK(GifEncoder_finish(e) == 0);
    CHECK(e->paletteSamples == NULL && e->globalPalette == NULL);
    CHECK(e->paletteMode == GIFENC_PALETTE_GLOBAL);
    Bytes got;
    CHECK(streamOnEncoder(e, frames, &fresh, &got));
    CHECK(got == expected);
    GifEncoder_destroy(e);
}

// The low-level GifEncoder_analyzePixels path trains the same shared palette as addFrame
// and fixes it for the rest of the stream.
static void testGlobalPaletteAnalyzePixels() {
    const int w = 24, h = 18;
    std::vector<Frame> samples;
    samples.push_back(makeScene(w, h, true));
    samples.push_back(makeScene(w, h, false));
    std::vector<Frame> frames(1, makeNoise(w, h, 4));
    EncodeOptions opt; opt.paletteMode = GIFENC_PALETTE_GLOBAL; opt.paletteSamples = &samples;
    Bytes gif;
    CHECK(encodeFrames(frames, opt, &gif));
    DecodedGif d;
    CHECK(decodeGif(gif, &d) && d.frames.size() == 1);
    if (d.frames.size() != 1) return;

    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    GifEncoder_setSize(e, w, h);
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1);
    for (size_t i = 0; i < samples.size(); i++) {
        Bytes rgba = bgrToRgba(samples[i].bgr);
        CHECK(GifEncoder_addPaletteSample(e, &rgba[0], w, h) == 1);
    }
    for (int pass = 0; pass < 2; pass++) {
        const Frame& f = pass == 0 ? frames[0] : samples[1];
        e->pixels = (uint8_t*)malloc(f.bgr.size());
        CHECK(e->pixels != NULL);
        if (!e->pixels) break;
        memcpy(e->pixels, &f.bgr[0], f.bgr.size());
        GifEncoder_analyzePixels(e);
        CHECK(e->pixels == NULL && e->indexedPixels != NULL && e->colorTab != NULL);
        CHECK(e->globalPalette != NULL && e->paletteSamples == NULL);
        if (!e->colorTab || !e->indexedPixels) break;
        CHECK(memcmp(e->colorTab, &d.frames[0].palette[0], 768) == 0); // same palette both passes
        if (pass == 0) CHECK(memcmp(e->indexedPixels, &d.frames[0].indices[0], (size_t)w * h) == 0);
    }
    Bytes rgba0 = bgrToRgba(samples[0].bgr);
    CHECK(GifEncoder_addPaletteSample(e, &rgba0[0], w, h) == 0); // palette already fixed
    GifEncoder_destroy(e);
}

static void testGlobalPalette() {
    testGlobalPaletteStructure();
    testGlobalPaletteDefaultsAndFirstFrame();
    testGlobalPaletteStaticPixelsStable();
    testGlobalPaletteDither();
    testGlobalPaletteSamples();
    testGlobalPaletteLargeReservoir();
    testGlobalPaletteTransparency();
    testPaletteModeArguments();
    testGlobalPaletteReuseAfterFinish();
    testFinishWithoutStreamDiscardsSamples();
    testGlobalPaletteAnalyzePixels();
    std::vector<Frame> samples;
    samples.push_back(makeScene(24, 16, true));
    samples.push_back(makeNoise(40, 30, 5));
    testDeterminismAcrossThreads(-1, GIFENC_PALETTE_GLOBAL, &samples);
    testDeterminismAcrossThreads(GIFENC_DITHER_FLOYD_STEINBERG, GIFENC_PALETTE_GLOBAL, NULL);
}
#endif

#ifndef GIFENC_PRINT_GOLDEN
// -------------------- Frame differencing and reserved transparency --------------------

static bool encodeDecodeComposite(const std::vector<Frame>& frames, const EncodeOptions& opt,
                                  DecodedGif* d, Composited* c) {
    Bytes gif;
    return encodeFrames(frames, opt, &gif) && decodeGif(gif, d) && d->frames.size() == frames.size() &&
           compositeGif(*d, c);
}

static int maxChannelError(const Bytes& a, const Bytes& b) {
    int m = 0;
    for (size_t i = 0; i < a.size() && i < b.size(); i++) m = std::max(m, absDiff(a[i], b[i]));
    return m;
}

// Writes a GIF by hand (one global table, LZW from the library) to check the compositor's
// handling of offsets, transparency and disposal 1, 2 and 3 against known canvases.
static void testCompositor() {
    struct HandFrame { int x, y, w, h, dispose, transparent; std::vector<uint8_t> idx; };
    const HandFrame frames[] = {
        { 0, 0, 3, 2, 1, -1, { 1, 1, 1, 1, 1, 1 } }, // fill with colour 1, keep
        { 1, 0, 2, 2, 3,  0, { 2, 0, 0, 2 } },       // draw 2 on a diagonal, then restore
        { 0, 1, 2, 1, 2, -1, { 3, 3 } },             // draw 3 on the bottom-left, then clear
        { 2, 1, 1, 1, 1,  0, { 0 } },                // fully transparent pixel
    };
    Bytes gif;
    const char* sig = "GIF89a";
    gif.insert(gif.end(), sig, sig + 6);
    const uint8_t lsd[] = { 3, 0, 2, 0, 0xF7, 0, 0 };
    gif.insert(gif.end(), lsd, lsd + 7);
    for (int i = 0; i < 256; i++) { gif.push_back((uint8_t)(i * 10)); gif.push_back((uint8_t)i); gif.push_back(0); }
    for (size_t k = 0; k < sizeof(frames) / sizeof(frames[0]); k++) {
        const HandFrame& f = frames[k];
        const uint8_t gce[] = { 0x21, 0xF9, 4, (uint8_t)((f.dispose << 2) | (f.transparent >= 0)), 0, 0,
                                (uint8_t)(f.transparent >= 0 ? f.transparent : 0), 0 };
        gif.insert(gif.end(), gce, gce + 8);
        const uint8_t desc[] = { 0x2C, (uint8_t)f.x, 0, (uint8_t)f.y, 0, (uint8_t)f.w, 0, (uint8_t)f.h, 0, 0 };
        gif.insert(gif.end(), desc, desc + 10);
        LZWEncoder* lzw = LZWEncoder_init(f.w, f.h, &f.idx[0], 8);
        CHECK(lzw != NULL);
        if (!lzw) return;
        size_t len = 0;
        uint8_t* data = LZW_encode(lzw, &len);
        LZWEncoder_free(lzw);
        CHECK(data != NULL);
        if (!data) return;
        gif.insert(gif.end(), data, data + len);
        free(data);
    }
    gif.push_back(0x3B);

    DecodedGif d;
    Composited c;
    CHECK(decodeGif(gif, &d) && d.frames.size() == 4);
    CHECK(compositeGif(d, &c));
    if (c.bgr.size() != 4) return;
    // Expected palette index per pixel after each frame, -1 = transparent.
    const int expected[4][6] = {
        { 1, 1, 1, 1, 1, 1 },
        { 1, 2, 1, 1, 1, 2 },  // frame 1 drawn; its disposal 3 restores frame 0's canvas
        { 1, 1, 1, 3, 3, 1 },  // frame 2 drawn; its disposal 2 clears the bottom-left two pixels
        { 1, 1, 1, -1, -1, 1 },
    };
    for (int k = 0; k < 4; k++)
        for (int p = 0; p < 6; p++) {
            const int e = expected[k][p];
            CHECK(c.opaque[k][p] == (e >= 0 ? 1 : 0));
            if (e >= 0) CHECK(c.bgr[k][p * 3 + 2] == e * 10 && c.bgr[k][p * 3 + 1] == e);
        }
}

static std::vector<Frame> movingSquareFrames(int w, int h, int n) {
    std::vector<Frame> frames;
    for (int t = 0; t < n; t++) frames.push_back(makeMovingSquare(w, h, t));
    return frames;
}

// Bounding box of pixels that differ between two frames; false when they are equal.
static bool diffBox(const Frame& a, const Frame& b, int* x, int* y, int* w, int* h) {
    int x0 = a.w, y0 = a.h, x1 = -1, y1 = -1;
    for (int py = 0; py < a.h; py++)
        for (int px = 0; px < a.w; px++) {
            const size_t i = ((size_t)py * a.w + px) * 3;
            if (memcmp(&a.bgr[i], &b.bgr[i], 3) == 0) continue;
            x0 = std::min(x0, px); x1 = std::max(x1, px);
            y0 = std::min(y0, py); y1 = std::max(y1, py);
        }
    if (x1 < 0) return false;
    *x = x0; *y = y0; *w = x1 - x0 + 1; *h = y1 - y0 + 1;
    return true;
}

static void testFrameDiffArguments() {
    CHECK(GifEncoder_setFrameDiff(NULL, GIFENC_FRAMEDIFF_ON, 0) == 0);
    CHECK(GifEncoder_setTransparentReserve(NULL, 1) == 0);
    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    CHECK(e->frameDiff == GIFENC_FRAMEDIFF_OFF && e->diffTolerance == 0 && e->transparentReserve == 0);
    CHECK(GifEncoder_setFrameDiff(e, 2, 0) == 0);
    CHECK(GifEncoder_setFrameDiff(e, -1, 0) == 0);
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, -1) == 0);
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 256) == 0);
    CHECK(e->frameDiff == GIFENC_FRAMEDIFF_OFF && e->diffTolerance == 0);
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 255) == 1);
    CHECK(e->frameDiff == GIFENC_FRAMEDIFF_ON && e->diffTolerance == 255);
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 7) == 1);
    CHECK(GifEncoder_setTransparentReserve(e, 5) == 1 && e->transparentReserve == 1);

    FILE* f = tmpfile();
    CHECK(f != NULL);
    if (f) {
        Frame fr = makeGradient(8, 6);
        Bytes rgba = bgrToRgba(fr.bgr);
        CHECK(GifEncoder_startStream(e, f) == 1);
        CHECK(GifEncoder_addFrame(e, &rgba[0], fr.w, fr.h) == 1);
        CHECK(e->diffState != NULL);
        // Locked once a frame of the stream is written.
        CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_OFF, 0) == 0);
        CHECK(GifEncoder_setTransparentReserve(e, 0) == 0);
        CHECK(e->frameDiff == GIFENC_FRAMEDIFF_ON && e->diffTolerance == 7 && e->transparentReserve == 1);
        CHECK(GifEncoder_finish(e) == 1);
        fclose(f);
    }
    // Settings persist across finish(); the state of the stream does not.
    CHECK(e->diffState == NULL);
    CHECK(e->frameDiff == GIFENC_FRAMEDIFF_ON && e->diffTolerance == 7 && e->transparentReserve == 1);
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_OFF, 0) == 1);
    CHECK(GifEncoder_setTransparentReserve(e, 0) == 1 && e->transparentReserve == 0);
    GifEncoder_destroy(e);
}

// With both features off (explicitly, or reserve on without a transparent colour) every
// default-mode golden case is byte-identical.
static void testFrameDiffOffIsDefault() {
    std::vector<GoldenCase> cases = goldenCases();
    for (size_t i = 0; i < cases.size(); i++) {
        const EncodeOptions& base = cases[i].opt;
        if (base.frameDiff >= 0 || base.transparentReserve >= 0) continue;
        EncodeOptions off = caseOptions(cases[i]);
        off.frameDiff = GIFENC_FRAMEDIFF_OFF;
        if (base.transparent < 0) off.transparentReserve = 1;
        Bytes a, b;
        CHECK(encodeFrames(cases[i].frames, caseOptions(cases[i]), &a));
        CHECK(encodeFrames(cases[i].frames, off, &b));
        CHECK(a == b);
    }
}

// Frame structure: first frame full and opaque, then the changed rectangle drawn over the
// previous frame with unchanged pixels transparent; an unchanged frame is 1x1 transparent.
static void testFrameDiffStructure() {
    const int w = 48, h = 32;
    std::vector<Frame> frames = movingSquareFrames(w, h, 4);
    frames.push_back(frames.back());
    for (int palette = 0; palette <= 1; palette++)
        for (int dither = 0; dither <= 1; dither++) {
            EncodeOptions opt;
            opt.paletteMode = palette; opt.dither = dither; opt.frameDiff = GIFENC_FRAMEDIFF_ON;
            opt.delayMs = 70; opt.dispose = 3; // ignored while differencing
            DecodedGif d;
            Composited c;
            CHECK(encodeDecodeComposite(frames, opt, &d, &c));
            if (d.frames.size() != frames.size()) continue;
            CHECK(d.width == w && d.height == h);
            for (size_t i = 0; i < d.frames.size(); i++) {
                const DecodedFrame& f = d.frames[i];
                CHECK(f.dispose == 1 && f.delay == 7);
                if (i == 0) {
                    CHECK(f.x == 0 && f.y == 0 && f.w == w && f.h == h && f.transparent < 0);
                    continue;
                }
                int bx = 0, by = 0, bw = 0, bh = 0;
                if (!diffBox(frames[i - 1], frames[i], &bx, &by, &bw, &bh)) {
                    CHECK(f.x == 0 && f.y == 0 && f.w == 1 && f.h == 1 && !f.localTable);
                    CHECK(f.transparent >= 0 && f.indices.size() == 1 && f.indices[0] == f.transparent);
                    continue;
                }
                CHECK(f.x == bx && f.y == by && f.w == bw && f.h == bh);
                CHECK(f.transparent >= 0);
                CHECK(f.localTable == (palette == GIFENC_PALETTE_LOCAL));
                // Exactly the unchanged pixels inside the rectangle are transparent.
                int wrong = 0;
                for (int y = 0; y < f.h; y++)
                    for (int x = 0; x < f.w; x++) {
                        const size_t p = ((size_t)(f.y + y) * w + f.x + x) * 3;
                        const bool same = memcmp(&frames[i].bgr[p], &frames[i - 1].bgr[p], 3) == 0;
                        if (same != (f.indices[(size_t)y * f.w + x] == f.transparent)) wrong++;
                    }
                CHECK(wrong == 0);
            }
            // Static pixels never change on screen, and nothing is left transparent.
            int flicker = 0, holes = 0;
            for (size_t i = 1; i < frames.size(); i++)
                for (size_t p = 0; p < (size_t)w * h; p++) {
                    if (!c.opaque[i][p]) holes++;
                    if (memcmp(&frames[i].bgr[p * 3], &frames[i - 1].bgr[p * 3], 3) == 0 &&
                        memcmp(&c.bgr[i][p * 3], &c.bgr[i - 1][p * 3], 3) != 0) flicker++;
                }
            CHECK(flicker == 0 && holes == 0);
        }

    // Without differencing the dispose setting still applies.
    EncodeOptions plain; plain.dispose = 3;
    DecodedGif d;
    CHECK(encodeAndDecode(frames, plain, &d));
    for (size_t i = 0; i < d.frames.size(); i++) CHECK(d.frames[i].dispose == 3);
}

// GLOBAL palette without dithering: the composited animation equals a full-frame encode
// with the same palette (the slot reserved via a transparent colour absent from the frames).
static void testFrameDiffGlobalMatchesFullFrames() {
    const int w = 64, h = 48;
    std::vector<Frame> frames = movingSquareFrames(w, h, 6);
    frames.push_back(frames.back());
    frames.push_back(makeNoise(w, h, 3)); // a full-canvas change
    frames.push_back(frames[2]);
    EncodeOptions diff, full;
    diff.paletteMode = full.paletteMode = GIFENC_PALETTE_GLOBAL;
    diff.frameDiff = GIFENC_FRAMEDIFF_ON;
    full.transparent = 0x010203; full.transparentReserve = 1;
    DecodedGif dd, df;
    Composited cd, cf;
    CHECK(encodeDecodeComposite(frames, diff, &dd, &cd));
    CHECK(encodeDecodeComposite(frames, full, &df, &cf));
    if (cd.bgr.size() != frames.size() || cf.bgr.size() != frames.size()) return;
    // Same palette apart from the reserved slot, which the reference fills with its colour.
    const int slot = df.frames[0].transparent;
    CHECK(slot >= 0 && dd.frames[1].transparent == slot);
    for (int i = 0; i < 256; i++)
        if (i != slot) CHECK(memcmp(&dd.frames[0].palette[i * 3], &df.frames[0].palette[i * 3], 3) == 0);
    for (size_t i = 0; i < frames.size(); i++) {
        CHECK(cd.bgr[i] == cf.bgr[i]);
        CHECK(std::count(cd.opaque[i].begin(), cd.opaque[i].end(), 1) == w * h);
    }
}

// LOCAL palette: changed rectangles train their own palette, so a small region of colours
// absent from the first frame is reproduced closely.
static void testFrameDiffLocalRegionPalette() {
    const int w = 64, h = 48;
    std::vector<Frame> frames(2, makeGradient(w, h));
    for (int y = 10; y < 20; y++)
        for (int x = 30; x < 42; x++) {
            uint8_t* p = &frames[1].bgr[((size_t)y * w + x) * 3];
            p[0] = (uint8_t)(100 + x); p[1] = (uint8_t)(10 + y); p[2] = 12;
        }
    EncodeOptions diff; diff.frameDiff = GIFENC_FRAMEDIFF_ON;
    DecodedGif d;
    Composited c;
    CHECK(encodeDecodeComposite(frames, diff, &d, &c));
    if (c.bgr.size() != 2) return;
    CHECK(d.frames[1].localTable && d.frames[1].x == 30 && d.frames[1].y == 10);
    CHECK(d.frames[1].w == 12 && d.frames[1].h == 10);
    CHECK(maxChannelError(c.bgr[1], frames[1].bgr) <= std::max(4, maxChannelError(c.bgr[0], frames[0].bgr)));
    EncodeOptions full;
    DecodedGif df;
    Composited cf;
    CHECK(encodeDecodeComposite(frames, full, &df, &cf));
    if (cf.bgr.size() == 2) CHECK(psnr(frames[1].bgr, c.bgr[1], w, h, 0) >= psnr(frames[1].bgr, cf.bgr[1], w, h, 0));
}

// Tolerance compares against the source that produced each displayed pixel, so slow changes
// cannot accumulate: the error stays within the tolerance plus the quantization error.
static void testFrameDiffToleranceDrift() {
    const int w = 16, h = 8, tol = 3;
    std::vector<Frame> frames;
    for (int t = 0; t < 20; t++) frames.push_back(makeSolid(w, h, (uint8_t)(100 + t), (uint8_t)(90 + t), (uint8_t)(80 + t)));
    for (int palette = 0; palette <= 1; palette++) {
        EncodeOptions diff, full;
        diff.paletteMode = full.paletteMode = palette;
        diff.frameDiff = GIFENC_FRAMEDIFF_ON; diff.diffTolerance = tol;
        DecodedGif d, df;
        Composited c, cf;
        CHECK(encodeDecodeComposite(frames, diff, &d, &c));
        CHECK(encodeDecodeComposite(frames, full, &df, &cf));
        if (c.bgr.size() != frames.size() || cf.bgr.size() != frames.size()) continue;
        int quant = 0, err = 0, unchangedFrames = 0;
        for (size_t i = 0; i < frames.size(); i++) {
            quant = std::max(quant, maxChannelError(cf.bgr[i], frames[i].bgr));
            err = std::max(err, maxChannelError(c.bgr[i], frames[i].bgr));
            if (d.frames[i].w == 1 && d.frames[i].h == 1) unchangedFrames++;
        }
        CHECK(err <= tol + quant);
        CHECK(unchangedFrames >= 10); // most steps are within the tolerance
    }

    // Small noise everywhere: a tolerance above its amplitude leaves only 1x1 frames.
    std::vector<Frame> noisy;
    for (uint32_t s = 0; s < 4; s++) {
        Frame f = makeGradient(32, 24);
        for (size_t i = 0; i < f.bgr.size(); i++) f.bgr[i] = (uint8_t)std::min(255, f.bgr[i] + (int)((i * 7 + s * 13) % 4));
        noisy.push_back(f);
    }
    EncodeOptions opt; opt.frameDiff = GIFENC_FRAMEDIFF_ON; opt.diffTolerance = 3;
    DecodedGif d;
    CHECK(encodeAndDecode(noisy, opt, &d));
    for (size_t i = 1; i < d.frames.size(); i++) CHECK(d.frames[i].w == 1 && d.frames[i].h == 1);
}

static int strayTransparent(const DecodedFrame& f, const Frame& src, int b, int g, int r, int* misses) {
    int stray = 0;
    *misses = 0;
    for (size_t i = 0; i < f.indices.size(); i++) {
        const uint8_t* p = &src.bgr[i * 3];
        const bool key = p[0] == b && p[1] == g && p[2] == r;
        if (!key && f.indices[i] == f.transparent) stray++;
        if (key && f.indices[i] != f.transparent) (*misses)++;
    }
    return stray;
}

// Without a reserved slot and dithering, pixels whose nearest entry is the transparent one
// also become transparent; with it, exactly the pixels of the transparent colour do.
static void testTransparentReserve() {
    const int w = 40, h = 30;
    std::vector<Frame> frames;
    frames.push_back(makeKeyed(w, h));
    frames.push_back(makeGradient(w, h)); // no key-coloured pixels
    frames.push_back(makeNoise(w, h, 4));
    EncodeOptions holes; holes.transparent = 0x00FF00;
    DecodedGif dh;
    CHECK(encodeAndDecode(frames, holes, &dh));
    int strayDefault = 0, misses = 0;
    for (size_t i = 0; i < dh.frames.size(); i++) strayDefault += strayTransparent(dh.frames[i], frames[i], 0, 255, 0, &misses);
    CHECK(strayDefault > 0); // the behaviour the reserved slot fixes

    for (int palette = 0; palette <= 1; palette++)
        for (int dither = 0; dither <= 1; dither++) {
            EncodeOptions opt;
            opt.paletteMode = palette; opt.dither = dither; opt.transparent = 0x00FF00; opt.transparentReserve = 1;
            DecodedGif d;
            CHECK(encodeAndDecode(frames, opt, &d));
            for (size_t i = 0; i < d.frames.size(); i++) {
                const DecodedFrame& f = d.frames[i];
                CHECK(f.transparent >= 0 && f.dispose == 2);
                CHECK(strayTransparent(f, frames[i], 0, 255, 0, &misses) == 0);
                CHECK(misses == 0);
                // The slot shows the transparent colour to decoders that ignore transparency.
                if (palette == GIFENC_PALETTE_LOCAL || i == 0) {
                    const uint8_t* slot = &f.palette[(size_t)f.transparent * 3];
                    CHECK(slot[0] == 0 && slot[1] == 255 && slot[2] == 0);
                }
            }
        }
}

// A transparent colour makes frames full-canvas, as without differencing; frames after it
// start again from a full frame.
static void testFrameDiffWithTransparentColour() {
    const int w = 40, h = 30;
    std::vector<Frame> frames;
    frames.push_back(makeKeyed(w, h));
    frames.push_back(makeKeyed(w, h));
    frames.push_back(makeGradient(w, h));
    for (int palette = 0; palette <= 1; palette++) {
        EncodeOptions diff, plain;
        diff.paletteMode = plain.paletteMode = palette;
        diff.transparent = plain.transparent = 0x00FF00;
        diff.frameDiff = GIFENC_FRAMEDIFF_ON;
        Bytes a, b;
        CHECK(encodeFrames(frames, diff, &a));
        CHECK(encodeFrames(frames, plain, &b));
        if (palette == GIFENC_PALETTE_LOCAL) CHECK(a == b);
        DecodedGif d;
        CHECK(decodeGif(a, &d) && d.frames.size() == frames.size());
        for (size_t i = 0; i < d.frames.size(); i++) {
            const DecodedFrame& f = d.frames[i];
            CHECK(f.w == w && f.h == h && f.dispose == 2 && f.transparent >= 0);
            int misses = 0;
            const int stray = strayTransparent(f, frames[i], 0, 255, 0, &misses);
            CHECK(misses == 0);
            // A shared palette reserves the slot for differencing, which the colour then uses.
            if (palette == GIFENC_PALETTE_GLOBAL) CHECK(stray == 0);
        }
    }

    // Setting the colour mid-stream: those frames are full, and the next one is full again.
    GifEncoder* e = GifEncoder_create();
    FILE* f = tmpfile();
    CHECK(e != NULL && f != NULL);
    if (!e || !f) { GifEncoder_destroy(e); if (f) fclose(f); return; }
    std::vector<Frame> moving = movingSquareFrames(w, h, 5);
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 0) == 1);
    CHECK(GifEncoder_startStream(e, f) == 1);
    for (size_t i = 0; i < moving.size(); i++) {
        GifEncoder_setTransparent(e, i == 2 ? 0x00FF00 : -1);
        Bytes rgba = bgrToRgba(moving[i].bgr);
        CHECK(GifEncoder_addFrame(e, &rgba[0], w, h) == 1);
    }
    CHECK(GifEncoder_finish(e) == 1);
    Bytes gif;
    CHECK(readStream(f, &gif));
    fclose(f);
    GifEncoder_destroy(e);
    DecodedGif d;
    Composited c;
    CHECK(decodeGif(gif, &d) && d.frames.size() == moving.size() && compositeGif(d, &c));
    if (d.frames.size() != moving.size()) return;
    const bool fullFrame[] = { true, false, true, true, false };
    for (size_t i = 0; i < d.frames.size(); i++) {
        CHECK((d.frames[i].w == w && d.frames[i].h == h) == fullFrame[i]);
        CHECK(d.frames[i].dispose == (i == 2 ? 2 : 1));
    }
    // Frame 2 has no key-coloured pixels but is disposed to background, so frame 3 must redraw.
    for (size_t i = 3; i < c.opaque.size(); i++) CHECK(std::count(c.opaque[i].begin(), c.opaque[i].end(), 1) == w * h);
}

// A reused encoder gives the same output as a fresh one for every stream.
static void testFrameDiffReuseAfterFinish() {
    std::vector<Frame> frames = movingSquareFrames(40, 30, 3);
    EncodeOptions opt; opt.frameDiff = GIFENC_FRAMEDIFF_ON; opt.diffTolerance = 2;
    Bytes expected;
    CHECK(encodeFrames(frames, opt, &expected));
    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    GifEncoder_setDelay(e, 100);
    GifEncoder_setRepeat(e, 0);
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 2) == 1);
    Bytes s1, s2;
    CHECK(streamOnEncoder(e, frames, NULL, &s1));
    CHECK(streamOnEncoder(e, frames, NULL, &s2));
    CHECK(s1 == expected && s2 == expected);
    GifEncoder_destroy(e);
}

static void testFrameDiffDeterminism() {
    std::vector<Frame> frames = movingSquareFrames(48, 40, 4);
    frames.push_back(makeNoise(48, 40, 2));
    for (int dither = 0; dither <= 1; dither++) {
        EncodeOptions opt; opt.frameDiff = GIFENC_FRAMEDIFF_ON; opt.dither = dither; opt.diffTolerance = 1;
        Bytes a, t1, t2;
        CHECK(encodeFrames(frames, opt, &a));
        bool ok1 = false, ok2 = false;
        std::thread th1([&]() { ok1 = encodeFrames(frames, opt, &t1); });
        std::thread th2([&]() { ok2 = encodeFrames(frames, opt, &t2); });
        th1.join();
        th2.join();
        CHECK(ok1 && ok2 && t1 == a && t2 == a);
    }
}

// Encodes frames on an encoder whose GLOBAL palette was fixed by GifEncoder_analyzePixels from
// the first frame with frame differencing off, so the palette has no reserved slot. With
// `force`, differencing is then switched on by writing the field directly, past the setter.
static bool encodeAfterFixedPalette(const std::vector<Frame>& frames, int dither, bool force, Bytes* out) {
    GifEncoder* e = GifEncoder_create();
    FILE* f = tmpfile();
    bool ok = e != NULL && f != NULL;
    if (ok) {
        const Frame& first = frames[0];
        GifEncoder_setDelay(e, 100);
        GifEncoder_setRepeat(e, 0);
        GifEncoder_setDither(e, dither);
        GifEncoder_setSize(e, first.w, first.h);
        ok = GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1;
        e->pixels = (uint8_t*)malloc(first.bgr.size());
        ok = ok && e->pixels != NULL;
        if (ok) {
            memcpy(e->pixels, &first.bgr[0], first.bgr.size());
            GifEncoder_analyzePixels(e);
            ok = e->globalPalette != NULL;
        }
        // A palette fixed without a slot cannot leave pixels transparent.
        CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 0) == 0);
        CHECK(e->frameDiff == GIFENC_FRAMEDIFF_OFF);
        CHECK(GifEncoder_setTransparentReserve(e, 1) == 0);
        CHECK(GifEncoder_setTransparentReserve(e, 0) == 1 && e->transparentReserve == 0);
        CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_OFF, 3) == 1);
        if (force) e->frameDiff = GIFENC_FRAMEDIFF_ON;
        ok = ok && GifEncoder_startStream(e, f) == 1;
        for (size_t i = 0; ok && i < frames.size(); i++) {
            Bytes rgba = bgrToRgba(frames[i].bgr);
            ok = GifEncoder_addFrame(e, &rgba[0], frames[i].w, frames[i].h) == 1;
        }
        ok = (GifEncoder_finish(e) == 1) && ok;
        ok = ok && readStream(f, out);
    }
    if (f) fclose(f);
    GifEncoder_destroy(e);
    return ok;
}

// Regression: a GLOBAL palette fixed through GifEncoder_analyzePixels before differencing was
// enabled has no reserved slot; differencing must not write the missing slot as index 255.
static void testFrameDiffAfterFixedPalette() {
    const int w = 40, h = 30;
    std::vector<Frame> frames = movingSquareFrames(w, h, 4);
    frames.push_back(frames.back());
    for (int dither = 0; dither <= 1; dither++) {
        Bytes plain, forced;
        CHECK(encodeAfterFixedPalette(frames, dither, false, &plain));
        CHECK(encodeAfterFixedPalette(frames, dither, true, &forced));
        DecodedGif dp, df;
        Composited cp, cf;
        CHECK(decodeGif(plain, &dp) && compositeGif(dp, &cp) && cp.bgr.size() == frames.size());
        CHECK(decodeGif(forced, &df) && compositeGif(df, &cf) && cf.bgr.size() == frames.size());
        if (cp.bgr.size() != frames.size() || cf.bgr.size() != frames.size()) continue;
        CHECK(dp.frames[0].palette == df.frames[0].palette);
        for (size_t i = 0; i < frames.size(); i++) {
            const DecodedFrame& f = df.frames[i];
            CHECK(dp.frames[i].transparent < 0 && dp.frames[i].w == w && dp.frames[i].h == h);
            CHECK(std::count(cf.opaque[i].begin(), cf.opaque[i].end(), 1) == w * h);
            if (f.w == 1 && f.h == 1 && i > 0) {
                CHECK(f.indices.size() == 1 && f.indices[0] == f.transparent); // unchanged frame
                continue;
            }
            // Without a slot, changed rectangles are drawn opaque.
            CHECK(f.transparent < 0 && f.dispose == 1);
            if (i > 0) CHECK(f.w < w);
            if (!dither) CHECK(cf.bgr[i] == cp.bgr[i]);
        }
    }
}

// Inside a changed rectangle, pixels left transparent must keep the source that produced
// their displayed colour as the reference, or slow changes accumulate without bound.
static void testFrameDiffToleranceInsideRectangle() {
    const int w = 32, h = 16, tol = 3, n = 20;
    std::vector<Frame> frames;
    for (int t = 0; t < n; t++) {
        Frame f = makeSolid(w, h, 200, 180, 40);
        for (int y = 4; y < 12; y++)
            for (int x = 8; x < 16; x++) {
                uint8_t* p = &f.bgr[((size_t)y * w + x) * 3];
                p[0] = (uint8_t)(60 + 2 * t); p[1] = (uint8_t)(70 + 2 * t); p[2] = (uint8_t)(120 + 2 * t);
            }
        // Opposite corners change every frame, so the rectangle always covers the block.
        const uint8_t v = (t & 1) ? 10 : 250;
        memset(&f.bgr[0], v, 3);
        memset(&f.bgr[((size_t)(h - 1) * w + (w - 1)) * 3], v, 3);
        frames.push_back(f);
    }
    EncodeOptions diff, full;
    diff.frameDiff = GIFENC_FRAMEDIFF_ON; diff.diffTolerance = tol;
    DecodedGif d, df;
    Composited c, cf;
    CHECK(encodeDecodeComposite(frames, diff, &d, &c));
    CHECK(encodeDecodeComposite(frames, full, &df, &cf));
    if (c.bgr.size() != (size_t)n || cf.bgr.size() != (size_t)n) return;
    int quant = 0, err = 0, redrawn = 0;
    const size_t probe = (size_t)8 * w + 12; // inside the block
    for (int t = 0; t < n; t++) {
        quant = std::max(quant, maxChannelError(cf.bgr[t], frames[t].bgr));
        err = std::max(err, maxChannelError(c.bgr[t], frames[t].bgr));
        const DecodedFrame& f = d.frames[t];
        if (t > 0) CHECK(f.x == 0 && f.y == 0 && f.w == w && f.h == h);
        if (t > 0 && f.indices[probe] != f.transparent) redrawn++;
    }
    CHECK(err <= tol + quant);
    CHECK(redrawn >= n / 3 && redrawn < n - 1); // redrawn every second step, not every frame
}

// Fixes a GLOBAL palette from a gradient through GifEncoder_analyzePixels.
static bool fixPaletteWithAnalyze(GifEncoder* e) {
    const Frame f = makeGradient(16, 12);
    GifEncoder_setSize(e, f.w, f.h);
    e->pixels = (uint8_t*)malloc(f.bgr.size());
    if (!e->pixels) return false;
    memcpy(e->pixels, &f.bgr[0], f.bgr.size());
    GifEncoder_analyzePixels(e);
    return e->globalPalette != NULL;
}

// For a shared palette fixed without a slot, the setters refuse only switching a setting on;
// repeating the current value succeeds and changes nothing.
static void testSettersOnFixedPalette() {
    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1);
    CHECK(GifEncoder_setTransparentReserve(e, 1) == 1);
    CHECK(fixPaletteWithAnalyze(e)); // no transparent colour, so no slot is reserved
    CHECK(GifEncoder_setTransparentReserve(e, 1) == 1 && e->transparentReserve == 1);
    CHECK(GifEncoder_setTransparentReserve(e, 0) == 1 && e->transparentReserve == 0);
    CHECK(GifEncoder_setTransparentReserve(e, 1) == 0 && e->transparentReserve == 0);
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 0) == 0 && e->frameDiff == GIFENC_FRAMEDIFF_OFF);
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_OFF, 4) == 1 && e->diffTolerance == 4);
    e->frameDiff = GIFENC_FRAMEDIFF_ON; // already on (set past the setter): repeating succeeds
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 2) == 1);
    CHECK(e->frameDiff == GIFENC_FRAMEDIFF_ON && e->diffTolerance == 2);
    GifEncoder_destroy(e);

    // With differencing on first, the shared palette reserves a slot and both setters accept.
    e = GifEncoder_create();
    CHECK(e != NULL);
    if (!e) return;
    CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1);
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 0) == 1);
    CHECK(fixPaletteWithAnalyze(e));
    CHECK(GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 5) == 1 && e->diffTolerance == 5);
    CHECK(GifEncoder_setTransparentReserve(e, 1) == 1 && e->transparentReserve == 1);
    GifEncoder_destroy(e);
}

static void testFrameDiff() {
    testCompositor();
    testFrameDiffArguments();
    testFrameDiffOffIsDefault();
    testFrameDiffStructure();
    testFrameDiffGlobalMatchesFullFrames();
    testFrameDiffLocalRegionPalette();
    testFrameDiffToleranceDrift();
    testFrameDiffToleranceInsideRectangle();
    testFrameDiffAfterFixedPalette();
    testSettersOnFixedPalette();
    testTransparentReserve();
    testFrameDiffWithTransparentColour();
    testFrameDiffReuseAfterFinish();
    testFrameDiffDeterminism();
}
#endif

#ifdef GIFENC_PRINT_GOLDEN
int main() {
    std::vector<GoldenCase> cases = goldenCases();
    for (size_t i = 0; i < cases.size(); i++) {
        Bytes gif;
        if (!encodeFrames(cases[i].frames, caseOptions(cases[i]), &gif)) return 1;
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
    testGlobalPalette();
    testFrameDiff();

    if (g_failures) {
        fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("All %d checks passed\n", g_checks);
    return 0;
}
#endif
