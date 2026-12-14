# WebAssembly (Wasm) Compilation & Integration

This guide describes how to compile the native C++ GIF encoder into WebAssembly (Wasm) to run inside web browsers or Node.js client-side environments with native performance.

A complete working client-side demo is located in the [html_examples/](html_examples/) folder.

---

## 🛠️ Compilation Guide

To compile the C++ codebase to Wasm, you need the [Emscripten SDK (emsdk)](https://emscripten.org/docs/getting_started/downloads.html) installed.

### 1. Load the Emscripten Environment
Before compiling, source the Emscripten variables into your current terminal session:
```bash
source /path/to/emsdk/emsdk_env.sh
```

### 2. Compile to JS & Wasm
Run the following compiler command from the root of this project:
```bash
emcc src/GifEncoder.cpp src/NeuQuant.cpp src/lzwencoder.cpp \
  -Iinclude \
  -O3 \
  -s WASM=1 \
  -s ALLOW_MEMORY_GROWTH=1 \
  -s FORCE_FILESYSTEM=1 \
  -s EXPORTED_FUNCTIONS="['_GifEncoder_create', '_GifEncoder_destroy', '_GifEncoder_setSize', '_GifEncoder_setDelay', '_GifEncoder_setRepeat', '_GifEncoder_setDither', '_GifEncoder_setPaletteMode', '_GifEncoder_addPaletteSample', '_GifEncoder_setFrameDiff', '_GifEncoder_startFile', '_GifEncoder_addFrame', '_GifEncoder_finish', '_malloc', '_free']" \
  -s EXPORTED_RUNTIME_METHODS="['ccall', 'cwrap', 'HEAPU8', 'FS']" \
  -o html_examples/gifencoder.js
```

> [!IMPORTANT]
> The `gifencoder.wasm`/`gifencoder.js` committed in `html_examples/` were built before the input format changed from BGR to RGBA. Recompile them with the command above so the demo feeds the current `addFrame`/`addPaletteSample` the RGBA (4 bytes per pixel, alpha ignored) buffers they now expect.

### 💡 Why these flags are critical:
* **`-s FORCE_FILESYSTEM=1`**: Compiles and forces the virtual file system (`FS`). This is required because the C++ encoder writes to a `FILE*` on disk, which gets written to Emscripten's virtual memory file system (MEMFS).
* **`_malloc` & `_free`**: Exporting these memory allocator functions is required so JavaScript can allocate chunks on the WebAssembly heap.
* **`HEAPU8` & `FS`**: Exported runtime methods that allow JavaScript to write pixels into WebAssembly linear memory (`HEAPU8`) and read back the completed GIF file (`FS.readFile`).

---

## 🖥️ Running the Web Example

Once compiled, you can test the example inside the [html_examples/](html_examples/) directory:

1. **Verify build outputs**:
   Ensure `gifencoder.js` and `gifencoder.wasm` have been generated inside the `html_examples/` folder.

2. **Start a local HTTP web server**:
   Due to browser CORS policies, `.wasm` files cannot be loaded from local files (`file://`). You must start a local web server in the project directory:

   * **Using Python 3**:
     ```bash
     python3 -m http.server 8000
     ```
   * **Using Node.js**:
     ```bash
     npx serve
     ```

3. **Open the browser**:
   Go to [http://localhost:8000/html_examples/](http://localhost:8000/html_examples/) (or the port outputted by your server) to view the live encoding animation.

---

## 🧩 JavaScript Integration Details

To interact with the C++ encoder from your JavaScript web app:

### 1. Initialize the Encoder Wrapper
Create a JS class that wraps Emscripten's `cwrap` API:
```javascript
class WasmGifEncoder {
  constructor(wasmModule) {
    this.Module = wasmModule;
    this.create = this.Module.cwrap('GifEncoder_create', 'number', []);
    this.destroy = this.Module.cwrap('GifEncoder_destroy', 'void', ['number']);
    this.setSize = this.Module.cwrap('GifEncoder_setSize', 'void', ['number', 'number', 'number']);
    this.setDelay = this.Module.cwrap('GifEncoder_setDelay', 'void', ['number', 'number']);
    this.setRepeat = this.Module.cwrap('GifEncoder_setRepeat', 'void', ['number', 'number']);
    // 0 = GIFENC_DITHER_NONE (default), 1 = GIFENC_DITHER_FLOYD_STEINBERG
    this.setDither = this.Module.cwrap('GifEncoder_setDither', 'void', ['number', 'number']);
    // 0 = GIFENC_PALETTE_LOCAL (default), 1 = GIFENC_PALETTE_GLOBAL; returns 0 once a frame was added
    this.setPaletteMode = this.Module.cwrap('GifEncoder_setPaletteMode', 'number', ['number', 'number']);
    this.addPaletteSampleRaw = this.Module.cwrap('GifEncoder_addPaletteSample', 'number', ['number', 'number', 'number', 'number']);
    // (ptr, mode, tolerance): 0 = GIFENC_FRAMEDIFF_OFF (default), 1 = GIFENC_FRAMEDIFF_ON; returns 0 once a frame was added
    this.setFrameDiff = this.Module.cwrap('GifEncoder_setFrameDiff', 'number', ['number', 'number', 'number']);
    this.startFile = this.Module.cwrap('GifEncoder_startFile', 'number', ['number', 'string']);
    this.addFrameRaw = this.Module.cwrap('GifEncoder_addFrame', 'number', ['number', 'number', 'number', 'number']);
    this.finish = this.Module.cwrap('GifEncoder_finish', 'number', ['number']);
    
    this.encoderPtr = this.create();
  }
}
```

### 2. Pass Pixel Buffers safely (Heap Allocation)
Frames are RGBA (4 bytes per pixel, `R,G,B,A` order; the alpha channel is ignored), so a buffer is `width * height * 4` bytes — the exact layout of a Canvas `ImageData.data`. Since raw frame buffers are large ($200 \times 200 \times 4 = 160,000$ bytes), they will overflow Emscripten's call stack if passed as temporary arguments. They must be allocated directly on the WebAssembly **heap** using `_malloc`:

```javascript
addFrame(rgbaUint8Array, width, height) {
  const size = rgbaUint8Array.length;
  
  // 1. Allocate space on the WASM heap
  const heapBufferPtr = this.Module._malloc(size);
  
  // 2. Copy the JS array data into the WASM heap
  this.Module.HEAPU8.set(rgbaUint8Array, heapBufferPtr);
  
  // 3. Call native C++ addFrame using the heap address pointer
  const ok = this.addFrameRaw(this.encoderPtr, heapBufferPtr, width, height);
  
  // 4. Always free to prevent memory leaks!
  this.Module._free(heapBufferPtr);
  return ok === 1;
}
```

With a shared palette (`setPaletteMode(ptr, 1)`, i.e. `GIFENC_PALETTE_GLOBAL`), you can pass frames as palette samples before the first `addFrame` so that one palette covers every scene. Samples use the same heap pattern; the encoder copies what it keeps, so free the buffer right after the call:

```javascript
addPaletteSample(rgbaUint8Array, width, height) {
  const ptr = this.Module._malloc(rgbaUint8Array.length);
  this.Module.HEAPU8.set(rgbaUint8Array, ptr);
  const ok = this.addPaletteSampleRaw(this.encoderPtr, ptr, width, height);
  this.Module._free(ptr);
  return ok === 1; // false after the first addFrame, or when the mode is not GLOBAL
}
```

For screen recordings and other mostly static animations, call `setFrameDiff(ptr, 1, 0)` before the first `addFrame` so that each frame stores only the rectangle that changed (use a tolerance of about `8` for camera or video input). The encoder then keeps a copy of the displayed pixels (`width * height * 3` bytes) on the WASM heap until `finish`.

### 3. Read Output Bytes
Once encoding is finished, read the compiled bytes back from Emscripten's virtual filesystem:
```javascript
export() {
  this.finish(this.encoderPtr);
  const gifBytes = this.Module.FS.readFile(this.filename); // Reads virtual file
  this.destroy(this.encoderPtr);
  return gifBytes; // Uint8Array of the GIF file
}
```
