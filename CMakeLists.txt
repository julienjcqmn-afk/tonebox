cmake_minimum_required(VERSION 3.22)
if(NOT DEFINED TONEBOX_BUILD)
  set(TONEBOX_BUILD 0)
endif()
project(Tonebox VERSION 0.1.${TONEBOX_BUILD} LANGUAGES C CXX)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
if(MSVC)
  # Windows: M_PI comes from <cmath> only with _USE_MATH_DEFINES; no min/max macros from windows.h;
  # standard C++ rules (and/or keywords), UTF-8 sources, big object files for JUCE.
  add_compile_definitions(_USE_MATH_DEFINES NOMINMAX)
  add_compile_options(/permissive- /utf-8 /bigobj /MP)
  set(TONEBOX_WARN /W3)
else()
  set(TONEBOX_WARN -Wall -Wextra)
endif()

# WORLD vocoder (BSD), compiled as a static library
file(GLOB WORLD_SRC third_party/World/src/*.cpp)
list(FILTER WORLD_SRC EXCLUDE REGEX "synthesisrealtime|codec")
add_library(world STATIC ${WORLD_SRC})
target_include_directories(world PUBLIC third_party/World/src)

add_library(tonebox_engine STATIC engine/audio.cpp engine/analysis.cpp engine/render.cpp engine/poly.cpp)
find_package(Threads REQUIRED)
target_link_libraries(tonebox_engine PUBLIC world Threads::Threads)
target_compile_options(tonebox_engine PRIVATE ${TONEBOX_WARN})

add_executable(tonebox cli/tonebox.cpp)
target_link_libraries(tonebox tonebox_engine)

add_executable(tune_voice tools/tune_voice.cpp)
target_link_libraries(tune_voice tonebox_engine)
add_executable(quality tools/quality.cpp)
target_link_libraries(quality tonebox_engine)
add_executable(engine_tests tests/engine_tests.cpp)
target_link_libraries(engine_tests tonebox_engine)

# ---------- plugin (JUCE + ARA) ----------
option(TONEBOX_PLUGIN "Build the JUCE/ARA plugin and tools" ON)
if(TONEBOX_PLUGIN)
  add_subdirectory(third_party/JUCE EXCLUDE_FROM_ALL)
  juce_set_ara_sdk_path("${CMAKE_CURRENT_SOURCE_DIR}/third_party/ARA_SDK")
  if(APPLE)
    set(TONEBOX_FORMATS AU VST3)
  else()
    set(TONEBOX_FORMATS VST3)
  endif()
  juce_add_plugin(Tonebox
    COMPANY_NAME "Jackysheitan"
    COMPANY_WEBSITE "https://jackysheitan.tailbe95bb.ts.net/hub/tonebox/"  # ARA hosts require a non-empty information URL
    PRODUCT_NAME "Tonebox"
    PLUGIN_MANUFACTURER_CODE Jksh
    PLUGIN_CODE Tbx1
    FORMATS ${TONEBOX_FORMATS}
    IS_ARA_EFFECT TRUE
    ARA_FACTORY_ID "\"com.Jackysheitan.Tonebox.arafactory\""  # stable across versions, so saved projects keep their edits
    ARA_ANALYSIS_TYPES "kARAContentTypeNotes"
    ARA_TRANSFORMATION_FLAGS "kARAPlaybackTransformationTimestretch"
    NEEDS_MIDI_INPUT FALSE NEEDS_MIDI_OUTPUT FALSE IS_SYNTH FALSE
    COPY_PLUGIN_AFTER_BUILD FALSE)
  target_sources(Tonebox PRIVATE plugin/ARAPlugin.cpp plugin/Session.cpp plugin/Editor.cpp plugin/Capture.cpp)
  target_compile_definitions(Tonebox PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
  target_link_libraries(Tonebox PRIVATE tonebox_engine juce::juce_audio_utils juce::juce_audio_formats
    PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

  juce_add_console_app(tonebox_capture_test PRODUCT_NAME "tonebox_capture_test")
  target_sources(tonebox_capture_test PRIVATE tools/capture_test.cpp plugin/Session.cpp plugin/Capture.cpp)
  target_compile_definitions(tonebox_capture_test PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1)
  target_link_libraries(tonebox_capture_test PRIVATE tonebox_engine juce::juce_events juce::juce_audio_basics)

  juce_add_console_app(tonebox_snapshot PRODUCT_NAME "tonebox_snapshot")
  target_sources(tonebox_snapshot PRIVATE tools/snapshot.cpp plugin/Session.cpp plugin/Editor.cpp)
  target_compile_definitions(tonebox_snapshot PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1)
  target_link_libraries(tonebox_snapshot PRIVATE tonebox_engine juce::juce_gui_basics)
endif()
