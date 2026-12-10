cmake_minimum_required(VERSION 3.22)

# Must precede project(): oldest macOS the plugin loads on (unset, it follows the build machine).
set(CMAKE_OSX_DEPLOYMENT_TARGET "10.15" CACHE STRING "Minimum macOS version")

project(Permadice VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# JUCE 8: vendored in-tree (targets/vst3/JUCE) when present; otherwise fetch at configure.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/JUCE/CMakeLists.txt)
    add_subdirectory(JUCE)
else()
    include(FetchContent)
    FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.8 GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(JUCE)
endif()

if(APPLE)
    set(PERMADICE_FORMATS VST3 AU)
else()
    set(PERMADICE_FORMATS VST3)
endif()

juce_add_plugin(Permadice
    PLUGIN_MANUFACTURER_CODE Akbt
    PLUGIN_CODE Pmdc
    FORMATS ${PERMADICE_FORMATS}
    PRODUCT_NAME "Permadice"
    COMPANY_NAME "Ahmet Bektes"
    BUNDLE_ID com.ahmetbektes.permadice
    IS_SYNTH FALSE
    NEEDS_MIDI_INPUT TRUE
    IS_MIDI_EFFECT FALSE
    COPY_PLUGIN_AFTER_BUILD TRUE          # install into default user VST3/AU dirs
    VST3_CATEGORIES Fx
)

target_sources(Permadice PRIVATE
    Source/PluginProcessor.cpp
    Source/PluginEditor.cpp
    ../../randomize-core/src/core.cpp
)

target_include_directories(Permadice PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../randomize-core/include)

target_compile_definitions(Permadice PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
)

target_link_libraries(Permadice PRIVATE
    juce::juce_audio_utils
    PUBLIC
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags
    juce::juce_recommended_lto_flags)

option(PERMADICE_BUILD_UI_TESTS "Build native editor interaction tests and screenshot capture" OFF)
option(PERMADICE_BUILD_DSP_TESTS "Build standalone Zone-1 DSP verification runner" OFF)

if(PERMADICE_BUILD_UI_TESTS OR PERMADICE_BUILD_DSP_TESTS)
    enable_testing()
endif()

if(PERMADICE_BUILD_DSP_TESTS)
    add_executable(PermadiceDspRunner
        ../../tests/dsp_runner.cpp
        ../../randomize-core/src/core.cpp)
    target_include_directories(PermadiceDspRunner PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../randomize-core/include)
    add_test(NAME permadice_dsp_live_sr COMMAND PermadiceDspRunner --mode live_sr)
    add_test(NAME permadice_dsp_rtsan COMMAND PermadiceDspRunner --mode rtsan)
endif()

if(PERMADICE_BUILD_UI_TESTS)
    add_executable(PermadiceEditorTests Tests/EditorTests.cpp)
    target_include_directories(PermadiceEditorTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        $<TARGET_PROPERTY:Permadice,INCLUDE_DIRECTORIES>)
    target_compile_definitions(PermadiceEditorTests PRIVATE
        $<TARGET_PROPERTY:Permadice,COMPILE_DEFINITIONS>)
    target_link_libraries(PermadiceEditorTests PRIVATE Permadice)
    add_test(NAME permadice_editor COMMAND PermadiceEditorTests)
endif()
