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
    uint8_t* pixels;         // BGR byte array from frame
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

GifEncoder* GifEncoder_create();
void GifEncoder_destroy(GifEncoder* encoder);
void GifEncoder_setDelay(GifEncoder* encoder, int ms);
void GifEncoder_setDispose(GifEncoder* encoder, int code);
void GifEncoder_setRepeat(GifEncoder* encoder, int iter);
void GifEncoder_setTransparent(GifEncoder* encoder, int c);
int GifEncoder_addFrame(GifEncoder* encoder, uint8_t* pixel, int width, int height);
int GifEncoder_finish(GifEncoder* encoder);
void GifEncoder_setFrameRate(GifEncoder* encoder, float fps);
void GifEncoder_setQuality(GifEncoder* encoder, int quality);
// Selects a GIFENC_DITHER_* mode for subsequent frames; unknown modes select GIFENC_DITHER_NONE.
void GifEncoder_setDither(GifEncoder* encoder, int mode);
// Selects a GIFENC_PALETTE_* mode. Returns 0 (and changes nothing) for a NULL encoder, an
// unknown mode, or once a frame of the current stream has been written. The mode persists
// across finish(). Switching to GIFENC_PALETTE_LOCAL discards collected palette samples.
int GifEncoder_setPaletteMode(GifEncoder* encoder, int mode);
// GIFENC_PALETTE_GLOBAL only: samples a width x height BGR image into a bounded reservoir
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


