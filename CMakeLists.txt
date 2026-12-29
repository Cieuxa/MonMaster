cmake_minimum_required(VERSION 3.22)
project(MonMaster VERSION 0.3.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(APPLE)
  set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "" FORCE)
endif()
include(FetchContent)
FetchContent_Declare(juce
  GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
  GIT_TAG 8.0.4
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(juce)
set(PLUGIN_FORMATS VST3)
if(APPLE)
  list(APPEND PLUGIN_FORMATS AU)
endif()
juce_add_plugin(MonMaster
  COMPANY_NAME "MonMaster Audio"
  BUNDLE_ID "audio.monmaster.plugin"
  PLUGIN_MANUFACTURER_CODE Mnms
  PLUGIN_CODE Mm01
  FORMATS ${PLUGIN_FORMATS}
  PRODUCT_NAME "MonMaster"
  IS_SYNTH FALSE
  NEEDS_MIDI_INPUT FALSE
  NEEDS_MIDI_OUTPUT FALSE
  IS_MIDI_EFFECT FALSE
  COPY_PLUGIN_AFTER_BUILD FALSE)
target_sources(MonMaster PRIVATE Plugin.cpp)
target_compile_definitions(MonMaster PUBLIC
  JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
  JUCE_VST3_CAN_REPLACE_VST2=0
  JUCE_DISPLAY_SPLASH_SCREEN=0)
target_link_libraries(MonMaster PRIVATE
  juce::juce_audio_utils juce::juce_dsp
  PUBLIC juce::juce_recommended_config_flags
         juce::juce_recommended_lto_flags
         juce::juce_recommended_warning_flags)
