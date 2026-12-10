cmake_minimum_required(VERSION 3.22.1)
project(vmonitor LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Oboe comes from the com.google.oboe:oboe Maven AAR via Prefab (see app/build.gradle.kts).
find_package(oboe REQUIRED CONFIG)

add_library(vmonitor SHARED engine.cpp playout.cpp jni_bridge.cpp)
target_include_directories(vmonitor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
                                            ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../common)
# The audio path is optimised even in debug builds so debug APKs measure realistically.
target_compile_options(vmonitor PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(vmonitor PRIVATE oboe::oboe log android)
