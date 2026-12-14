cmake_minimum_required(VERSION 3.15)
project(GifEncoder VERSION 1.0.0 LANGUAGES CXX C)
# Use C++11 standard
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
option(GIFENCODER_ENABLE_WARNINGS "Compile with -Wall -Wextra" OFF)
# Tests default ON only for top-level native builds: projects that add this one as a
# subdirectory should not inherit its tests, and the threaded test needs pthreads,
# which Emscripten builds do not enable by default.
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND NOT EMSCRIPTEN)
    set(GIFENCODER_BUILD_TESTS_DEFAULT ON)
else()
    set(GIFENCODER_BUILD_TESTS_DEFAULT OFF)
endif()
option(GIFENCODER_BUILD_TESTS "Build the gifencoder_tests executable and register it with CTest"
       ${GIFENCODER_BUILD_TESTS_DEFAULT})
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
# Tests
# ---------------------------------------------------------
if(GIFENCODER_BUILD_TESTS)
    enable_testing()
    find_package(Threads REQUIRED)
    add_executable(gifencoder_tests tests/gifencoder_tests.cpp)
    target_link_libraries(gifencoder_tests PRIVATE gifencoder_static Threads::Threads)
    add_test(NAME gifencoder_tests COMMAND gifencoder_tests)
    # A hung test fails after 300 s instead of CTest's 1500 s default. The slowest runs
    # measured (Debug ASan/UBSan or TSan builds) take about 30 s, leaving ample headroom.
    set(GIFENCODER_TEST_TIMEOUT 300)
    set_tests_properties(gifencoder_tests PROPERTIES TIMEOUT ${GIFENCODER_TEST_TIMEOUT})
    # Allocation-failure tests link a private copy of the library whose malloc/calloc/
    # realloc/free calls are redirected by a force-included header (GCC/Clang only).
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        add_library(gifencoder_failalloc STATIC ${SOURCES})
        target_include_directories(gifencoder_failalloc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_compile_options(gifencoder_failalloc PRIVATE
            "SHELL:-include \"${CMAKE_CURRENT_SOURCE_DIR}/tests/failalloc.h\"")
        add_executable(gifencoder_failalloc_tests tests/failalloc_tests.cpp)
        target_link_libraries(gifencoder_failalloc_tests PRIVATE gifencoder_failalloc)
        add_test(NAME gifencoder_failalloc_tests COMMAND gifencoder_failalloc_tests)
        set_tests_properties(gifencoder_failalloc_tests PROPERTIES TIMEOUT ${GIFENCODER_TEST_TIMEOUT})
    endif()
endif()
# ---------------------------------------------------------
# Warnings
# ---------------------------------------------------------
if(GIFENCODER_ENABLE_WARNINGS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    foreach(target gifencoder gifencoder_static gifencoder_demo)
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endforeach()
    foreach(target gifencoder_tests gifencoder_failalloc gifencoder_failalloc_tests)
        if(TARGET ${target})
            target_compile_options(${target} PRIVATE -Wall -Wextra)
        endif()
    endforeach()
endif()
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