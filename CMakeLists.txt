cmake_minimum_required(VERSION 3.22)
project(BeatGrab VERSION 2.0.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
if(MSVC)
  add_compile_options(/utf-8)
endif()

include(FetchContent)
FetchContent_Declare(JUCE
  GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
  GIT_TAG 8.0.13
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)

juce_add_plugin(BeatGrab
  PRODUCT_NAME "LinkWave"
  COMPANY_NAME "HomeStudio"
  PLUGIN_MANUFACTURER_CODE Hmst
  PLUGIN_CODE Btgr
  FORMATS VST3
  IS_SYNTH FALSE
  NEEDS_MIDI_INPUT FALSE
  EDITOR_WANTS_KEYBOARD_FOCUS TRUE)

target_sources(BeatGrab PRIVATE Source/Plugin.cpp)
target_compile_definitions(BeatGrab PUBLIC
  JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0
  JUCE_USE_MP3AUDIOFORMAT=1)
target_link_libraries(BeatGrab
  PRIVATE juce::juce_audio_processors juce::juce_audio_formats
  PUBLIC juce::juce_recommended_config_flags)
