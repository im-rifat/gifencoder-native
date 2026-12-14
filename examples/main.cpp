#include <iostream>
#include <vector>
#include <random>
#include "GifEncoder.hpp"

int main() {
    const int width = 400;
    const int height = 400;

    const std::string filename = "demo.gif";
    
    // Create the encoder
    GifEncoder* encoder = GifEncoder_create();
    if (!encoder) {
        std::cerr << "Failed to create GifEncoder" << std::endl;
        return 1;
    }

    // Configure GIF properties
    GifEncoder_setSize(encoder, width, height);
    GifEncoder_setDelay(encoder, 100); // 100ms delay between frames
    GifEncoder_setRepeat(encoder, 0);   // 0 = Infinite loop
    
    // Start writing to file
    std::cout << "Starting GIF generation: " << filename << std::endl;
    if (!GifEncoder_startFile(encoder, filename.c_str())) {
        std::cerr << "Failed to open output file: " << filename << std::endl;
        GifEncoder_destroy(encoder);
        return 1;
    }

    // 1. Obtain a random seed from the hardware
    std::random_device rd; 
    
    // 2. Initialize the standard Mersenne Twister engine with the seed
    std::mt19937 gen(rd()); 
    
    // 3. Define the inclusive range [0, 255]
    std::uniform_int_distribution<int> distrib(0, 255); 

    std::vector<uint8_t> frameData(width * height * 4);
    const int numFrames = 100;

    for (int frame = 0; frame < numFrames; ++frame) {
        // Pick a random colour for this frame. Input is RGBA (4 bytes per pixel); the
        // alpha channel is ignored by the encoder.
        uint8_t r = distrib(gen);
        uint8_t g = distrib(gen);
        uint8_t b = distrib(gen);

        for (size_t i = 0; i < frameData.size(); i += 4) {
            frameData[i]     = r; // Red
            frameData[i + 1] = g; // Green
            frameData[i + 2] = b; // Blue
            frameData[i + 3] = 255; // Alpha (ignored)
        }

        // Add the dynamically generated frame to the encoder
        GifEncoder_addFrame(encoder, frameData.data(), width, height);
    }

    // Finalize file and clean up memory
    if (GifEncoder_finish(encoder)) {
        std::cout << "Successfully generated " << filename << std::endl;
    } else {
        std::cerr << "Failed to finalize GIF" << std::endl;
    }
    GifEncoder_destroy(encoder);
    return 0;
}