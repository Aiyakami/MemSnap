# CMake for libvizcore.so
cmake_minimum_required(VERSION 3.18)

project(vizcore LANGUAGES CXX)

add_library(vizcore SHARED engine.cpp)

# zlib for inflate (APK entry decompression); log for diagnostics
find_library(ZLIB z)
find_library(LOG-lib log)

target_compile_features(vizcore PRIVATE cxx_std_17)
# Only JNI_OnLoad stays exported; everything else is hidden.
target_compile_options(vizcore PRIVATE
    -fvisibility=hidden
    -fvisibility-inlines-hidden
    -ffunction-sections
    -fdata-sections)
target_link_options(vizcore PRIVATE
    -Wl,--gc-sections
    -Wl,--exclude-libs,ALL)

target_link_libraries(vizcore ${ZLIB} ${LOG-lib})
