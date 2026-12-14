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

// -------------------- Shared palette state --------------------

// Upper bound on the pixels kept for training a shared palette (768 KiB of BGR). At the
// default quality NeuQuant learns from about a tenth of them, as for one 512x512 frame.
static const int kPaletteSampleCapacity = 1 << 18;
static const uint64_t kPaletteSampleSeed = 0x9E3779B97F4A7C15ULL;

// Uniform reservoir of BGR pixels drawn from every GifEncoder_addPaletteSample call.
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

// Copies the caller's width x height frame into an encoder-owned buffer sized to the
// encoder's dimensions, so later stages never read past the caller's frame. Frames of a
// different size are cropped or padded with black, as in the original Java encoder.
static int copyFramePixels(GifEncoder* encoder, const uint8_t* pixel, int width, int height) {
    const int dstW = encoder->width;
    const int dstH = encoder->height;
    const size_t dstBytes = (size_t)dstW * (size_t)dstH * 3;

    if (width == dstW && height == dstH) {
        encoder->pixels = (uint8_t*)malloc(dstBytes);
        if (!encoder->pixels) return 0;
        memcpy(encoder->pixels, pixel, dstBytes);
        return 1;
    }

    encoder->pixels = (uint8_t*)calloc(dstBytes, 1);
    if (!encoder->pixels) return 0;
    const size_t rowBytes = (size_t)(width < dstW ? width : dstW) * 3;
    const int rows = height < dstH ? height : dstH;
    for (int y = 0; y < rows; y++) {
        memcpy(encoder->pixels + (size_t)y * dstW * 3, pixel + (size_t)y * width * 3, rowBytes);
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
    return encoder;
}

void GifEncoder_destroy(GifEncoder* encoder) {
    if (encoder) {
        if (encoder->pixels) free(encoder->pixels);
        if (encoder->indexedPixels) free(encoder->indexedPixels);
        if (encoder->colorTab) free(encoder->colorTab);
        freeSharedPaletteState(encoder);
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

int GifEncoder_setPaletteMode(GifEncoder* encoder, int mode) {
    if (!encoder || !encoder->firstFrame) return 0;
    if (mode != GIFENC_PALETTE_LOCAL && mode != GIFENC_PALETTE_GLOBAL) return 0;
    if (mode == GIFENC_PALETTE_LOCAL) freeSharedPaletteState(encoder);
    encoder->paletteMode = mode;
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
    memcpy(samples->bgr + (size_t)samples->count * 3, pixels, (size_t)fill * 3);
    samples->count += fill;
    samples->seen += (uint64_t)fill;
    for (int i = fill; i < nPix; i++) {
        const uint64_t slot = nextRandom(&samples->rng) % (samples->seen + 1);
        if (slot < (uint64_t)kPaletteSampleCapacity) {
            memcpy(samples->bgr + (size_t)slot * 3, pixels + (size_t)i * 3, 3);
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

// Errors are accumulated in sixteenths (the Floyd-Steinberg weight denominator) and scaled
// by kDitherStrength / 16 when read back. Full strength over-amplifies noise on smooth
// content; applying the scale at read time avoids a truncation dead zone for small errors.
static const int kDitherStrength = 15;
static const int kDitherScale = 16 * 16;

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

// Rounds half away from zero without shifting negative values.
static inline int diffusedError(int accumulated) {
    const int v = accumulated * kDitherStrength;
    return v >= 0 ? (v + kDitherScale / 2) / kDitherScale
                  : -((-v + kDitherScale / 2) / kDitherScale);
}

// Maps encoder->pixels (BGR) to palette indices with serpentine Floyd-Steinberg diffusion.
// colorTab must already be RGB. With a transparent colour set, transIndex is chosen first;
// pixels equal to that colour map to it and neither give nor receive error, and no other
// pixel may map to it. Returns 0 on allocation failure.
static int ditherFloydSteinberg(GifEncoder* encoder) {
    const int w = encoder->width;
    const int h = encoder->height;
    const uint8_t* tab = encoder->colorTab;
    const int hasKey = encoder->transparent != -1;
    const int keyR = (encoder->transparent >> 16) & 0xff;
    const int keyG = (encoder->transparent >> 8) & 0xff;
    const int keyB = encoder->transparent & 0xff;
    int excluded = -1;
    if (hasKey) {
        excluded = closestPaletteIndex(tab, encoder->transparent, NULL);
        encoder->transIndex = excluded;
    }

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
        for (int i = 0; i < w; i++) {
            const int x = reverse ? w - 1 - i : i;
            const size_t p = (size_t)y * w + x;
            const uint8_t* src = encoder->pixels + p * 3;
            int16_t* err = cur + (size_t)(x + 1) * 3;

            if (hasKey && src[0] == keyB && src[1] == keyG && src[2] == keyR) {
                err[0] = err[1] = err[2] = 0;
                encoder->indexedPixels[p] = (uint8_t)excluded;
                encoder->usedEntry[excluded] = 1;
                continue;
            }

            int c[3];
            for (int ch = 0; ch < 3; ch++) {
                c[ch] = clampByte(src[ch] + diffusedError(err[ch]));
                err[ch] = 0;
            }
            const int index = nearestDitherColor(&pal, c[0], c[1], c[2]);
            encoder->indexedPixels[p] = (uint8_t)index;
            encoder->usedEntry[index] = 1;

            const uint8_t* q = tab + index * 3; // RGB
            const int quantized[3] = { q[2], q[1], q[0] };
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

// Builds the palette and index buffer from encoder->pixels (width x height BGR).
// In GIFENC_PALETTE_GLOBAL mode the first frame trains the shared palette (from the
// collected samples, else from the frame) and returns it in *pending for the caller to
// adopt once the frame is safely encoded; later frames reuse it. Returns 0 on allocation
// failure; buffers stay owned by the encoder and the caller frees *pending either way.
static int analyzeFramePixels(GifEncoder* encoder, GlobalPalette** pending) {
    *pending = NULL;
    if (!encoder->pixels) return 0;
    if (!isValidFrameSize(encoder->width, encoder->height)) return 0;

    int len = encoder->width * encoder->height * 3;
    int nPix = len / 3;
    free(encoder->indexedPixels);
    encoder->indexedPixels = (uint8_t*)malloc(nPix);
    if (!encoder->indexedPixels) return 0;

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
    } else {
        const PaletteSamples* samples = global ? (const PaletteSamples*)encoder->paletteSamples : NULL;
        if (samples && samples->count > 0) {
            // The reservoir is capped, so with the quality setting alone a large frame would
            // train on fewer pixels from samples than from itself. Lower the sampling factor
            // (down to 1) so that at least as many pixels as the frame alone would give are
            // used, or every sample when fewer are held.
            int factor = encoder->sample;
            const long long scaled = (long long)encoder->sample * samples->count / nPix;
            if (scaled < factor) factor = scaled < 1 ? 1 : (int)scaled;
            NeuQuant_init(&nq, samples->bgr, samples->count * 3, factor);
        } else {
            NeuQuant_init(&nq, encoder->pixels, len, encoder->sample);
        }

        encoder->colorTab = NeuQuant_process(&nq); // RGB palette
        if (!encoder->colorTab) return 0;

        // convert BGR to RGB
        for (int i = 0; i < 256*3; i += 3) {
            uint8_t temp = encoder->colorTab[i];
            encoder->colorTab[i] = encoder->colorTab[i + 2];
            encoder->colorTab[i + 2] = temp;
            encoder->usedEntry[i / 3] = 0;
        }

        if (global) {
            *pending = (GlobalPalette*)malloc(sizeof(GlobalPalette));
            if (!*pending) return 0;
            (*pending)->network = nq;
            (*pending)->network.thepicture = NULL; // training input is not retained
            memcpy((*pending)->rgb, encoder->colorTab, 256 * 3);
        }
    }

    // map pixels to palette
    const int dithered = encoder->dither == GIFENC_DITHER_FLOYD_STEINBERG;
    if (dithered) {
        if (!ditherFloydSteinberg(encoder)) return 0;
    } else {
        int k = 0;
        for (int i = 0; i < nPix; i++) {
            int index = NeuQuant_map(network, encoder->pixels[k], encoder->pixels[k+1], encoder->pixels[k+2]);
            k += 3;
            encoder->usedEntry[index] = 1;
            encoder->indexedPixels[i] = (uint8_t)index;
        }
    }

    encoder->colorDepth = 8;
    encoder->palSize = 7;

    if (encoder->transparent != -1 && !dithered) {
        encoder->transIndex = GifEncoder_findClosest(encoder, encoder->transparent);
    }

    free(encoder->pixels);
    encoder->pixels = NULL;
    return 1;
}

void GifEncoder_analyzePixels(GifEncoder* encoder) {
    if (!encoder || !encoder->pixels) return;
    GlobalPalette* pending = NULL;
    if (analyzeFramePixels(encoder, &pending) && pending) {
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

// Graphic Control Extension
void GifEncoder_writeGraphicCtrlExt(GifEncoder* encoder) {
    GifEncoder_writeByte(encoder, 0x21); // extension introducer
    GifEncoder_writeByte(encoder, 0xF9); // GCE label
    GifEncoder_writeByte(encoder, 4);    // block size

    int transp = (encoder->transparent == -1) ? 0 : 1;
    int disp = (encoder->transparent == -1) ? 0 : 2; // 2 = clear if transparency
    if (encoder->dispose >= 0) disp = encoder->dispose & 7;
    disp <<= 2;

    int packed = 0 | disp | transp;
    GifEncoder_writeByte(encoder, packed);
    GifEncoder_writeShort(encoder, encoder->delay);
    GifEncoder_writeByte(encoder, encoder->transIndex);
    GifEncoder_writeByte(encoder, 0); // block terminator
}

// Image Descriptor
void GifEncoder_writeImageDesc(GifEncoder* encoder) {
    GifEncoder_writeByte(encoder, 0x2C); // image separator
    GifEncoder_writeShort(encoder, encoder->x);
    GifEncoder_writeShort(encoder, encoder->y);
    GifEncoder_writeShort(encoder, encoder->width);
    GifEncoder_writeShort(encoder, encoder->height);

    if (encoder->firstFrame || encoder->paletteMode == GIFENC_PALETTE_GLOBAL) {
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

// LZW-compresses indexedPixels. Returns a malloc'd buffer of GIF image data sub-blocks
// (caller frees), or NULL on allocation failure.
static uint8_t* encodeFramePixels(GifEncoder* encoder, size_t* encodedSize) {
    *encodedSize = 0;
    if (!encoder->indexedPixels) return NULL;

    LZWEncoder* lzw = LZWEncoder_init(encoder->width, encoder->height, encoder->indexedPixels, encoder->colorDepth);
    if (!lzw) return NULL;

    uint8_t* encodedData = LZW_encode(lzw, encodedSize);
    LZWEncoder_free(lzw);
    if (encodedData && *encodedSize == 0) {
        free(encodedData);
        encodedData = NULL;
    }
    return encodedData;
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

int GifEncoder_addFrame(GifEncoder* encoder, uint8_t* pixel, int width, int height) {
    if (!encoder || !pixel || !encoder->started) return 0;
    // A failed earlier write leaves the stream corrupt; keep reporting failure.
    if (!encoder->outputStream || ferror(encoder->outputStream)) return 0;
    if (!isValidFrameSize(width, height)) return 0;

    if (!encoder->sizeSet) GifEncoder_setSize(encoder, width, height);
    if (!isValidFrameSize(encoder->width, encoder->height)) return 0;

    releaseFrameBuffers(encoder);
    GlobalPalette* pending = NULL;
    if (!copyFramePixels(encoder, pixel, width, height) || !analyzeFramePixels(encoder, &pending)) {
        free(pending);
        releaseFrameBuffers(encoder);
        return 0;
    }

    // Compress before writing any bytes so an allocation failure leaves the stream unchanged.
    size_t encodedSize = 0;
    uint8_t* encodedData = encodeFramePixels(encoder, &encodedSize);
    if (!encodedData) {
        free(pending);
        releaseFrameBuffers(encoder);
        return 0;
    }
    if (pending) adoptGlobalPalette(encoder, pending);

    // Write frame
    if (encoder->firstFrame) {
        GifEncoder_writeLSD(encoder);
        GifEncoder_writePalette(encoder);
        if (encoder->repeatCount >= 0) GifEncoder_writeNetscapeExt(encoder);
    }

    GifEncoder_writeGraphicCtrlExt(encoder);
    GifEncoder_writeImageDesc(encoder);

    if (!encoder->firstFrame && encoder->paletteMode != GIFENC_PALETTE_GLOBAL) GifEncoder_writePalette(encoder);

    int ok = writeEncodedPixels(encoder, encodedData, encodedSize);
    free(encodedData);

    encoder->firstFrame = 0;
    releaseFrameBuffers(encoder);
    return ok;
}