cmake_minimum_required(VERSION 3.20)
project(VMonitorWindows LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static C runtime: the .exe files run on PCs without the Visual C++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(COMMON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../common)

add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS _WINSOCK_DEPRECATED_NO_WARNINGS)
if(MSVC)
  add_compile_options(/W4 /permissive- /utf-8 /wd4100 /wd4324)
endif()

add_library(vmon_core STATIC src/latency_analyzer.cpp src/wav_io.cpp)
target_include_directories(vmon_core PUBLIC src ${COMMON_DIR})

add_executable(vmon-tx src/tx_main.cpp src/tx_engine.cpp src/wasapi_capture.cpp)
target_link_libraries(vmon-tx PRIVATE vmon_core ole32 avrt ws2_32 qwave)

add_executable(vmon-rx src/rx_main.cpp)
target_link_libraries(vmon-rx PRIVATE vmon_core ws2_32)

add_executable(vmon-latency src/latency_main.cpp)
target_link_libraries(vmon-latency PRIVATE vmon_core)

# Receiver playout simulation: compiles the Android playout code for the PC.
set(ANDROID_CPP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../android/app/src/main/cpp)
add_executable(vmon-playout-sim ../tests/playout_sim.cpp ${ANDROID_CPP_DIR}/playout.cpp)
target_include_directories(vmon-playout-sim PRIVATE ${ANDROID_CPP_DIR} ${COMMON_DIR})
