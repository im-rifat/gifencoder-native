//
//  GifEncoder.cpp
//
//  Created by Rifat Rahman on 18/10/25.
//

#include "GifEncoder.hpp"
#include "lzwencoder.hpp"
#include "NeuQuant.hpp"

static double currentTimeMillis() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

GifEncoder* GifEncoder_create() {
    GifEncoder* encoder = (GifEncoder*)malloc(sizeof(GifEncoder));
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
    return encoder;
}

void GifEncoder_destroy(GifEncoder* encoder) {
    if (encoder) {
        if (encoder->pixels) free(encoder->pixels);
        if (encoder->indexedPixels) free(encoder->indexedPixels);
        if (encoder->colorTab) free(encoder->colorTab);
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
    if (!encoder->started) return 0;
    int ok = 1;
    encoder->started = 0;
    GifEncoder_writeByte(encoder, 0x3b); // GIF trailer
    if (encoder->closeStream && encoder->outputStream) fclose(encoder->outputStream);
    encoder->outputStream = NULL;
    if (encoder->pixels) { free(encoder->pixels); encoder->pixels = NULL; }
    if (encoder->indexedPixels) { free(encoder->indexedPixels); encoder->indexedPixels = NULL; }
    if (encoder->colorTab) { free(encoder->colorTab); encoder->colorTab = NULL; }
    encoder->transIndex = 0;
    encoder->firstFrame = 1;
    encoder->closeStream = 0;
    return ok;
}

// protected/internal functions

void GifEncoder_analyzePixels(GifEncoder* encoder) {
    if (!encoder->pixels) return;

    int len = encoder->width * encoder->height * 3;
    int nPix = len / 3;
    encoder->indexedPixels = (uint8_t*)malloc(nPix);

//    double start = currentTimeMillis();
    NeuQuant nq = NeuQuant();
    NeuQuant_init(&nq, encoder->pixels, len, encoder->sample);
    
    encoder->colorTab = NeuQuant_process(&nq); // RGB palette
//    NeuQuant_destroy(nq);

    // convert BGR to RGB
    for (int i = 0; i < 256*3; i += 3) {
        uint8_t temp = encoder->colorTab[i];
        encoder->colorTab[i] = encoder->colorTab[i + 2];
        encoder->colorTab[i + 2] = temp;
        encoder->usedEntry[i / 3] = 0;
    }

    // map pixels to palette
    int k = 0;
    for (int i = 0; i < nPix; i++) {
        int index = NeuQuant_map(&nq, encoder->pixels[k], encoder->pixels[k+1], encoder->pixels[k+2]);
        k += 3;
        encoder->usedEntry[index] = 1;
        encoder->indexedPixels[i] = (uint8_t)index;
    }

    encoder->colorDepth = 8;
    encoder->palSize = 7;

    if (encoder->transparent != -1) {
        encoder->transIndex = GifEncoder_findClosest(encoder, encoder->transparent);
    }

    free(encoder->pixels);
    encoder->pixels = NULL;
}

int GifEncoder_findClosest(GifEncoder* encoder, int c) {
    if (!encoder->colorTab) return -1;

    int r = (c >> 16) & 0xff;
    int g = (c >> 8) & 0xff;
    int b = c & 0xff;

    int minpos = 0;
    int dmin = 256*256*256;
    for (int i = 0; i < 256*3; i += 3) {
        int dr = r - encoder->colorTab[i];
        int dg = g - encoder->colorTab[i+1];
        int db = b - encoder->colorTab[i+2];
        int d = dr*dr + dg*dg + db*db;
        int index = i / 3;
        if (encoder->usedEntry[index] == 1 && d < dmin) {
            dmin = d;
            minpos = index;
        }
    }
    return minpos;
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

    if (encoder->firstFrame) {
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

// Write pixel data using LZW encoder
void GifEncoder_writePixels(GifEncoder* encoder) {
    if (!encoder->indexedPixels) return;

    LZWEncoder* lzw = LZWEncoder_init(encoder->width, encoder->height, encoder->indexedPixels, encoder->colorDepth);
    uint8_t* encodedData = NULL;
    size_t encodedSize = 0;
    encodedData = LZW_encode(lzw, &encodedSize);
//    LZW_encode(lzw, &encodedData, &encodedSize);

    if (encodedData && encodedSize > 0) {
        fwrite(encodedData, 1, encodedSize, encoder->outputStream);
        free(encodedData);
        encodedData = NULL;
    }

    LZWEncoder_free(lzw);
}

// -------------------- Add Frame --------------------

int GifEncoder_addFrame(GifEncoder* encoder, uint8_t* pixel, int width, int height) {
    if (!encoder) return 0;

    if (!encoder->sizeSet) GifEncoder_setSize(encoder, width, height);

//    if (encoder->pixels) {
//        free(encoder->pixels);
//        encoder->pixels = NULL;
//    }
    encoder->pixels = (uint8_t*)malloc(width * height * 3);
    if (!encoder->pixels) return 0;
    memcpy(encoder->pixels, pixel, width * height * 3);

    // Analyze pixels -> create palette + indexedPixels
    GifEncoder_analyzePixels(encoder);

    // Write frame
    if (encoder->firstFrame) {
        GifEncoder_writeLSD(encoder);
        GifEncoder_writePalette(encoder);
        if (encoder->repeatCount >= 0) GifEncoder_writeNetscapeExt(encoder);
    }

    GifEncoder_writeGraphicCtrlExt(encoder);
    GifEncoder_writeImageDesc(encoder);

    if (!encoder->firstFrame) GifEncoder_writePalette(encoder);

    GifEncoder_writePixels(encoder);

    encoder->firstFrame = 0;
    
    if (encoder->pixels) {
        free(encoder->pixels);
        encoder->pixels = NULL;
    }
    
    if (encoder->indexedPixels) {
        free(encoder->indexedPixels);
        encoder->indexedPixels = NULL;
    }
    
    if (encoder->colorTab) {
        free(encoder->colorTab);
        encoder->colorTab = NULL;
    }

    return 1;
}