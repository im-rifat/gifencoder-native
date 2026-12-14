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
} GifEncoder;

// Dither modes for GifEncoder_setDither.
enum {
    GIFENC_DITHER_NONE = 0,           // nearest palette colour (default)
    GIFENC_DITHER_FLOYD_STEINBERG = 1 // serpentine Floyd-Steinberg error diffusion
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
void GifEncoder_setSize(GifEncoder* encoder, int w, int h);
void GifEncoder_setPosition(GifEncoder* encoder, int x, int y);
int GifEncoder_startStream(GifEncoder* encoder, FILE* stream);
int GifEncoder_startFile(GifEncoder* encoder, const char* filePath);

// protected/internal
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


