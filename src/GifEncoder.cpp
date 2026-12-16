//
//  GifEncoder.cpp
//
//  Created by Rifat Rahman on 18/10/25.
//

#include "GifEncoder.hpp"
#include "lzwencoder.hpp"
#include "NeuQuant.hpp"
#include "FrameLimits.hpp"
#include <limits.h>
#include <math.h>

// -------------------- Shared palette state --------------------

// Upper bound on the pixels kept for training a shared palette (768 KiB of BGR). At the
// default quality NeuQuant learns from about a tenth of them, as for one 512x512 frame.
static const int kPaletteSampleCapacity = 1 << 18;
static const uint64_t kPaletteSampleSeed = 0x9E3779B97F4A7C15ULL;

// Uniform reservoir of internal BGR pixels, reordered from the RGBA pixels offered to every
// GifEncoder_addPaletteSample call.
struct PaletteSamples {
    uint8_t* bgr;
    int count;     // pixels stored
    int capacity;  // pixels allocated, at most kPaletteSampleCapacity
    uint64_t seen; // pixels offered so far
    uint64_t rng;  // splitmix64 state; integer-only so output matches on every platform
};

// Shared palette of a GIFENC_PALETTE_GLOBAL stream, fixed once the first frame is written.
struct GlobalPalette {
    NeuQuant network; // trained network, kept for NeuQuant_map
    uint8_t rgb[256 * 3];
    int reserved;     // palette slot reserved for transparency, -1 if none
};

// Frame differencing state of the current stream.
struct DiffState {
    uint8_t* ref; // width x height BGR: the source pixel that produced each displayed pixel
    int width;
    int height;
    int valid;    // ref describes the canvas left by the last frame written
};

static uint64_t nextRandom(uint64_t* state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static void freePaletteSamples(GifEncoder* encoder) {
    PaletteSamples* samples = (PaletteSamples*)encoder->paletteSamples;
    if (samples) {
        free(samples->bgr);
        free(samples);
    }
    encoder->paletteSamples = NULL;
}

static void freeSharedPaletteState(GifEncoder* encoder) {
    freePaletteSamples(encoder);
    free(encoder->globalPalette);
    encoder->globalPalette = NULL;
}

static void freeDiffState(GifEncoder* encoder) {
    DiffState* diff = (DiffState*)encoder->diffState;
    if (diff) {
        free(diff->ref);
        free(diff);
    }
    encoder->diffState = NULL;
}

// Returns the diff state sized to the canvas, allocating it (invalid) when missing or when the
// canvas size changed. *created is set when the caller must free it if the frame then fails.
static DiffState* acquireDiffState(GifEncoder* encoder, int* created) {
    *created = 0;
    DiffState* diff = (DiffState*)encoder->diffState;
    if (diff && diff->width == encoder->width && diff->height == encoder->height) return diff;
    freeDiffState(encoder);
    diff = (DiffState*)calloc(1, sizeof(DiffState));
    if (!diff) return NULL;
    diff->ref = (uint8_t*)malloc((size_t)encoder->width * (size_t)encoder->height * 3);
    if (!diff->ref) {
        free(diff);
        return NULL;
    }
    diff->width = encoder->width;
    diff->height = encoder->height;
    encoder->diffState = diff;
    *created = 1;
    return diff;
}

// Makes `pending` (trained for the first frame) the stream's shared palette.
static void adoptGlobalPalette(GifEncoder* encoder, GlobalPalette* pending) {
    encoder->globalPalette = pending;
    freePaletteSamples(encoder);
}

static void releaseFrameBuffers(GifEncoder* encoder) {
    free(encoder->pixels);
    encoder->pixels = NULL;
    free(encoder->indexedPixels);
    encoder->indexedPixels = NULL;
    free(encoder->colorTab);
    encoder->colorTab = NULL;
}

// Reorders `pixels` RGBA pixels into internal BGR, dropping the alpha channel.
static inline void rgbaToBgr(uint8_t* dst, const uint8_t* src, size_t pixels) {
    for (size_t i = 0; i < pixels; i++, dst += 3, src += 4) {
        dst[0] = src[2]; // B
        dst[1] = src[1]; // G
        dst[2] = src[0]; // R
    }
}

// Copies the caller's width x height RGBA frame into an encoder-owned BGR buffer sized to the
// encoder's dimensions, dropping the alpha channel, so later stages never read past the
// caller's frame. Frames of a different size are cropped or padded with black, as in the
// original Java encoder.
static int copyFramePixels(GifEncoder* encoder, const uint8_t* pixel, int width, int height) {
    const int dstW = encoder->width;
    const int dstH = encoder->height;
    const size_t dstBytes = (size_t)dstW * (size_t)dstH * 3;

    if (width == dstW && height == dstH) {
        encoder->pixels = (uint8_t*)malloc(dstBytes);
        if (!encoder->pixels) return 0;
        rgbaToBgr(encoder->pixels, pixel, (size_t)dstW * (size_t)dstH);
        return 1;
    }

    encoder->pixels = (uint8_t*)calloc(dstBytes, 1);
    if (!encoder->pixels) return 0;
    const int copyW = width < dstW ? width : dstW;
    const int rows = height < dstH ? height : dstH;
    for (int y = 0; y < rows; y++) {
        rgbaToBgr(encoder->pixels + (size_t)y * dstW * 3, pixel + (size_t)y * width * 4,
                  (size_t)copyW);
    }
    return 1;
}

GifEncoder* GifEncoder_create() {
    GifEncoder* encoder = (GifEncoder*)malloc(sizeof(GifEncoder));
    if (!encoder) return NULL;
    encoder->width = 1;
    encoder->height = 1;
    encoder->x = 0;
    encoder->y = 0;
    encoder->transparent = -1;
    encoder->transIndex = 0;
    encoder->repeatCount = -1;
    encoder->delay = 0;
    encoder->started = 0;
    encoder->outputStream = NULL;
    encoder->pixels = NULL;
    encoder->indexedPixels = NULL;
    encoder->colorDepth = 8;
    encoder->colorTab = NULL;
    memset(encoder->usedEntry, 0, sizeof(encoder->usedEntry));
    encoder->palSize = 7;
    encoder->dispose = -1;
    encoder->closeStream = 0;
    encoder->firstFrame = 1;
    encoder->sizeSet = 0;
    encoder->sample = 10;
    encoder->dither = GIFENC_DITHER_NONE;
    encoder->paletteMode = GIFENC_PALETTE_LOCAL;
    encoder->globalPalette = NULL;
    encoder->paletteSamples = NULL;
    encoder->frameDiff = GIFENC_FRAMEDIFF_OFF;
    encoder->diffTolerance = 0;
    encoder->transparentReserve = 0;
    encoder->diffState = NULL;
    encoder->ditherStrength = 0.7f;
    encoder->saturationBoost = 2.0f;
    return encoder;
}

void GifEncoder_destroy(GifEncoder* encoder) {
    if (encoder) {
        if (encoder->pixels) free(encoder->pixels);
        if (encoder->indexedPixels) free(encoder->indexedPixels);
        if (encoder->colorTab) free(encoder->colorTab);
        freeSharedPaletteState(encoder);
        freeDiffState(encoder);
        free(encoder);
    }
}

void GifEncoder_setDelay(GifEncoder* encoder, int ms) {
    encoder->delay = ms / 10;
}

void GifEncoder_setDispose(GifEncoder* encoder, int code) {
    if (code >= 0) encoder->dispose = code;
}

void GifEncoder_setRepeat(GifEncoder* encoder, int iter) {
    if (iter >= 0) encoder->repeatCount = iter;
}

void GifEncoder_setTransparent(GifEncoder* encoder, int c) {
    encoder->transparent = c;
}

void GifEncoder_setFrameRate(GifEncoder* encoder, float fps) {
    if (fps != 0) encoder->delay = (int)(100.0 / fps);
}

void GifEncoder_setQuality(GifEncoder* encoder, int quality) {
    encoder->sample = quality > 0 ? quality : 1;
}

void GifEncoder_setDither(GifEncoder* encoder, int mode) {
    if (!encoder) return;
    encoder->dither = mode == GIFENC_DITHER_FLOYD_STEINBERG ? mode : GIFENC_DITHER_NONE;
}

void GifEncoder_setDitherStrength(GifEncoder* encoder, float strength) {
    if (!encoder) return;
    if (strength < 0.0f) strength = 0.0f;
    if (strength > 1.0f) strength = 1.0f;
    encoder->ditherStrength = strength;
}

void GifEncoder_setSaturationBoost(GifEncoder* encoder, float boost) {
    if (!encoder) return;
    if (boost < 0.0f) boost = 0.0f;
    if (boost > 4.0f) boost = 4.0f;
    encoder->saturationBoost = boost;
}

int GifEncoder_setPaletteMode(GifEncoder* encoder, int mode) {
    if (!encoder || !encoder->firstFrame) return 0;
    if (mode != GIFENC_PALETTE_LOCAL && mode != GIFENC_PALETTE_GLOBAL) return 0;
    if (mode == GIFENC_PALETTE_LOCAL) freeSharedPaletteState(encoder);
    encoder->paletteMode = mode;
    return 1;
}

// True when GifEncoder_analyzePixels already fixed a shared palette without a slot reserved
// for transparency, which therefore cannot be added for this stream.
static int sharedPaletteLacksSlot(const GifEncoder* encoder) {
    const GlobalPalette* shared = (const GlobalPalette*)encoder->globalPalette;
    return shared && shared->reserved < 0;
}

int GifEncoder_setFrameDiff(GifEncoder* encoder, int mode, int tolerance) {
    if (!encoder || !encoder->firstFrame) return 0;
    if (mode != GIFENC_FRAMEDIFF_OFF && mode != GIFENC_FRAMEDIFF_ON) return 0;
    if (tolerance < 0 || tolerance > 255) return 0;
    // Only turning differencing on is refused, so repeating the current mode still succeeds.
    if (mode == GIFENC_FRAMEDIFF_ON && encoder->frameDiff != GIFENC_FRAMEDIFF_ON &&
        sharedPaletteLacksSlot(encoder)) return 0;
    encoder->frameDiff = mode;
    encoder->diffTolerance = tolerance;
    return 1;
}

int GifEncoder_setTransparentReserve(GifEncoder* encoder, int enable) {
    if (!encoder || !encoder->firstFrame) return 0;
    // Only turning the reservation on is refused, so repeating the current value still succeeds.
    if (enable && !encoder->transparentReserve && sharedPaletteLacksSlot(encoder)) return 0;
    encoder->transparentReserve = enable ? 1 : 0;
    return 1;
}

int GifEncoder_addPaletteSample(GifEncoder* encoder, const uint8_t* pixels, int width, int height) {
    if (!encoder || !pixels || !isValidFrameSize(width, height)) return 0;
    if (encoder->paletteMode != GIFENC_PALETTE_GLOBAL || !encoder->firstFrame) return 0;
    // A palette adopted through GifEncoder_analyzePixels is already fixed.
    if (encoder->globalPalette) return 0;

    PaletteSamples* samples = (PaletteSamples*)encoder->paletteSamples;
    const int created = samples == NULL;
    if (created) {
        samples = (PaletteSamples*)calloc(1, sizeof(PaletteSamples));
        if (!samples) return 0;
        samples->rng = kPaletteSampleSeed;
    }

    // Grow before sampling so an allocation failure leaves the reservoir unchanged.
    // count <= 2^18 and nPix <= INT_MAX / 3, so the sum cannot overflow.
    const int nPix = width * height;
    const int room = kPaletteSampleCapacity - samples->count;
    const int fill = nPix < room ? nPix : room;
    const int needed = samples->count + fill;
    if (needed > samples->capacity) {
        int grown = samples->capacity * 2;
        if (grown > kPaletteSampleCapacity) grown = kPaletteSampleCapacity;
        if (grown < needed) grown = needed;
        uint8_t* bgr = (uint8_t*)realloc(samples->bgr, (size_t)grown * 3);
        if (!bgr) {
            if (created) free(samples);
            return 0;
        }
        samples->bgr = bgr;
        samples->capacity = grown;
    }
    encoder->paletteSamples = samples;

    // Algorithm R: the reservoir stays a uniform sample of every pixel offered.
    rgbaToBgr(samples->bgr + (size_t)samples->count * 3, pixels, (size_t)fill);
    samples->count += fill;
    samples->seen += (uint64_t)fill;
    for (int i = fill; i < nPix; i++) {
        const uint64_t slot = nextRandom(&samples->rng) % (samples->seen + 1);
        if (slot < (uint64_t)kPaletteSampleCapacity) {
            const uint8_t* s = pixels + (size_t)i * 4;
            uint8_t* d = samples->bgr + (size_t)slot * 3;
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0];
        }
        samples->seen++;
    }
    return 1;
}

void GifEncoder_setSize(GifEncoder* encoder, int w, int h) {
    encoder->width = w > 0 ? w : 1;
    encoder->height = h > 0 ? h : 1;
    encoder->sizeSet = 1;
}

void GifEncoder_setPosition(GifEncoder* encoder, int x, int y) {
    encoder->x = x;
    encoder->y = y;
}

int GifEncoder_startStream(GifEncoder* encoder, FILE* stream) {
    if (!stream) return 0;
    encoder->outputStream = stream;
    encoder->started = 1;
    GifEncoder_writeString(encoder, "GIF89a");
    return 1;
}

int GifEncoder_startFile(GifEncoder* encoder, const char* filePath) {
    FILE* f = fopen(filePath, "wb");
    if (!f) return 0;
    int ok = GifEncoder_startStream(encoder, f);
    encoder->closeStream = 1;
    return ok;
}

int GifEncoder_finish(GifEncoder* encoder) {
    if (!encoder->started) {
        // Samples collected for a stream that never started are discarded as well.
        freeSharedPaletteState(encoder);
        freeDiffState(encoder);
        return 0;
    }
    int ok = 1;
    encoder->started = 0;
    GifEncoder_writeByte(encoder, 0x3b); // GIF trailer
    FILE* stream = encoder->outputStream;
    if (stream) {
        // Flush caller-owned streams so buffered write errors are reported here; streams
        // opened by startFile are flushed by fclose below.
        if (!encoder->closeStream && fflush(stream) != 0) ok = 0;
        // The stream's error indicator is sticky, so any earlier failed write is reported here.
        if (ferror(stream)) ok = 0;
        if (encoder->closeStream && fclose(stream) != 0) ok = 0;
    }
    encoder->outputStream = NULL;
    if (encoder->pixels) { free(encoder->pixels); encoder->pixels = NULL; }
    if (encoder->indexedPixels) { free(encoder->indexedPixels); encoder->indexedPixels = NULL; }
    if (encoder->colorTab) { free(encoder->colorTab); encoder->colorTab = NULL; }
    freeSharedPaletteState(encoder);
    freeDiffState(encoder);
    encoder->transIndex = 0;
    encoder->firstFrame = 1;
    encoder->closeStream = 0;
    return ok;
}

// protected/internal functions

// Nearest RGB palette entry by squared distance. When usedMask is non-NULL, only entries
// marked 1 qualify; returns 0 if none does.
static int closestPaletteIndex(const uint8_t* rgbTab, int c, const uint8_t* usedMask) {
    int r = (c >> 16) & 0xff;
    int g = (c >> 8) & 0xff;
    int b = c & 0xff;

    int minpos = 0;
    int dmin = 256*256*256;
    for (int i = 0; i < 256*3; i += 3) {
        int dr = r - rgbTab[i];
        int dg = g - rgbTab[i+1];
        int db = b - rgbTab[i+2];
        int d = dr*dr + dg*dg + db*db;
        int index = i / 3;
        if ((!usedMask || usedMask[index] == 1) && d < dmin) {
            dmin = d;
            minpos = index;
        }
    }
    return minpos;
}

// -------------------- Floyd-Steinberg dithering --------------------

// Errors are accumulated in sixteenths (the Floyd-Steinberg weight denominator) and scaled by
// the runtime dither strength (0..1) when read back: strength 1 reproduces full-strength
// diffusion (accumulated / 16), strength 0 disables it. Full strength over-amplifies noise on
// smooth content; applying the scale at read time avoids a truncation dead zone for small
// errors. The float strength is pre-multiplied into a fixed-point factor (kDitherStrengthUnit)
// once per frame so the inner loop stays integer-only.
static const int kDitherStrengthUnit = 4096;             // fixed-point unit for the strength factor
static const int kDitherScale = 16 * kDitherStrengthUnit; // sixteenths * strength-unit denominator

// Palette copy sorted by green, for an exact squared-distance nearest-colour search that
// stops once the green difference alone exceeds the best distance found.
struct DitherPalette {
    int entries[256][4]; // b, g, r, palette index
    int start[256];      // first sorted position whose green is >= the key
    int count;
};

static void buildDitherPalette(DitherPalette* pal, const uint8_t* rgbTab, int excluded) {
    pal->count = 0;
    for (int i = 0; i < 256; i++) {
        if (i == excluded) continue;
        const int g = rgbTab[i * 3 + 1];
        int j = pal->count++;
        while (j > 0 && pal->entries[j - 1][1] > g) {
            memcpy(pal->entries[j], pal->entries[j - 1], sizeof(pal->entries[j]));
            j--;
        }
        pal->entries[j][0] = rgbTab[i * 3 + 2];
        pal->entries[j][1] = g;
        pal->entries[j][2] = rgbTab[i * 3];
        pal->entries[j][3] = i;
    }
    int pos = 0;
    for (int g = 0; g < 256; g++) {
        while (pos < pal->count - 1 && pal->entries[pos][1] < g) pos++;
        pal->start[g] = pos;
    }
}

static int nearestDitherColor(const DitherPalette* pal, int b, int g, int r) {
    int best = 0;
    int bestDist = INT_MAX;
    int up = pal->start[g];
    int down = up - 1;
    while (up < pal->count || down >= 0) {
        if (up < pal->count) {
            const int* e = pal->entries[up];
            const int dg = e[1] - g;
            if (dg * dg >= bestDist) {
                up = pal->count;
            } else {
                const int db = e[0] - b, dr = e[2] - r;
                const int d = db * db + dg * dg + dr * dr;
                if (d < bestDist) { bestDist = d; best = e[3]; }
                up++;
            }
        }
        if (down >= 0) {
            const int* e = pal->entries[down];
            const int dg = e[1] - g;
            if (dg * dg >= bestDist) {
                down = -1;
            } else {
                const int db = e[0] - b, dr = e[2] - r;
                const int d = db * db + dg * dg + dr * dr;
                if (d < bestDist) { bestDist = d; best = e[3]; }
                down--;
            }
        }
    }
    return best;
}

static inline int clampByte(int v) {
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

// Rounds half away from zero without shifting negative values. strengthFixed is
// round(ditherStrength * kDitherStrengthUnit), so the result is accumulated / 16 * strength.
static inline int diffusedError(int accumulated, int strengthFixed) {
    const int v = accumulated * strengthFixed;
    return v >= 0 ? (v + kDitherScale / 2) / kDitherScale
                  : -((-v + kDitherScale / 2) / kDitherScale);
}

// -------------------- Frame regions and frame differencing --------------------

// Part of the canvas encoded by one frame, and how its pixels are mapped.
struct FrameRegion {
    int x, y, w, h;         // rectangle within the canvas
    const uint8_t* diffRef; // non-NULL: canvas-sized BGR reference; pixels within tolerance of it
                            // are written as the reserved transparent slot
    int tolerance;
    int reserved;           // set by analyzeFramePixels: reserved transparent slot, -1 if none
};

static FrameRegion fullFrameRegion(const GifEncoder* encoder) {
    FrameRegion region = { 0, 0, encoder->width, encoder->height, NULL, 0, -1 };
    return region;
}

static inline int pixelUnchanged(const uint8_t* a, const uint8_t* b, int tolerance) {
    if (tolerance == 0) return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
    return abs(a[0] - b[0]) <= tolerance && abs(a[1] - b[1]) <= tolerance &&
           abs(a[2] - b[2]) <= tolerance;
}

// Bounding rectangle of the pixels of cur that are not within tolerance of ref (both
// width x height BGR). Returns 0 when every pixel is unchanged.
static int changedRegion(const uint8_t* cur, const uint8_t* ref, int width, int height,
                         int tolerance, FrameRegion* region) {
    const size_t rowBytes = (size_t)width * 3;
    int x0 = width, x1 = -1, y0 = -1, y1 = -1;
    for (int y = 0; y < height; y++) {
        const uint8_t* a = cur + (size_t)y * rowBytes;
        const uint8_t* b = ref + (size_t)y * rowBytes;
        if (tolerance == 0 && memcmp(a, b, rowBytes) == 0) continue;
        int first = 0;
        while (first < width && pixelUnchanged(a + first * 3, b + first * 3, tolerance)) first++;
        if (first == width) continue;
        int last = width - 1;
        while (pixelUnchanged(a + last * 3, b + last * 3, tolerance)) last--;
        if (first < x0) x0 = first;
        if (last > x1) x1 = last;
        if (y0 < 0) y0 = y;
        y1 = y;
    }
    if (y0 < 0) return 0;
    region->x = x0;
    region->y = y0;
    region->w = x1 - x0 + 1;
    region->h = y1 - y0 + 1;
    return 1;
}

// Frees the palette slot that costs least to lose: the later entry of the closest pair of
// colours (NeuQuant often leaves exact duplicates). It then serves as the transparent index.
static int reserveTransparentSlot(const uint8_t* rgbTab) {
    int best = INT_MAX;
    int slot = 255;
    for (int i = 0; i < 256; i++) {
        const uint8_t* a = rgbTab + i * 3;
        for (int j = i + 1; j < 256; j++) {
            const uint8_t* b = rgbTab + j * 3;
            const int dr = a[0] - b[0], dg = a[1] - b[1], db = a[2] - b[2];
            const int d = dr * dr + dg * dg + db * db;
            if (d < best) {
                best = d;
                slot = j;
            }
        }
    }
    return slot;
}

// Maps the region of encoder->pixels (BGR) to palette indices with serpentine Floyd-Steinberg
// diffusion. colorTab must already be RGB. With a transparent colour set, transIndex is the
// reserved slot, or else is chosen first as the entry closest to that colour; no other pixel
// may map to it. Pixels equal to the transparent colour, and pixels left unchanged by frame
// differencing, map to it and neither give nor receive error. Returns 0 on allocation failure.
static int ditherFloydSteinberg(GifEncoder* encoder, const FrameRegion* region) {
    const int canvasW = encoder->width;
    const int w = region->w;
    const int h = region->h;
    const uint8_t* tab = encoder->colorTab;
    const int hasKey = encoder->transparent != -1;
    const int keyR = (encoder->transparent >> 16) & 0xff;
    const int keyG = (encoder->transparent >> 8) & 0xff;
    const int keyB = encoder->transparent & 0xff;
    const uint8_t* diffRef = region->diffRef;
    int excluded = region->reserved;
    if (hasKey) {
        if (excluded < 0) excluded = closestPaletteIndex(tab, encoder->transparent, NULL);
        encoder->transIndex = excluded;
    }

    // Pre-multiply the strength (already clamped by GifEncoder_setDitherStrength) into a
    // fixed-point factor so diffusedError stays integer-only.
    const int strengthFixed = (int)(encoder->ditherStrength * (float)kDitherStrengthUnit + 0.5f);

    DitherPalette pal;
    buildDitherPalette(&pal, tab, excluded);

    // Two error rows (current and next) with one guard pixel on each side. Each cell
    // receives at most 16 weighted errors of magnitude <= 255, so |value| <= 4080 fits int16.
    const size_t stride = (size_t)(w + 2) * 3;
    int16_t* rows = (int16_t*)calloc(stride * 2, sizeof(int16_t));
    if (!rows) return 0;
    int16_t* cur = rows;
    int16_t* next = rows + stride;

    for (int y = 0; y < h; y++) {
        const int reverse = y & 1;
        const int step = reverse ? -3 : 3;
        const size_t canvasRow = (size_t)(region->y + y) * canvasW + region->x;
        for (int i = 0; i < w; i++) {
            const int x = reverse ? w - 1 - i : i;
            const size_t p = (size_t)y * w + x;
            const size_t q = canvasRow + x;
            const uint8_t* src = encoder->pixels + q * 3;
            int16_t* err = cur + (size_t)(x + 1) * 3;

            if ((hasKey && src[0] == keyB && src[1] == keyG && src[2] == keyR) ||
                (diffRef && pixelUnchanged(src, diffRef + q * 3, region->tolerance))) {
                err[0] = err[1] = err[2] = 0;
                encoder->indexedPixels[p] = (uint8_t)excluded;
                encoder->usedEntry[excluded] = 1;
                continue;
            }

            int c[3];
            for (int ch = 0; ch < 3; ch++) {
                c[ch] = clampByte(src[ch] + diffusedError(err[ch], strengthFixed));
                err[ch] = 0;
            }
            const int index = nearestDitherColor(&pal, c[0], c[1], c[2]);
            encoder->indexedPixels[p] = (uint8_t)index;
            encoder->usedEntry[index] = 1;

            const uint8_t* rgb = tab + index * 3;
            const int quantized[3] = { rgb[2], rgb[1], rgb[0] };
            int16_t* below = next + (size_t)(x + 1) * 3;
            for (int ch = 0; ch < 3; ch++) {
                const int e = c[ch] - quantized[ch];
                err[step + ch] = (int16_t)(err[step + ch] + e * 7);
                below[-step + ch] = (int16_t)(below[-step + ch] + e * 3);
                below[ch] = (int16_t)(below[ch] + e * 5);
                below[step + ch] = (int16_t)(below[step + ch] + e);
            }
        }
        int16_t* t = cur;
        cur = next;
        next = t;
        memset(next, 0, stride * sizeof(int16_t));
    }

    free(rows);
    return 1;
}

// Nearest-colour mapping of the region without dithering. With a reserved slot, pixels equal
// to the transparent colour and pixels left unchanged by frame differencing map to it, and
// no other pixel does.
static void mapRegionNearest(GifEncoder* encoder, NeuQuant* network, const FrameRegion* region) {
    const int canvasW = encoder->width;
    const int reserved = region->reserved;
    const int keyToSlot = reserved >= 0 && encoder->transparent != -1;
    const int keyR = (encoder->transparent >> 16) & 0xff;
    const int keyG = (encoder->transparent >> 8) & 0xff;
    const int keyB = encoder->transparent & 0xff;
    const uint8_t* diffRef = region->diffRef;
    DitherPalette others; // exact search over every entry but the reserved one
    if (reserved >= 0) buildDitherPalette(&others, encoder->colorTab, reserved);

    uint8_t* out = encoder->indexedPixels;
    for (int y = 0; y < region->h; y++) {
        const size_t canvasRow = (size_t)(region->y + y) * canvasW + region->x;
        const uint8_t* src = encoder->pixels + canvasRow * 3;
        for (int x = 0; x < region->w; x++, src += 3) {
            int index;
            if ((keyToSlot && src[0] == keyB && src[1] == keyG && src[2] == keyR) ||
                (diffRef && pixelUnchanged(src, diffRef + (canvasRow + x) * 3, region->tolerance))) {
                index = reserved;
            } else {
                index = NeuQuant_map(network, src[0], src[1], src[2]);
                if (index == reserved) index = nearestDitherColor(&others, src[0], src[1], src[2]);
            }
            encoder->usedEntry[index] = 1;
            *out++ = (uint8_t)index;
        }
    }
}

// A changed region holds at least this many pixels' worth of palette training (or all of its
// pixels if fewer), so that small regions in GIFENC_PALETTE_LOCAL mode still get a converged palette.
static const int kMinRegionTrainingPixels = 16384;

// Saturation weighting: pixels at or above this saturation (BGR (max-min)/max, scaled to
// 0..256) are duplicated in the training input, up to this many extra copies.
static const int kSaturationThresholdFixed = (int)(0.35f * 256.0f + 0.5f); // ~90 of 256
static const int kMaxExtraCopies = 3;

// Builds a saturation-weighted copy of a tightly-packed BGR buffer so NeuQuant allocates more
// neurons to small vivid regions instead of merging them to grey/brown under its frequency
// bias. Each pixel is emitted once; a pixel whose saturation reaches kSaturationThresholdFixed
// is emitted up to kMaxExtraCopies extra times, scaled by boost. Changes only which colours the
// palette learns, never the nearest-colour mapping or dithering. Writes the output pixel count
// to *outPixels. Returns NULL (and leaves *outPixels untouched) when the effective boost is <= 0,
// so the caller trains on the input unchanged with no allocation. The caller frees the buffer.
//
// The boost is fraction-gated: it protects SMALL saturated areas (a green plant or pink lips in
// an otherwise neutral frame), not frames that are vivid everywhere. Pass 1 counts how large a
// fraction of the frame is saturated; the incoming boost ramps linearly from full (at/below
// kBoostFrac*Lo) down to zero (at/above kBoostFracHi). A rainbow/neon frame is saturated almost
// everywhere, so its effective boost is zero: no duplication, full palette restored. A small
// vivid patch leaves the fraction low, so the boost (and its protection) is kept.
//
// Memory is bounded: output is at most (1 + kMaxExtraCopies) * inPixels pixels and never more
// than maxPixels (pass 0 for no extra cap). Callers pass either a small canvas (the demo forces
// 225x400 ~= 90k px) or the sample reservoir capped at kPaletteSampleCapacity, so worst case
// stays small; the reservoir is never weight-expanded past kPaletteSampleCapacity.
static const float kBoostFracLo = 0.15f; // at/below this saturated fraction -> full boost
static const float kBoostFracHi = 0.45f; // at/above this saturated fraction -> zero boost
static uint8_t* buildSaturationWeightedBgr(const uint8_t* bgr, int inPixels, float boost,
                                           int maxPixels, int* outPixels) {
    if (!bgr || inPixels <= 0 || boost <= 0.0f) return NULL;

    // Pass 1: measure the saturated-pixel fraction and ramp the boost down as it rises.
    int satCount = 0;
    for (int i = 0; i < inPixels; i++) {
        const uint8_t* p = bgr + (size_t)i * 3;
        const int b = p[0], g = p[1], r = p[2];
        int maxc = b > g ? b : g; if (r > maxc) maxc = r;
        int minc = b < g ? b : g; if (r < minc) minc = r;
        const int sat = maxc == 0 ? 0 : ((maxc - minc) * 256) / maxc; // saturation scaled 0..256
        if (sat >= kSaturationThresholdFixed) satCount++;
    }
    const float frac = (float)satCount / (float)inPixels; // inPixels > 0 guaranteed above
    float t = (kBoostFracHi - frac) / (kBoostFracHi - kBoostFracLo);
    if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
    const float effectiveBoost = boost * t;
    if (effectiveBoost <= 0.0f) return NULL; // uniformly-saturated frame: train on input unchanged

    long long worst = (long long)(1 + kMaxExtraCopies) * inPixels;
    if (maxPixels > 0 && maxPixels < worst) worst = maxPixels;
    const int cap = (int)worst;

    uint8_t* out = (uint8_t*)malloc((size_t)cap * 3);
    if (!out) return NULL;

    // Pass 2: emit each pixel once plus effectiveBoost-scaled extra copies for saturated pixels.
    int n = 0;
    for (int i = 0; i < inPixels && n < cap; i++) {
        const uint8_t* p = bgr + (size_t)i * 3;
        const int b = p[0], g = p[1], r = p[2];
        int maxc = b > g ? b : g; if (r > maxc) maxc = r;
        int minc = b < g ? b : g; if (r < minc) minc = r;
        const int sat = maxc == 0 ? 0 : ((maxc - minc) * 256) / maxc; // saturation scaled 0..256

        int copies = 1;
        if (sat >= kSaturationThresholdFixed) {
            int extra = (int)lroundf(effectiveBoost * (float)sat / 256.0f);
            if (extra > kMaxExtraCopies) extra = kMaxExtraCopies;
            copies += extra;
        }
        for (int c = 0; c < copies && n < cap; c++, n++) {
            uint8_t* d = out + (size_t)n * 3;
            d[0] = (uint8_t)b;
            d[1] = (uint8_t)g;
            d[2] = (uint8_t)r;
        }
    }

    *outPixels = n;
    return out;
}

// Builds the palette and index buffer for region of encoder->pixels (width x height BGR).
// In GIFENC_PALETTE_GLOBAL mode the first frame trains the shared palette (from the
// collected samples, else from the frame) and returns it in *pending for the caller to
// adopt once the frame is safely encoded; later frames reuse it. In GIFENC_PALETTE_LOCAL mode
// a region smaller than the canvas trains the palette on its own pixels. Sets
// region->reserved. encoder->pixels is freed unless keepPixels is set. Returns 0 on allocation
// failure; buffers stay owned by the encoder and the caller frees *pending either way.
static int analyzeFramePixels(GifEncoder* encoder, GlobalPalette** pending, FrameRegion* region,
                              int keepPixels) {
    *pending = NULL;
    region->reserved = -1;
    if (!encoder->pixels) return 0;
    if (!isValidFrameSize(encoder->width, encoder->height)) return 0;

    int len = encoder->width * encoder->height * 3;
    int nPix = len / 3;
    const int regionPix = region->w * region->h;
    const int fullRegion = regionPix == nPix;
    free(encoder->indexedPixels);
    encoder->indexedPixels = (uint8_t*)malloc(regionPix);
    if (!encoder->indexedPixels) return 0;

    const int hasKey = encoder->transparent != -1;
    const int diffing = encoder->frameDiff == GIFENC_FRAMEDIFF_ON;
    const int global = encoder->paletteMode == GIFENC_PALETTE_GLOBAL;
    GlobalPalette* shared = global ? (GlobalPalette*)encoder->globalPalette : NULL;
    NeuQuant nq = NeuQuant();
    NeuQuant* network = &nq;
    free(encoder->colorTab);
    encoder->colorTab = NULL;

    if (shared) {
        encoder->colorTab = (uint8_t*)malloc(256 * 3);
        if (!encoder->colorTab) return 0;
        memcpy(encoder->colorTab, shared->rgb, 256 * 3);
        memset(encoder->usedEntry, 0, sizeof(encoder->usedEntry));
        network = &shared->network;
        region->reserved = shared->reserved;
    } else {
        const PaletteSamples* samples = global ? (const PaletteSamples*)encoder->paletteSamples : NULL;
        uint8_t* regionPixels = NULL; // copy of a region narrower than the canvas
        uint8_t* weightedBgr = NULL;  // saturation-weighted training input; read until NeuQuant_process returns
        if (samples && samples->count > 0) {
            // The reservoir is capped, so with the quality setting alone a large frame would
            // train on fewer pixels from samples than from itself. Lower the sampling factor
            // (down to 1) so that at least as many pixels as the frame alone would give are
            // used, or every sample when fewer are held.
            // Over-represent vivid colours in the shared palette's training input. The factor is
            // derived from the ACTUAL trained pixel count (the weighted count), so the net still
            // sees a sane fraction. The weighted buffer is capped at the reservoir capacity so it
            // never expands past kPaletteSampleCapacity.
            int trainPix = samples->count;
            uint8_t* trainBgr = samples->bgr;
            int weightedPix = 0;
            weightedBgr = buildSaturationWeightedBgr(samples->bgr, samples->count,
                                                     encoder->saturationBoost,
                                                     kPaletteSampleCapacity, &weightedPix);
            if (weightedBgr) { trainBgr = weightedBgr; trainPix = weightedPix; }
            int factor = encoder->sample;
            const long long scaled = (long long)encoder->sample * trainPix / nPix;
            if (scaled < factor) factor = scaled < 1 ? 1 : (int)scaled;
            NeuQuant_init(&nq, trainBgr, trainPix * 3, factor);
        } else if (fullRegion) {
            // Over-represent vivid colours in the per-frame palette's training input. The sampling
            // factor is preserved: the weighted buffer is larger, so the net trains on
            // proportionally more pixels, which is the intended effect.
            int weightedPix = 0;
            weightedBgr = buildSaturationWeightedBgr(encoder->pixels, nPix,
                                                     encoder->saturationBoost, 0, &weightedPix);
            if (weightedBgr) {
                NeuQuant_init(&nq, weightedBgr, weightedPix * 3, encoder->sample);
            } else {
                NeuQuant_init(&nq, encoder->pixels, len, encoder->sample);
            }
        } else {
            uint8_t* input;
            if (region->w == encoder->width) {
                input = encoder->pixels + (size_t)region->y * region->w * 3; // contiguous rows
            } else {
                regionPixels = (uint8_t*)malloc((size_t)regionPix * 3);
                if (!regionPixels) return 0;
                const size_t rowBytes = (size_t)region->w * 3;
                for (int y = 0; y < region->h; y++) {
                    memcpy(regionPixels + (size_t)y * rowBytes,
                           encoder->pixels + ((size_t)(region->y + y) * encoder->width + region->x) * 3,
                           rowBytes);
                }
                input = regionPixels;
            }
            const int wanted = regionPix < kMinRegionTrainingPixels ? regionPix : kMinRegionTrainingPixels;
            int factor = encoder->sample;
            if (regionPix / factor < wanted) factor = regionPix / wanted;
            if (factor < 1) factor = 1;
            NeuQuant_init(&nq, input, regionPix * 3, factor);
        }

        encoder->colorTab = NeuQuant_process(&nq); // RGB palette
        free(regionPixels);
        free(weightedBgr);
        nq.thepicture = NULL; // training input is not retained
        if (!encoder->colorTab) return 0;

        // convert BGR to RGB
        for (int i = 0; i < 256*3; i += 3) {
            uint8_t temp = encoder->colorTab[i];
            encoder->colorTab[i] = encoder->colorTab[i + 2];
            encoder->colorTab[i + 2] = temp;
            encoder->usedEntry[i / 3] = 0;
        }

        // A shared palette is fixed for the stream, so its slot is reserved at training.
        const int reserve = (hasKey && encoder->transparentReserve) || (diffing && (global || region->diffRef));
        if (reserve) {
            region->reserved = reserveTransparentSlot(encoder->colorTab);
            if (hasKey) {
                // Decoders that ignore transparency show the transparent colour itself.
                uint8_t* slot = encoder->colorTab + region->reserved * 3;
                slot[0] = (uint8_t)((encoder->transparent >> 16) & 0xff);
                slot[1] = (uint8_t)((encoder->transparent >> 8) & 0xff);
                slot[2] = (uint8_t)(encoder->transparent & 0xff);
            }
        }

        if (global) {
            *pending = (GlobalPalette*)malloc(sizeof(GlobalPalette));
            if (!*pending) return 0;
            (*pending)->network = nq;
            memcpy((*pending)->rgb, encoder->colorTab, 256 * 3);
            (*pending)->reserved = region->reserved;
        }
    }

    // Unchanged pixels need the reserved slot; without one the whole region is drawn opaque,
    // which still shows the frame correctly over the previous one.
    if (region->reserved < 0) region->diffRef = NULL;

    // map pixels to palette
    const int dithered = encoder->dither == GIFENC_DITHER_FLOYD_STEINBERG;
    if (dithered) {
        if (!ditherFloydSteinberg(encoder, region)) return 0;
    } else {
        mapRegionNearest(encoder, network, region);
    }

    encoder->colorDepth = 8;
    encoder->palSize = 7;

    if (hasKey && !dithered) {
        encoder->transIndex = region->reserved >= 0 ? region->reserved
                                                    : GifEncoder_findClosest(encoder, encoder->transparent);
    }

    if (!keepPixels) {
        free(encoder->pixels);
        encoder->pixels = NULL;
    }
    return 1;
}

void GifEncoder_analyzePixels(GifEncoder* encoder) {
    if (!encoder || !encoder->pixels) return;
    GlobalPalette* pending = NULL;
    FrameRegion region = fullFrameRegion(encoder);
    if (analyzeFramePixels(encoder, &pending, &region, 0) && pending) {
        adoptGlobalPalette(encoder, pending);
    } else {
        free(pending);
    }
}

int GifEncoder_findClosest(GifEncoder* encoder, int c) {
    if (!encoder->colorTab) return -1;
    return closestPaletteIndex(encoder->colorTab, c, encoder->usedEntry);
}

void GifEncoder_writeShort(GifEncoder* encoder, int value) {
    GifEncoder_writeByte(encoder, value & 0xff);
    GifEncoder_writeByte(encoder, (value >> 8) & 0xff);
}

void GifEncoder_writeString(GifEncoder* encoder, const char* s) {
    while (*s) {
        GifEncoder_writeByte(encoder, *s++);
    }
}

void GifEncoder_writeByte(GifEncoder* encoder, int value) {
    if (!encoder->outputStream) return;
    uint8_t byte = value & 0xff;
    fwrite(&byte, 1, 1, encoder->outputStream);
}

// -------------------- Writing Methods --------------------

// Logical Screen Descriptor
void GifEncoder_writeLSD(GifEncoder* encoder) {
    GifEncoder_writeShort(encoder, encoder->width);
    GifEncoder_writeShort(encoder, encoder->height);
    GifEncoder_writeByte(encoder,
        0x80 | // GCT flag = 1
        0x70 | // color resolution = 7
        0x00 | // sort flag = 0
        encoder->palSize
    );
    GifEncoder_writeByte(encoder, 0); // background color index
    GifEncoder_writeByte(encoder, 0); // pixel aspect ratio
}

// Netscape Extension (repeat)
void GifEncoder_writeNetscapeExt(GifEncoder* encoder) {
    GifEncoder_writeByte(encoder, 0x21); // extension introducer
    GifEncoder_writeByte(encoder, 0xFF); // app extension label
    GifEncoder_writeByte(encoder, 11);   // block size
    GifEncoder_writeString(encoder, "NETSCAPE2.0");
    GifEncoder_writeByte(encoder, 3);    // sub-block size
    GifEncoder_writeByte(encoder, 1);    // loop sub-block id
    GifEncoder_writeShort(encoder, encoder->repeatCount);
    GifEncoder_writeByte(encoder, 0);    // block terminator
}

// Color Palette
void GifEncoder_writePalette(GifEncoder* encoder) {
    if (!encoder->colorTab) return;

    for (int i = 0; i < 256 * 3; i++) {
        GifEncoder_writeByte(encoder, encoder->colorTab[i]);
    }
}

static void writeGraphicControl(GifEncoder* encoder, int transparent, int disposal, int transIndex) {
    GifEncoder_writeByte(encoder, 0x21); // extension introducer
    GifEncoder_writeByte(encoder, 0xF9); // GCE label
    GifEncoder_writeByte(encoder, 4);    // block size
    GifEncoder_writeByte(encoder, ((disposal & 7) << 2) | (transparent ? 1 : 0));
    GifEncoder_writeShort(encoder, encoder->delay);
    GifEncoder_writeByte(encoder, transIndex);
    GifEncoder_writeByte(encoder, 0); // block terminator
}

// Graphic Control Extension
void GifEncoder_writeGraphicCtrlExt(GifEncoder* encoder) {
    int transp = (encoder->transparent == -1) ? 0 : 1;
    int disp = (encoder->transparent == -1) ? 0 : 2; // 2 = clear if transparency
    if (encoder->dispose >= 0) disp = encoder->dispose & 7;
    writeGraphicControl(encoder, transp, disp, encoder->transIndex);
}

static void writeImageDescriptor(GifEncoder* encoder, int x, int y, int w, int h, int localTable) {
    GifEncoder_writeByte(encoder, 0x2C); // image separator
    GifEncoder_writeShort(encoder, x);
    GifEncoder_writeShort(encoder, y);
    GifEncoder_writeShort(encoder, w);
    GifEncoder_writeShort(encoder, h);

    if (!localTable) {
        GifEncoder_writeByte(encoder, 0); // no LCT, use GCT
    } else {
        GifEncoder_writeByte(encoder,
            0x80 | // LCT flag
            0x00 | // interlace
            0x00 | // sorted
            encoder->palSize
        );
    }
}

// Frames after the first carry a local colour table unless the palette is shared.
static int frameHasLocalTable(const GifEncoder* encoder) {
    return !encoder->firstFrame && encoder->paletteMode != GIFENC_PALETTE_GLOBAL;
}

// Image Descriptor
void GifEncoder_writeImageDesc(GifEncoder* encoder) {
    writeImageDescriptor(encoder, encoder->x, encoder->y, encoder->width, encoder->height,
                         frameHasLocalTable(encoder));
}

// LZW-compresses a w x h index buffer. Returns a malloc'd buffer of GIF image data sub-blocks
// (caller frees), or NULL on allocation failure.
static uint8_t* encodeIndices(const uint8_t* indices, int w, int h, int colorDepth, size_t* encodedSize) {
    *encodedSize = 0;
    if (!indices) return NULL;

    LZWEncoder* lzw = LZWEncoder_init(w, h, indices, colorDepth);
    if (!lzw) return NULL;

    uint8_t* encodedData = LZW_encode(lzw, encodedSize);
    LZWEncoder_free(lzw);
    if (encodedData && *encodedSize == 0) {
        free(encodedData);
        encodedData = NULL;
    }
    return encodedData;
}

// LZW-compresses indexedPixels (the whole canvas).
static uint8_t* encodeFramePixels(GifEncoder* encoder, size_t* encodedSize) {
    return encodeIndices(encoder->indexedPixels, encoder->width, encoder->height, encoder->colorDepth,
                         encodedSize);
}

static int writeEncodedPixels(GifEncoder* encoder, const uint8_t* data, size_t size) {
    return fwrite(data, 1, size, encoder->outputStream) == size && !ferror(encoder->outputStream);
}

// Write pixel data using LZW encoder
// Returns 0 if encoding fails or the data cannot be written.
static int writeFramePixels(GifEncoder* encoder) {
    if (!encoder->outputStream) return 0;
    size_t encodedSize = 0;
    uint8_t* encodedData = encodeFramePixels(encoder, &encodedSize);
    if (!encodedData) return 0;
    int ok = writeEncodedPixels(encoder, encodedData, encodedSize);
    free(encodedData);
    return ok;
}

void GifEncoder_writePixels(GifEncoder* encoder) {
    if (!encoder) return;
    writeFramePixels(encoder);
}

// -------------------- Add Frame --------------------

// Writes a frame that changes nothing: one transparent pixel, drawn over the previous frame,
// so that the frame's delay is kept. Returns 0 if it cannot be encoded or written.
static int writeUnchangedFrame(GifEncoder* encoder) {
    const uint8_t index = 0;
    size_t encodedSize = 0;
    uint8_t* encodedData = encodeIndices(&index, 1, 1, 8, &encodedSize);
    if (!encodedData) return 0;
    writeGraphicControl(encoder, 1, 1, index);
    writeImageDescriptor(encoder, encoder->x, encoder->y, 1, 1, 0);
    int ok = writeEncodedPixels(encoder, encodedData, encodedSize);
    free(encodedData);
    return ok;
}

// Records the source of every pixel the frame drew: all of the region, or, when unchanged
// pixels were left transparent, those not mapped to the reserved slot.
static void commitDiffState(DiffState* diff, const uint8_t* pixels, const uint8_t* indices,
                            const FrameRegion* region) {
    const size_t rowBytes = (size_t)region->w * 3;
    for (int y = 0; y < region->h; y++) {
        const size_t canvasRow = (size_t)(region->y + y) * diff->width + region->x;
        const uint8_t* src = pixels + canvasRow * 3;
        uint8_t* dst = diff->ref + canvasRow * 3;
        if (!region->diffRef) {
            memcpy(dst, src, rowBytes);
            continue;
        }
        const uint8_t* row = indices + (size_t)y * region->w;
        for (int x = 0; x < region->w; x++) {
            if (row[x] != region->reserved) memcpy(dst + x * 3, src + x * 3, 3);
        }
    }
    diff->valid = 1;
}

int GifEncoder_addFrame(GifEncoder* encoder, uint8_t* pixel, int width, int height) {
    if (!encoder || !pixel || !encoder->started) return 0;
    // A failed earlier write leaves the stream corrupt; keep reporting failure.
    if (!encoder->outputStream || ferror(encoder->outputStream)) return 0;
    if (!isValidFrameSize(width, height)) return 0;

    if (!encoder->sizeSet) GifEncoder_setSize(encoder, width, height);
    if (!isValidFrameSize(encoder->width, encoder->height)) return 0;

    releaseFrameBuffers(encoder);
    if (!copyFramePixels(encoder, pixel, width, height)) {
        releaseFrameBuffers(encoder);
        return 0;
    }

    // Frames with a transparent colour are written in full: a pixel turning transparent
    // could not be shown by drawing over the previous frame.
    DiffState* diff = NULL;
    int createdDiff = 0;
    if (encoder->frameDiff == GIFENC_FRAMEDIFF_ON) {
        diff = acquireDiffState(encoder, &createdDiff);
        if (!diff) {
            releaseFrameBuffers(encoder);
            return 0;
        }
    }
    const int diffing = diff && encoder->transparent == -1;

    FrameRegion region = fullFrameRegion(encoder);
    if (diffing && diff->valid) {
        if (!changedRegion(encoder->pixels, diff->ref, encoder->width, encoder->height,
                           encoder->diffTolerance, &region)) {
            const int ok = writeUnchangedFrame(encoder);
            releaseFrameBuffers(encoder);
            return ok;
        }
        region.diffRef = diff->ref;
        region.tolerance = encoder->diffTolerance;
    }

    GlobalPalette* pending = NULL;
    size_t encodedSize = 0;
    uint8_t* encodedData = NULL;
    // Compress before writing any bytes so an allocation failure leaves the stream unchanged.
    if (analyzeFramePixels(encoder, &pending, &region, diffing)) {
        encodedData = encodeIndices(encoder->indexedPixels, region.w, region.h, encoder->colorDepth,
                                    &encodedSize);
    }
    if (!encodedData) {
        free(pending);
        if (createdDiff) freeDiffState(encoder);
        releaseFrameBuffers(encoder);
        return 0;
    }
    if (pending) adoptGlobalPalette(encoder, pending);
    if (diffing) {
        commitDiffState(diff, encoder->pixels, encoder->indexedPixels, &region);
    } else if (diff) {
        diff->valid = 0; // the next frame is written in full
    }

    // Write frame
    if (encoder->firstFrame) {
        GifEncoder_writeLSD(encoder);
        GifEncoder_writePalette(encoder);
        if (encoder->repeatCount >= 0) GifEncoder_writeNetscapeExt(encoder);
    }

    const int localTable = frameHasLocalTable(encoder);
    if (diffing) {
        // Drawn over the previous frame, which stays in place (disposal 1).
        const int transparent = region.diffRef != NULL;
        writeGraphicControl(encoder, transparent, 1, transparent ? region.reserved : 0);
        writeImageDescriptor(encoder, encoder->x + region.x, encoder->y + region.y, region.w, region.h,
                             localTable);
    } else {
        GifEncoder_writeGraphicCtrlExt(encoder);
        GifEncoder_writeImageDesc(encoder);
    }

    if (localTable) GifEncoder_writePalette(encoder);

    int ok = writeEncodedPixels(encoder, encodedData, encodedSize);
    free(encodedData);

    encoder->firstFrame = 0;
    releaseFrameBuffers(encoder);
    return ok;
}
