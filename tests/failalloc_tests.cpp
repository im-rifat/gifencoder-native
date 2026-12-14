// Allocation-failure regression tests.
// Links against a copy of the library compiled with -include tests/failalloc.h, which
// routes the library's malloc/calloc/realloc/free through the allocator defined here.
// This file itself is compiled without that header.

#include "GifEncoder.hpp"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vector>

typedef std::vector<uint8_t> Bytes;

// Reorders a BGR fixture buffer into the RGBA input the encoder takes (alpha opaque, ignored).
// Allocates through the default operator new, so it does not perturb the library allocator counts.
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

// -------------------- Counting, failing allocator --------------------

static long g_live = 0;   // library allocations not yet freed
static long g_calls = 0;  // allocation calls since the last reset
static long g_failAt = 0; // 1-based call number to fail, 0 = never

static bool shouldFail() {
    ++g_calls;
    return g_failAt != 0 && g_calls == g_failAt;
}

extern "C" {
void* failalloc_malloc(size_t size) {
    if (shouldFail()) return NULL;
    void* p = malloc(size);
    if (p) g_live++;
    return p;
}

void* failalloc_calloc(size_t count, size_t size) {
    if (shouldFail()) return NULL;
    void* p = calloc(count, size);
    if (p) g_live++;
    return p;
}

void* failalloc_realloc(void* ptr, size_t size) {
    if (shouldFail()) return NULL; // like realloc, leaves ptr untouched
    void* p = realloc(ptr, size);
    if (p && !ptr) g_live++;
    return p;
}

void failalloc_free(void* ptr) {
    if (ptr) g_live--;
    free(ptr);
}
}

static void armFailure(long callNumber) {
    g_calls = 0;
    g_failAt = callNumber;
}

static void disarm() {
    g_failAt = 0;
}

// -------------------- Helpers --------------------

struct Config {
    int dither;
    bool transparent;
    bool padded; // canvas larger than the frame, exercising the crop/pad copy
    int paletteMode;
    bool samples; // add palette samples before the first frame (GIFENC_PALETTE_GLOBAL only)
    bool frameDiff; // GIFENC_FRAMEDIFF_ON, with frames that change partly and then not at all
    bool reserve;   // GifEncoder_setTransparentReserve
};

static const int kFrameW = 24, kFrameH = 16;

// Gradient with a green (0x00FF00) block used as the transparent key.
static Bytes makeFrame(int seed) {
    Bytes px((size_t)kFrameW * kFrameH * 3);
    for (int y = 0; y < kFrameH; y++)
        for (int x = 0; x < kFrameW; x++) {
            uint8_t* p = &px[((size_t)y * kFrameW + x) * 3];
            const bool key = x >= 4 && x < 10 && y >= 4 && y < 9;
            p[0] = key ? 0 : (uint8_t)(y * 15 + seed * 40);
            p[1] = key ? 255 : (uint8_t)(x * 10);
            p[2] = key ? 0 : (uint8_t)(255 - x * 10 - seed * 20);
        }
    return px;
}

// Frames encoded for a configuration. With frame differencing, the second frame changes a
// block (a sub-rectangle frame) and the third repeats it (a 1x1 unchanged frame).
static std::vector<Bytes> makeFrames(const Config& c) {
    std::vector<Bytes> frames;
    frames.push_back(makeFrame(1));
    if (!c.frameDiff) {
        frames.push_back(makeFrame(2));
        return frames;
    }
    Bytes changed = makeFrame(1);
    for (int y = 2; y < 10; y++)
        for (int x = 12; x < 20; x++) {
            uint8_t* p = &changed[((size_t)y * kFrameW + x) * 3];
            p[0] = (uint8_t)(x * 9); p[1] = 30; p[2] = (uint8_t)(y * 20);
        }
    frames.push_back(changed);
    frames.push_back(changed);
    return frames;
}

static GifEncoder* createEncoder(const Config& c, FILE* f) {
    GifEncoder* e = GifEncoder_create();
    if (!e) return NULL;
    if (c.padded) GifEncoder_setSize(e, kFrameW + 5, kFrameH + 3);
    GifEncoder_setDither(e, c.dither);
    GifEncoder_setRepeat(e, 0);
    if (c.transparent) GifEncoder_setTransparent(e, 0x00FF00);
    bool ok = GifEncoder_setPaletteMode(e, c.paletteMode) == 1;
    if (ok && c.frameDiff) ok = GifEncoder_setFrameDiff(e, GIFENC_FRAMEDIFF_ON, 0) == 1;
    if (ok && c.reserve) ok = GifEncoder_setTransparentReserve(e, 1) == 1;
    if (ok && c.samples) {
        Bytes sample = bgrToRgba(makeFrame(3));
        ok = GifEncoder_addPaletteSample(e, &sample[0], kFrameW, kFrameH) == 1;
    }
    if (!ok || GifEncoder_startStream(e, f) != 1) {
        GifEncoder_destroy(e);
        return NULL;
    }
    return e;
}

static long streamSize(FILE* f) {
    fflush(f);
    return ftell(f);
}

static Bytes readAll(FILE* f) {
    Bytes out;
    fflush(f);
    long size = ftell(f);
    if (size <= 0 || fseek(f, 0, SEEK_SET) != 0) return out;
    out.resize((size_t)size);
    if (fread(&out[0], 1, out.size(), f) != out.size()) out.clear();
    return out;
}

// Encodes the configuration's frames with no failures; returns the bytes and the number of
// allocation calls made by addFrame for each frame.
static Bytes encodeReference(const Config& c, std::vector<long>* calls) {
    Bytes out;
    FILE* f = tmpfile();
    if (!f) return out;
    std::vector<Bytes> frames = makeFrames(c);
    calls->assign(frames.size(), 0);
    GifEncoder* e = createEncoder(c, f);
    if (e) {
        for (size_t i = 0; i < frames.size(); i++) {
            Bytes rgba = bgrToRgba(frames[i]);
            armFailure(0);
            CHECK(GifEncoder_addFrame(e, &rgba[0], kFrameW, kFrameH) == 1);
            (*calls)[i] = g_calls;
        }
        CHECK(GifEncoder_finish(e) == 1);
        out = readAll(f);
        GifEncoder_destroy(e);
    }
    fclose(f);
    return out;
}

// Fails allocation call `failCall` of frame number `failFrame`, then retries that frame.
// The stream must be unchanged by the failed call and the final output must equal the
// failure-free reference.
static void runFailureCase(const Config& c, size_t failFrame, long failCall, const Bytes& reference) {
    FILE* f = tmpfile();
    CHECK(f != NULL);
    if (!f) return;
    std::vector<Bytes> frames = makeFrames(c);
    GifEncoder* e = createEncoder(c, f);
    CHECK(e != NULL);
    if (e) {
        for (size_t i = 0; i < frames.size(); i++) {
            Bytes rgba = bgrToRgba(frames[i]);
            if (i == failFrame) {
                const long before = streamSize(f);
                const long live = g_live;
                armFailure(failCall);
                const int r = GifEncoder_addFrame(e, &rgba[0], kFrameW, kFrameH);
                disarm();
                if (r != 0) {
                    fprintf(stderr, "dither=%d transparent=%d padded=%d palette=%d samples=%d diff=%d reserve=%d frame=%d call=%ld not reported\n",
                            c.dither, (int)c.transparent, (int)c.padded, c.paletteMode, (int)c.samples,
                            (int)c.frameDiff, (int)c.reserve, (int)failFrame, failCall);
                }
                CHECK(r == 0);
                CHECK(streamSize(f) == before);
                CHECK(g_live <= live); // nothing allocated by the failed call is kept
            }
            CHECK(GifEncoder_addFrame(e, &rgba[0], kFrameW, kFrameH) == 1);
        }
        CHECK(GifEncoder_finish(e) == 1);
        CHECK(readAll(f) == reference);
        GifEncoder_destroy(e);
    }
    fclose(f);
    CHECK(g_live == 0);
}

static void testCreateFailure() {
    armFailure(1);
    GifEncoder* e = GifEncoder_create();
    disarm();
    CHECK(e == NULL);
    CHECK(g_live == 0);
}

static void testFrameAllocationFailures() {
    // palette: 0 = LOCAL, 1 = GLOBAL trained on the first frame, 2 = GLOBAL with samples
    for (int palette = 0; palette <= 2; palette++)
    for (int dither = 0; dither <= 1; dither++)
    for (int transparent = 0; transparent <= 1; transparent++)
    for (int padded = 0; padded <= 1; padded++)
    for (int frameDiff = 0; frameDiff <= 1; frameDiff++)
    for (int reserve = 0; reserve <= 1; reserve++) {
        Config c;
        c.dither = dither ? GIFENC_DITHER_FLOYD_STEINBERG : GIFENC_DITHER_NONE;
        c.transparent = transparent != 0;
        c.padded = padded != 0;
        c.paletteMode = palette ? GIFENC_PALETTE_GLOBAL : GIFENC_PALETTE_LOCAL;
        c.samples = palette == 2;
        c.frameDiff = frameDiff != 0;
        c.reserve = reserve != 0;

        std::vector<long> calls;
        const Bytes reference = encodeReference(c, &calls);
        CHECK(!reference.empty());
        CHECK(g_live == 0);
        for (size_t i = 0; i < calls.size(); i++) {
            CHECK(calls[i] > 0);
            for (long k = 1; k <= calls[i]; k++) runFailureCase(c, i, k, reference);
        }
    }
}

// Sample sizes chosen so the second call has to grow the reservoir.
static const int kSampleSizes[2][2] = { { 6, 4 }, { 64, 48 } };

static Bytes makeSample(int w, int h, int seed) {
    Bytes px((size_t)w * h * 3);
    for (size_t i = 0; i < px.size(); i++) px[i] = (uint8_t)(i * 7 + seed * 31);
    return px;
}

// Encodes two palette samples and two frames in GLOBAL mode. If failCall > 0, allocation
// call failCall of sample number failSample fails first; the call must report 0, release
// what it allocated and leave the reservoir as before, so retrying gives the reference.
static Bytes encodeWithSamples(int failSample, long failCall, long* sampleCalls) {
    Bytes out;
    FILE* f = tmpfile();
    CHECK(f != NULL);
    if (!f) return out;
    GifEncoder* e = GifEncoder_create();
    CHECK(e != NULL);
    if (e) {
        CHECK(GifEncoder_setPaletteMode(e, GIFENC_PALETTE_GLOBAL) == 1);
        CHECK(GifEncoder_startStream(e, f) == 1);
        for (int s = 0; s < 2; s++) {
            const int w = kSampleSizes[s][0], h = kSampleSizes[s][1];
            Bytes px = bgrToRgba(makeSample(w, h, s));
            if (s == failSample && failCall > 0) {
                const long live = g_live;
                armFailure(failCall);
                CHECK(GifEncoder_addPaletteSample(e, &px[0], w, h) == 0);
                disarm();
                CHECK(g_live == live);
            }
            armFailure(0);
            CHECK(GifEncoder_addPaletteSample(e, &px[0], w, h) == 1);
            if (sampleCalls) sampleCalls[s] = g_calls;
        }
        for (int i = 1; i <= 2; i++) {
            Bytes frame = bgrToRgba(makeFrame(i));
            CHECK(GifEncoder_addFrame(e, &frame[0], kFrameW, kFrameH) == 1);
        }
        CHECK(GifEncoder_finish(e) == 1);
        out = readAll(f);
        GifEncoder_destroy(e);
    }
    fclose(f);
    CHECK(g_live == 0);
    return out;
}

static void testPaletteSampleAllocationFailures() {
    long calls[2] = { 0, 0 };
    const Bytes reference = encodeWithSamples(-1, 0, calls);
    CHECK(!reference.empty());
    CHECK(calls[0] > 0 && calls[1] > 0);
    for (int s = 0; s < 2; s++)
        for (long k = 1; k <= calls[s]; k++) CHECK(encodeWithSamples(s, k, NULL) == reference);
}

int main() {
    testCreateFailure();
    testFrameAllocationFailures();
    testPaletteSampleAllocationFailures();

    if (g_failures) {
        fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("All %d checks passed\n", g_checks);
    return 0;
}
