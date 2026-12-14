# Native GIF Encoder

A lightweight, high-performance native C/C++ library for encoding animated GIFs. The library utilizes **NeuQuant** (Kohonen Neural-Net color quantization) to generate optimal 256-color palettes per frame and **LZW (Lempel-Ziv-Welch) compression** to output space-efficient GIF streams.

> [!NOTE]
> This project is a C++ port of the Java library [android-gif-encoder](https://github.com/nbadal/android-gif-encoder). It was converted from Java to C++ using an AI agent, along with custom memory management and performance optimizations.

> [!TIP]
> Want to use this library in web browsers? Check out the [WebAssembly (Wasm) Integration Guide](README_WASM.md) and the client-side example in the [html_examples/](html_examples/) directory.

---

## 🚀 Features

* **High-Quality Quantization**: Employs Kohonen Neural Network clustering ([NeuQuant](include/NeuQuant.hpp)) to reduce RGBA input (alpha ignored) to a high-fidelity 256-color palette.
* **Variable Frame Rate**: Configure independent delays per frame or set a global frame rate.
* **Animation Control**: Supports infinite looping or custom iteration counts via the Netscape 2.0 extension.
* **Transparency & Disposal**: Configurable transparent color, transparent index mapping, and custom frame disposal methods.
* **Frame Differencing**: Optionally encodes only the changed rectangle of each frame, leaving unchanged pixels transparent, which makes screen recordings and mostly static animations much smaller.
* **File & Stream Output**: Stream GIF bytes directly to a file on disk or write to an in-memory/custom standard `FILE*` stream.
* **C-Compatible API**: Designed with a clean, standard C API interface for easy integration with C++ or bindings in other languages (Node.js, WebAssembly, Swift, Python).

---

## 📐 Project Architecture & Pipeline

The pipeline outlines how a raw RGBA image frame is processed and outputted to the GIF file (the alpha channel is ignored):

```mermaid
graph TD
    A[Start GIF File / Stream] --> B[Configure Properties: Delay, Repeat, Size]
    B --> C[Add Frame: Raw RGBA Buffer]
    C --> D[NeuQuant Color Quantization]
    D --> E[Generate 256-Color Palette]
    E --> F[Map Pixels to Color Palette Indexes]
    F --> G[LZW Compression of Indexed Pixels]
    G --> H[Write Frame Blocks to Output File / Stream]
    H --> I{More Frames?}
    I -- Yes --> C
    I -- No --> J[Write GIF Trailer 0x3b]
    J --> K[Close Stream & Clean Up Memory]
```

### 🧩 Key Components

#### 1. API Wrapper: [`GifEncoder`](include/GifEncoder.hpp)
* **Implementation**: [GifEncoder.cpp](src/GifEncoder.cpp)
* **Role**: Orchestrates the encoding workflow. It manages file streams, builds necessary logical screen descriptors, appends graphic control extensions, coordinates quantization and compression, and serializes raw bytes.
* **API highlights**:
  * `GifEncoder_create()` / `GifEncoder_destroy()`: Manage the lifecycle of the encoder.
  * `GifEncoder_startFile()` / `GifEncoder_startStream()`: Set the destination and write the standard `GIF89a` header.
  * `GifEncoder_addFrame()`: Submits a raw RGBA frame buffer (4 bytes per pixel, `R,G,B,A` order, so `width * height * 4` bytes) to the encoding pipeline; the alpha channel is ignored. Returns `0` if the encoder has not been started, the size is invalid (non-positive, above 65535, or the internal `width * height * 3` byte count exceeds `INT_MAX`), memory cannot be allocated, or writing to the output stream fails. Size and allocation failures write nothing for that frame, so later frames can still be added; after a write failure the stream is unusable and later `addFrame()`/`finish()` calls return `0`. Frames whose size differs from `GifEncoder_setSize()` are cropped or padded with black.
  * `GifEncoder_setDither()`: Selects how pixels are mapped to the palette. `GIFENC_DITHER_NONE` (default) uses the nearest colour; `GIFENC_DITHER_FLOYD_STEINBERG` diffuses quantization error to reduce banding on gradients and photos, at the cost of larger files (often 1.1-5x) and more frame-to-frame noise in animations.
  * `GifEncoder_setPaletteMode()`: `GIFENC_PALETTE_LOCAL` (default) trains a palette for every frame and writes it as a local colour table after the first frame. `GIFENC_PALETTE_GLOBAL` trains one palette, writes it once as the global colour table and maps every frame to it. Unchanged pixels then keep their colour between frames (no palette flicker without dithering), files lose the 768-byte table per frame, and later frames skip palette training. Without samples, the palette is trained on the first frame only, so later frames with different colours (for example after a scene cut or a fade) can lose a lot of quality; add samples to avoid this. Returns `0` for an unknown mode or once a frame of the current stream has been written. Like the other settings, the mode persists across `GifEncoder_finish()`.
  * `GifEncoder_addPaletteSample()`: In `GIFENC_PALETTE_GLOBAL` mode, adds an RGBA image (any valid size; alpha ignored) to a bounded, deterministic sample of at most 262,144 pixels (768 KiB) that trains the shared palette at the first `GifEncoder_addFrame()`. Pass the animation's frames (or a representative subset) before adding them. Training lowers the `GifEncoder_setQuality()` sampling factor, down to 1, so that where enough samples are held it uses at least as many pixels as the first frame alone would; it never uses more than the samples held (at most 262,144). This one-off training step grows with the number of samples and the frame size. A few small samples can therefore give a worse palette than none, so sample representative frames covering at least about one frame's worth of pixels. Samples spread the palette over every sampled colour: this usually helps a lot when colours change over the animation, but it is not guaranteed to improve every frame. Returns `0` without changing anything in other modes, after the first frame, or on invalid arguments or allocation failure. `GifEncoder_finish()` discards the samples and the shared palette.
  * `GifEncoder_setFrameDiff()`: `GIFENC_FRAMEDIFF_OFF` (default) writes every frame over the whole canvas. `GIFENC_FRAMEDIFF_ON` writes each frame after the first as the bounding rectangle of the pixels that changed, drawn over the previous frame (disposal 1, so `GifEncoder_setDispose()` is ignored), with unchanged pixels inside the rectangle left transparent; a frame with no change becomes a 1x1 transparent frame that keeps its delay. A pixel counts as unchanged while every channel is within `tolerance` (0..255) of the source pixel that produced its displayed colour, so the error never exceeds the tolerance. Use `0` for synthetic or screen content and about `8` for camera or video input, whose noise otherwise makes every frame change everywhere. Transparent pixels use a reserved palette slot: in `GIFENC_PALETTE_GLOBAL` mode the shared palette reserves it when trained, and with a tolerance of `0` and no dithering the result looks exactly like full frames with that palette; in `GIFENC_PALETTE_LOCAL` mode only the palettes of changed rectangles reserve it (not the first frame, nor frames written in full because a transparent colour is set), and each changed rectangle trains its own palette. Dithering applies inside the rectangle only, and unchanged pixels neither give nor receive error, so static areas do not flicker. Frames added while a transparent colour is set are written in full, as without differencing, and the next frame is written in full again. The encoder keeps a copy of the displayed source pixels (`width * height * 3` bytes) until `GifEncoder_finish()`. Returns `0` for an unknown mode, a tolerance outside 0..255, once a frame of the current stream has been written, or when switching it on (from off) after `GifEncoder_analyzePixels()` already fixed a shared palette without the slot; repeating the current mode succeeds. The setting persists across `GifEncoder_finish()`.
  * `GifEncoder_setTransparentReserve()`: When enabled, one palette slot is reserved (freed by merging the two closest palette colours) for the transparent colour set with `GifEncoder_setTransparent()`, and only pixels exactly equal to that colour become transparent. By default, without dithering, other pixels whose nearest palette entry was picked for transparency also become transparent. Changes output only while a transparent colour is set. In `GIFENC_PALETTE_GLOBAL` mode the slot is chosen with the shared palette, so set the colour before the first frame; with frame differencing on, the shared palette always reserves the slot and a transparent colour uses it even without this setting. In `GIFENC_PALETTE_LOCAL` mode, frames written in full because a transparent colour is set reserve the slot only when this setting is on. Returns `0` once a frame of the current stream has been written, or when switching it on (from off) after `GifEncoder_analyzePixels()` already fixed a shared palette without the slot (repeating the current value succeeds); the setting persists across `GifEncoder_finish()`.
  * `GifEncoder_finish()`: Flushes remaining packets, appends the GIF trailer (`0x3b`), and safely closes files. Caller-supplied streams (`GifEncoder_startStream()`) are flushed but left open; files opened by `GifEncoder_startFile()` are closed. Returns `0` if any write to the stream failed, including buffered writes that fail during this flush or close.

#### 2. Color Quantizer: [`NeuQuant`](include/NeuQuant.hpp)
* **Implementation**: [NeuQuant.cpp](src/NeuQuant.cpp)
* **Role**: GIF images are limited to a maximum of 256 colors. NeuQuant processes 24-bit color buffers (internally BGR, after the RGBA input is reordered and its alpha dropped) to generate a representative 8-bit color palette.
* **Mechanism**: It initializes a Kohonen Neural Network of 256 neurons, samples the pixels of the image frame, and trains the network to adapt to the color frequencies. Finally, it builds a lookup table (net index) to map each pixel to the closest matching color index.

#### 3. Compressor: [`LZWEncoder`](include/lzwencoder.hpp)
* **Implementation**: [lzwencoder.cpp](src/lzwencoder.cpp)
* **Role**: Compresses the indexed 8-bit image data using the LZW (Lempel-Ziv-Welch) algorithm.
* **Mechanism**: Runs a dictionary-based LZW algorithm to identify recurring sequences of color indexes. The resulting codes are packed into variable-width bitstreams (starting from `code_size + 1` up to 12 bits) and formatted into standard GIF sub-blocks (maximum 255 bytes each).

---

## 🛠️ Getting Started

### Prerequisites

* A C++11 compatible compiler (GCC, Clang, MSVC)
* [CMake](https://cmake.org/) (version 3.15 or newer)

### Build Instructions

1. Configure the build directory:
   ```bash
   cmake -B build -S .
   ```

2. Build the targets (compiles shared library, static library, and demo binary):
   ```bash
   cmake --build build
   ```

3. Run the tests (enable `-Wall -Wextra` with `-DGIFENCODER_ENABLE_WARNINGS=ON`; skip tests with `-DGIFENCODER_BUILD_TESTS=OFF`):
   ```bash
   ctest --test-dir build --output-on-failure
   ```

4. Run the demo application:
   ```bash
   ./build/gifencoder_demo
   ```
   This generates a `demo.gif` file consisting of 100 random, smooth color transition frames in the current directory.

---

## 💻 Usage Example

Here is a basic C++ example showing how to initialize the encoder, set properties, add RGBA frames, and finalize the GIF file:

```cpp
#include <iostream>
#include <vector>
#include "GifEncoder.hpp"

int main() {
    const int width = 320;
    const int height = 240;
    const std::string filename = "output.gif";

    // 1. Create the encoder
    GifEncoder* encoder = GifEncoder_create();
    if (!encoder) {
        std::cerr << "Failed to create GifEncoder" << std::endl;
        return 1;
    }

    // 2. Configure properties
    GifEncoder_setSize(encoder, width, height);
    GifEncoder_setDelay(encoder, 100); // 100ms frame delay
    GifEncoder_setRepeat(encoder, 0);   // Infinite loop
    GifEncoder_setDither(encoder, GIFENC_DITHER_FLOYD_STEINBERG); // Optional: smoother gradients
    // Optional: one shared palette for all frames. Call GifEncoder_addPaletteSample() with
    // the frames before adding them so the palette covers every scene.
    // GifEncoder_setPaletteMode(encoder, GIFENC_PALETTE_GLOBAL);
    // Optional: encode only what changes between frames (tolerance 0 for screen content).
    // GifEncoder_setFrameDiff(encoder, GIFENC_FRAMEDIFF_ON, 0);

    // 3. Start file writing
    if (!GifEncoder_startFile(encoder, filename.c_str())) {
        std::cerr << "Failed to start writing to file: " << filename << std::endl;
        GifEncoder_destroy(encoder);
        return 1;
    }

    // 4. Generate and add frames (RGBA format, 4 bytes per pixel; alpha is ignored)
    std::vector<uint8_t> frameData(width * height * 4, 0);
    for (int frame = 0; frame < 10; ++frame) {
        // Populate frameData with your raw RGBA pixels...
        // e.g., set the Red channel (index + 0) to frame count details
        
        GifEncoder_addFrame(encoder, frameData.data(), width, height);
    }

    // 5. Finalize output and release resources
    if (GifEncoder_finish(encoder)) {
        std::cout << "Successfully generated " << filename << std::endl;
    } else {
        std::cerr << "Failed to finalize GIF" << std::endl;
    }
    
    GifEncoder_destroy(encoder);
    return 0;
}
```
