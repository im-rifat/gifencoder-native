cmake_minimum_required(VERSION 3.15)
project(GifEncoder VERSION 1.0.0 LANGUAGES CXX C)
# Use C++11 standard
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Define source and header locations
set(HEADERS
    include/GifEncoder.hpp
    include/lzwencoder.hpp
    include/NeuQuant.hpp
)
set(SOURCES
    src/GifEncoder.cpp
    src/lzwencoder.cpp
    src/NeuQuant.cpp
)
# ---------------------------------------------------------
# Library target
# ---------------------------------------------------------
add_library(gifencoder SHARED ${SOURCES} ${HEADERS})
# Specify public include directories
target_include_directories(gifencoder PUBLIC 
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
# Also support static compilation
add_library(gifencoder_static STATIC ${SOURCES} ${HEADERS})
target_include_directories(gifencoder_static PUBLIC 
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
set_target_properties(gifencoder_static PROPERTIES OUTPUT_NAME gifencoder)
# ---------------------------------------------------------
# Demo/Example Executable
# ---------------------------------------------------------
add_executable(gifencoder_demo examples/main.cpp)
target_link_libraries(gifencoder_demo PRIVATE gifencoder_static)
# ---------------------------------------------------------
# Installation rules
# ---------------------------------------------------------
install(TARGETS gifencoder gifencoder_static
    EXPORT GifEncoderTargets
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
    RUNTIME DESTINATION bin
)
install(FILES ${HEADERS} DESTINATION include)