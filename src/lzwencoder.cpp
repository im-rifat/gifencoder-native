#include "lzwencoder.hpp"
#include <string.h>
#include <stdio.h>
#include <limits.h>

/* An allocation failure is recorded without changing the public struct: the output
   buffer is released and outs_cap is set to this marker while outs_buf is NULL. Later
   appends are dropped and LZW_encode returns NULL. */
static const size_t OUTS_FAILED = (size_t)-1;

static int outs_failed(const LZWEncoder *encoder) {
    return encoder->outs_buf == NULL && encoder->outs_cap == OUTS_FAILED;
}

/* Helper: grow the internal outs buffer. Returns 0 if the buffer is unavailable. */
static int outs_ensure_capacity(LZWEncoder *encoder, size_t extra) {
    if (outs_failed(encoder)) return 0;
    if (encoder->outs_len + extra <= encoder->outs_cap) return 1;
    size_t newcap = encoder->outs_cap ? encoder->outs_cap * 2 : 1024;
    while (encoder->outs_len + extra > newcap) newcap *= 2;
    uint8_t *n = (uint8_t*)realloc(encoder->outs_buf, newcap);
    if (!n) {
        free(encoder->outs_buf);
        encoder->outs_buf = NULL;
        encoder->outs_len = 0;
        encoder->outs_cap = OUTS_FAILED;
        return 0;
    }
    encoder->outs_buf = n;
    encoder->outs_cap = newcap;
    return 1;
}

/* Append single byte to outs */
static void outs_append_byte(LZWEncoder *encoder, uint8_t b) {
    if (!outs_ensure_capacity(encoder, 1)) return;
    encoder->outs_buf[encoder->outs_len++] = b;
}

/* Append multiple bytes to outs */
static void outs_append_bytes(LZWEncoder *encoder, const uint8_t *buf, size_t len) {
    if (!outs_ensure_capacity(encoder, len)) return;
    memcpy(encoder->outs_buf + encoder->outs_len, buf, len);
    encoder->outs_len += len;
}

/* MAXCODE macro as function */
int MAXCODE(int n_bits) {
    return (1 << n_bits) - 1;
}

/* Forward declarations for functions used in compress */
void cl_hash(LZWEncoder *encoder, int hsize);
void cl_block(LZWEncoder *encoder);
void output(LZWEncoder *encoder, int code);

/* Implementation of functions (names kept as requested) */

/* Add a character to the end of the current packet, and if it is 254
   characters, flush the packet to outs (which writes it as a sub-block). */
void char_out(LZWEncoder *encoder, uint8_t c) {
    encoder->accum[encoder->a_count++] = c;
    if (encoder->a_count >= 254) {
        flush_char(encoder);
    }
}

/* Flush the packet to outs, and reset the accumulator */
void flush_char(LZWEncoder *encoder) {
    if (encoder->a_count > 0) {
        /* write length byte followed by data */
        outs_append_byte(encoder, (uint8_t)encoder->a_count);
        outs_append_bytes(encoder, encoder->accum, (size_t)encoder->a_count);
        encoder->a_count = 0;
    }
}

/* Clear out the hash table */
void cl_hash(LZWEncoder *encoder, int hsize) {
    for (int i = 0; i < hsize; ++i) {
        encoder->htab[i] = -1;
    }
}

/* Clear block: reset tables and write ClearCode */
void cl_block(LZWEncoder *encoder) {
    cl_hash(encoder, encoder->hsize);
    encoder->free_ent = encoder->ClearCode + 2;
    encoder->clear_flg = 1;
    output(encoder, encoder->ClearCode);
}

/* Return the next pixel from the image */
int nextPixel(LZWEncoder *encoder) {
    if (encoder->remaining == 0) {
        return LZWEncoder_EOF;
    }
    encoder->remaining -= 1;
    uint8_t pix = encoder->pixAry[encoder->curPixel++];
    return (int)pix;
}

/* Output a code to the bit-stream */
void output(LZWEncoder *encoder, int code) {
    /* mask off cur_accum to current bits */
    if (encoder->cur_bits < encoder->masks_len) {
        encoder->cur_accum &= encoder->masks[encoder->cur_bits];
    } else {
        /* if cur_bits out of mask range, mask is all ones (safe) */
    }

    if (encoder->cur_bits > 0) {
        encoder->cur_accum |= (code << encoder->cur_bits);
    } else {
        encoder->cur_accum = code;
    }

    encoder->cur_bits += encoder->n_bits;

    while (encoder->cur_bits >= 8) {
        char_out(encoder, (uint8_t)(encoder->cur_accum & 0xff));
        encoder->cur_accum >>= 8;
        encoder->cur_bits -= 8;
    }

    /* If the next entry is going to be too big for the code size,
       then increase it, if possible. */
    if (encoder->free_ent > encoder->maxcode || encoder->clear_flg) {
        if (encoder->clear_flg) {
            encoder->n_bits = encoder->g_init_bits;
            encoder->maxcode = MAXCODE(encoder->n_bits);
            encoder->clear_flg = 0;
        } else {
            encoder->n_bits += 1;
            if (encoder->n_bits == encoder->maxbits) {
                encoder->maxcode = encoder->maxmaxcode;
            } else {
                encoder->maxcode = MAXCODE(encoder->n_bits);
            }
        }
    }

    if (code == encoder->EOFCode) {
        /* At EOF, write rest of buffer */
        while (encoder->cur_bits > 0) {
            char_out(encoder, (uint8_t)(encoder->cur_accum & 0xff));
            encoder->cur_accum >>= 8;
            encoder->cur_bits -= 8;
        }
        flush_char(encoder);
    }
}

/* The core compress routine (converted from Swift) */
static void compress(LZWEncoder *encoder, int init_bits) {
    int fcode;
    int i;
    int c;
    int ent;
    int disp;
    int hsize_reg;
    int hshift;

    encoder->g_init_bits = init_bits;

    encoder->clear_flg = 0;
    encoder->n_bits = encoder->g_init_bits;
    encoder->maxcode = MAXCODE(encoder->n_bits);

    encoder->ClearCode = 1 << (init_bits - 1);
    encoder->EOFCode = encoder->ClearCode + 1;
    encoder->free_ent = encoder->ClearCode + 2;

    encoder->a_count = 0; /* clear packet */

    ent = nextPixel(encoder);

    hshift = 0;
    fcode = encoder->hsize;
    while (fcode < 65536) {
        hshift += 1;
        fcode *= 2;
    }
    hshift = 8 - hshift; /* set hash code range bound */

    hsize_reg = encoder->hsize;
    cl_hash(encoder, hsize_reg);

    output(encoder, encoder->ClearCode);

    while (1) {
        c = nextPixel(encoder);
        if (c == LZWEncoder_EOF) break;

        fcode = (c << encoder->maxbits) + ent;
        i = (c << hshift) ^ ent; /* xor hashing */

        if (encoder->htab[i] == fcode) {
            ent = encoder->codetab[i];
            continue;
        } else if (encoder->htab[i] >= 0) {
            disp = hsize_reg - i;
            if (i == 0) disp = 1;
            while (1) {
                i -= disp;
                if (i < 0) i += hsize_reg;
                if (encoder->htab[i] == fcode) {
                    ent = encoder->codetab[i];
                    goto continue_outer;
                }
                if (encoder->htab[i] < 0) break;
            }
        }

        output(encoder, ent);
        ent = c;
        if (encoder->free_ent < encoder->maxmaxcode) {
            encoder->codetab[i] = encoder->free_ent;
            encoder->free_ent += 1;
            encoder->htab[i] = fcode;
        } else {
            cl_block(encoder);
        }

    continue_outer:
        ; /* continue outer loop */
    }

    /* Put out the final code. */
    output(encoder, ent);
    output(encoder, encoder->EOFCode);
}

/* Public encode function: returns malloc'd buffer and sets outLen */
uint8_t *LZW_encode(LZWEncoder *encoder, size_t *outLen) {
    /* Reset output buffer (and any earlier allocation failure) */
    encoder->outs_len = 0;
    if (outs_failed(encoder)) encoder->outs_cap = 0;
    if (outLen) *outLen = 0;

    /* Write initial code size byte */
    outs_append_byte(encoder, (uint8_t)encoder->initCodeSize);

    /* Reset navigation variables */
    encoder->remaining = encoder->imgW * encoder->imgH;
    encoder->curPixel = 0;

    compress(encoder, encoder->initCodeSize + 1);

    /* write block terminator (zero-length block) */
    outs_append_byte(encoder, 0);

    if (outs_failed(encoder) || encoder->outs_len == 0) return NULL;

    /* return buffer (caller must free) */
    uint8_t *ret = (uint8_t*)malloc(encoder->outs_len);
    if (!ret) return NULL;
    memcpy(ret, encoder->outs_buf, encoder->outs_len);
    if (outLen) *outLen = encoder->outs_len;
    return ret;
}

/* Initialize an encoder instance */
LZWEncoder *LZWEncoder_init(int width, int height, const uint8_t *pixels, int color_depth) {
    LZWEncoder *e = (LZWEncoder*)malloc(sizeof(LZWEncoder));
    if (!e) return NULL;

    /* constants */
    e->_EOF = LZWEncoder_EOF;
    e->BITS = LZWEncoder_BITS;
    e->HSIZE = LZWEncoder_HSIZE;

    e->imgW = width;
    e->imgH = height;

    /* copy pixels */
    size_t pixCount = (size_t)width * (size_t)height;
    e->pixAry = (uint8_t*)malloc(pixCount);
    if (!e->pixAry && pixCount > 0) { free(e); return NULL; }
    if (pixels && pixCount > 0) memcpy(e->pixAry, pixels, pixCount);

    e->initCodeSize = color_depth < 2 ? 2 : color_depth;
    e->remaining = e->imgW * e->imgH;
    e->curPixel = 0;

    /* initialize arrays */
    e->htab = (int*)malloc(sizeof(int) * LZWEncoder_HSIZE);
    e->codetab = (int*)malloc(sizeof(int) * LZWEncoder_HSIZE);
    if (!e->htab || !e->codetab) {
        free(e->pixAry); free(e->htab); free(e->codetab); free(e);
        return NULL;
    }
    for (int i = 0; i < LZWEncoder_HSIZE; ++i) {
        e->htab[i] = -1;
        e->codetab[i] = 0;
    }

    /* output variables */
    e->g_init_bits = 0;
    e->ClearCode = 0;
    e->EOFCode = 0;

    e->a_count = 0;
    memset(e->accum, 0, sizeof(e->accum));
    e->n_bits = 1;
    e->maxbits = LZWEncoder_BITS;
    e->maxcode = 1;
    e->maxmaxcode = 1 << LZWEncoder_BITS;

    e->hsize = LZWEncoder_HSIZE;
    e->free_ent = 0;
    e->clear_flg = 0;

    e->cur_accum = 0;
    e->cur_bits = 0;

    /* masks */
    static int default_masks[] = {
        0x0000, 0x0001, 0x0003, 0x0007, 0x000F, 0x001F, 0x003F, 0x007F, 0x00FF, 0x01FF,
        0x03FF, 0x07FF, 0x0FFF, 0x1FFF, 0x3FFF, 0x7FFF, 0xFFFF
    };
    e->masks_len = sizeof(default_masks) / sizeof(default_masks[0]);
    e->masks = (int*)malloc(sizeof(int) * e->masks_len);
    if (!e->masks) {
        free(e->pixAry); free(e->htab); free(e->codetab); free(e);
        return NULL;
    }
    for (int i = 0; i < e->masks_len; ++i) e->masks[i] = default_masks[i];

    /* outs buffer */
    e->outs_buf = NULL;
    e->outs_len = 0;
    e->outs_cap = 0;

    return e;
}

/* Free encoder */
void LZWEncoder_free(LZWEncoder *encoder) {
    if (!encoder) return;
    if (encoder->pixAry) {
        free(encoder->pixAry);
        encoder->pixAry = NULL;
    }
    if (encoder->htab) {
        free(encoder->htab);
        encoder->htab = NULL;
    }
    if (encoder->codetab) {
        free(encoder->codetab);
        encoder->codetab = NULL;
    }
    if (encoder->masks) {
        free(encoder->masks);
        encoder->masks = NULL;
    }
    if (encoder->outs_buf) {
        free(encoder->outs_buf);
        encoder->outs_buf = NULL;
    }
    free(encoder);
}
