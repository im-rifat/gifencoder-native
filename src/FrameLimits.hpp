//
//  FrameLimits.hpp
//
//  Internal frame-size validation shared by the encoder and its tests (not installed).
//

#ifndef GIFENCODER_FRAME_LIMITS_HPP
#define GIFENCODER_FRAME_LIMITS_HPP

#include <limits.h>

// GIF stores dimensions as 16-bit values.
static const int kMaxGifDimension = 0xFFFF;

// Accepts dimensions that fit a GIF and whose internal BGR byte count (w * h * 3) fits in an
// int, which NeuQuant and the LZW encoder use for lengths. The RGBA input buffer is w * h * 4
// bytes, which this bound keeps below SIZE_MAX (so the byte offsets used to read it cannot
// overflow). Only int division is used, so the result does not depend on the width of size_t
// (32-bit on wasm32).
static inline int isValidFrameSize(int width, int height) {
    if (width <= 0 || height <= 0) return 0;
    if (width > kMaxGifDimension || height > kMaxGifDimension) return 0;
    return width <= INT_MAX / 3 / height;
}

#endif /* GIFENCODER_FRAME_LIMITS_HPP */
