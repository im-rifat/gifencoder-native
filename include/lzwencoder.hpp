//
//  lzwencoder.hpp
//
//  Created by Rifat Rahman on 18/10/25.
//

#ifndef LZWENCODER_H
#define LZWENCODER_H

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LZWEncoder_BITS 12
#define LZWEncoder_HSIZE 5003

/* NOTE: can't define EOF (conflicts with stdio). Use LZWEncoder_EOF instead. */
#define LZWEncoder_EOF -1

typedef struct LZWEncoder {
    /* constants */
    int _EOF;
    int BITS;
    int HSIZE;

    /* image data */
    int imgW;
    int imgH;
    uint8_t *pixAry;
    int initCodeSize;
    int remaining;
    int curPixel;

    /* LZW compression variables */
    int n_bits;
    int maxbits;
    int maxcode;
    int maxmaxcode;

    int *htab;
    int *codetab;
    int hsize;
    int free_ent;

    /* block compression parameters */
    int clear_flg;

    int g_init_bits;
    int ClearCode;
    int EOFCode;

    /* output variables */
    int cur_accum;
    int cur_bits;

    int masks_len;
    int *masks;

    /* Packet accumulation variables */
    int a_count;
    uint8_t accum[256];

    /* internal dynamic output buffer */
    uint8_t *outs_buf;
    size_t outs_len;
    size_t outs_cap;
} LZWEncoder;

/* Create and initialize an encoder. The pixels array will be copied internally. */
LZWEncoder *LZWEncoder_init(int width, int height, const uint8_t *pixels, int color_depth);

/* Free encoder and internal buffers */
void LZWEncoder_free(LZWEncoder *encoder);

/*
 Encode the image and return a malloc'd buffer containing the GIF LZW data (pixel data blocks).
 The returned buffer must be freed by the caller.
 outLen will be set to the length of the returned buffer.
 Returns NULL (with outLen set to 0) if memory cannot be allocated.
*/
uint8_t *LZW_encode(LZWEncoder *encoder, size_t *outLen);

/* other internal functions are available but intended for internal use */
void char_out(LZWEncoder *encoder, uint8_t c);
void flush_char(LZWEncoder *encoder);
void cl_hash(LZWEncoder *encoder, int hsize);
void cl_block(LZWEncoder *encoder);
int nextPixel(LZWEncoder *encoder);
void output(LZWEncoder *encoder, int code);
int MAXCODE(int n_bits);

#ifdef __cplusplus
}
#endif

#endif


