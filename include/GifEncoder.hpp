//
//  GifEncoder.hpp
//
//  Created by Rifat Rahman on 18/10/25.
//

#ifndef GifEncoder_hpp
#define GifEncoder_hpp

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int width; // image size
    int height;
    int x;
    int y;
    int transparent; // transparent color if given
    int transIndex;  // transparent index in color table
    int repeatCount; // no repeat
    int delay;       // frame delay (hundredths)
    int started;     // ready to output frames
    FILE* outputStream;
    uint8_t* pixels;         // internal BGR pixels, reordered from the caller's RGBA frame
    uint8_t* indexedPixels;  // converted frame indexed to palette
    int colorDepth;          // number of bit planes
    uint8_t* colorTab;       // RGB palette
    uint8_t usedEntry[256];  // active palette entries // 0 = false
    int palSize;             // color table size (bits-1)
    int dispose;             // disposal code (-1 = use default)
    int closeStream;         // close stream when finished
    int firstFrame;
    int sizeSet;             // if false, get size from first frame
    int sample;              // default sample interval for quantizer
    int dither;              // GIFENC_DITHER_* mode (appended to keep field offsets stable)
    int paletteMode;         // GIFENC_PALETTE_* mode (appended, as above)
    void* globalPalette;     // internal: shared palette of the current stream (GLOBAL mode)
    void* paletteSamples;    // internal: pixels sampled for the shared palette (GLOBAL mode)
    int frameDiff;           // GIFENC_FRAMEDIFF_* mode (appended, as above)
    int diffTolerance;       // per-channel tolerance for unchanged pixels (frame differencing)
    int transparentReserve;  // reserve a palette slot for the transparent colour
    void* diffState;         // internal: displayed-pixel reference of the current stream (frame differencing)
    float ditherStrength;    // Floyd-Steinberg diffusion strength 0..1 (appended to keep field offsets stable)
    float saturationBoost;   // palette saturation weighting 0..4 (appended to keep field offsets stable)
} GifEncoder;

// Dither modes for GifEncoder_setDither.
enum {
    GIFENC_DITHER_NONE = 0,           // nearest palette colour (default)
    GIFENC_DITHER_FLOYD_STEINBERG = 1 // serpentine Floyd-Steinberg error diffusion
};

// Palette modes for GifEncoder_setPaletteMode.
enum {
    GIFENC_PALETTE_LOCAL = 0, // a palette trained per frame; frames after the first carry a local table (default)
    GIFENC_PALETTE_GLOBAL = 1 // one palette for every frame, written once as the global table
};

// Frame differencing modes for GifEncoder_setFrameDiff.
enum {
    GIFENC_FRAMEDIFF_OFF = 0, // every frame covers the whole canvas (default)
    GIFENC_FRAMEDIFF_ON = 1   // frames cover only the changed rectangle; unchanged pixels are transparent
};

GifEncoder* GifEncoder_create();
void GifEncoder_destroy(GifEncoder* encoder);
void GifEncoder_setDelay(GifEncoder* encoder, int ms);
void GifEncoder_setDispose(GifEncoder* encoder, int code);
void GifEncoder_setRepeat(GifEncoder* encoder, int iter);
void GifEncoder_setTransparent(GifEncoder* encoder, int c);
// Adds a frame from a width x height RGBA buffer (4 bytes per pixel, R,G,B,A order, so
// width * height * 4 bytes). The alpha channel is ignored; transparency is controlled by
// GifEncoder_setTransparent and GifEncoder_setFrameDiff. Returns 0 on invalid arguments,
// allocation failure, or a failed write.
int GifEncoder_addFrame(GifEncoder* encoder, uint8_t* pixel, int width, int height);
int GifEncoder_finish(GifEncoder* encoder);
void GifEncoder_setFrameRate(GifEncoder* encoder, float fps);
void GifEncoder_setQuality(GifEncoder* encoder, int quality);
// Selects a GIFENC_DITHER_* mode for subsequent frames; unknown modes select GIFENC_DITHER_NONE.
void GifEncoder_setDither(GifEncoder* encoder, int mode);
// Scales Floyd-Steinberg error diffusion: strength is clamped to 0..1 (0 = no diffusion, like
// nearest-colour; 1 = full-strength Floyd-Steinberg). Default 0.7. Only applies when the dither
// mode is GIFENC_DITHER_FLOYD_STEINBERG; ignored for a NULL encoder.
void GifEncoder_setDitherStrength(GifEncoder* encoder, float strength);
// Over-represents high-saturation pixels when training the palette so small vivid regions (a
// green plant, pink lips) keep palette slots instead of being merged to grey/brown by
// NeuQuant's frequency bias. boost is clamped to 0..4 (0 = off, old behaviour; default 2.0).
// Affects only which colours the palette learns, not nearest-colour mapping or dithering;
// ignored for a NULL encoder.
void GifEncoder_setSaturationBoost(GifEncoder* encoder, float boost);
// Selects a GIFENC_PALETTE_* mode. Returns 0 (and changes nothing) for a NULL encoder, an
// unknown mode, or once a frame of the current stream has been written. The mode persists
// across finish(). Switching to GIFENC_PALETTE_LOCAL discards collected palette samples.
int GifEncoder_setPaletteMode(GifEncoder* encoder, int mode);
// GIFENC_PALETTE_GLOBAL only: samples a width x height RGBA image (4 bytes per pixel, R,G,B,A
// order; alpha ignored) into a bounded reservoir
// used to train the shared palette at the first addFrame. May be called any number of times
// before the first frame of a stream; without samples the palette is trained on the first
// frame alone. Training lowers the quality setting's sampling factor, down to 1, so that
// where enough samples are held it uses at least as many pixels as the first frame alone
// would; it never uses more than the samples held (at most 262,144). A few small samples
// can therefore give a worse palette than none: sample representative frames covering at
// least about one frame's worth of pixels.
// Samples spread the palette over every sampled colour: this usually helps when colours
// change over the animation, but costs one-off training time and is not guaranteed to
// improve every frame.
// Returns 0 (and changes nothing) for invalid arguments, another palette mode, a call after
// the first frame, or allocation failure. finish() discards the samples.
int GifEncoder_addPaletteSample(GifEncoder* encoder, const uint8_t* pixels, int width, int height);
// Frame differencing: after the first frame, each frame covers only the bounding rectangle of
// pixels that differ from what is displayed, is drawn over the previous frame (disposal 1, so
// GifEncoder_setDispose is ignored), and leaves pixels inside that rectangle transparent where
// they are unchanged. A pixel is unchanged when every channel is within `tolerance` (0..255) of
// the source pixel that produced its displayed colour, so the error never exceeds the tolerance.
// A frame with no change is written as a 1x1 transparent frame that keeps its delay.
// Transparent pixels use a reserved palette slot: a GIFENC_PALETTE_GLOBAL palette reserves it
// when trained; in GIFENC_PALETTE_LOCAL mode only the palettes of changed rectangles do, and
// those frames train their palette on the rectangle only. Frames added while a transparent
// colour is set (GifEncoder_setTransparent) are written in full, as without differencing.
// Keeps a copy of the displayed source pixels (width * height * 3 bytes) until finish().
// Returns 0 (and changes nothing) for a NULL encoder, an unknown mode, a tolerance outside
// 0..255, once a frame of the current stream has been written, or when switching it on (from
// off) after GifEncoder_analyzePixels fixed a shared palette without the slot; repeating the
// current mode succeeds. Persists across finish().
int GifEncoder_setFrameDiff(GifEncoder* encoder, int mode, int tolerance);
// Non-zero reserves one palette slot for the transparent colour: only pixels exactly equal to
// it become transparent (by default, other pixels whose nearest palette entry is the one chosen
// for transparency also do). Changes output only while a transparent colour is set; in
// GIFENC_PALETTE_GLOBAL mode the slot is chosen with the shared palette, so the colour must be
// set before the first frame; with frame differencing on, the shared palette always reserves
// it and a transparent colour uses it even without this setting. Returns 0 (and changes
// nothing) for a NULL encoder, once a frame of the current stream has been written, or when
// switching it on (from off) after GifEncoder_analyzePixels fixed a shared palette without the
// slot; repeating the current value succeeds. Persists across finish().
int GifEncoder_setTransparentReserve(GifEncoder* encoder, int enable);
void GifEncoder_setSize(GifEncoder* encoder, int w, int h);
void GifEncoder_setPosition(GifEncoder* encoder, int x, int y);
int GifEncoder_startStream(GifEncoder* encoder, FILE* stream);
int GifEncoder_startFile(GifEncoder* encoder, const char* filePath);

// protected/internal
// In GIFENC_PALETTE_GLOBAL mode the first GifEncoder_analyzePixels call of a stream fixes the
// shared palette (later GifEncoder_addPaletteSample calls return 0), and
// GifEncoder_writeImageDesc never sets the local-table flag, so callers composing frames from
// these functions must write the palette once after the LSD rather than once per frame.
void GifEncoder_analyzePixels(GifEncoder* encoder);
int GifEncoder_findClosest(GifEncoder* encoder, int c);
void GifEncoder_writeGraphicCtrlExt(GifEncoder* encoder);
void GifEncoder_writeImageDesc(GifEncoder* encoder);
void GifEncoder_writeLSD(GifEncoder* encoder);
void GifEncoder_writeNetscapeExt(GifEncoder* encoder);
void GifEncoder_writePalette(GifEncoder* encoder);
void GifEncoder_writePixels(GifEncoder* encoder);
void GifEncoder_writeShort(GifEncoder* encoder, int value);
void GifEncoder_writeString(GifEncoder* encoder, const char* s);
void GifEncoder_writeByte(GifEncoder* encoder, int value);


#ifdef __cplusplus
}
#endif

#endif /* GifEncoder_hpp */


