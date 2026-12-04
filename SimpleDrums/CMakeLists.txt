cmake_minimum_required(VERSION 3.4.1)

# Oboe plays the drums to the device when the app is not hosted
set (OBOE_DIR ../externals/oboe)
add_subdirectory (${OBOE_DIR} ./externals/oboe)
# This Oboe version builds with -Ofast -Werror; clang in NDK 27+ flags -Ofast as deprecated.
target_compile_options(oboe PRIVATE -Wno-deprecated-ofast)
include_directories (${OBOE_DIR}/include)

include_directories(src/main/jni)
# audio_module.h: its inline functions spare linking the Audioroute native library
include_directories(../audioroute/include)

add_library(simpledrums SHARED src/main/jni/simpledrums.cpp)

target_link_libraries(simpledrums log oboe)
