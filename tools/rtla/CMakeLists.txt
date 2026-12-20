cmake_minimum_required(VERSION 3.25)
project(RTLA VERSION 0.1.9 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(BUILD_SHARED_LIBS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
option(RTLA_TESTS "Build RTLA tests" ON)
set(VST3_SDK_ROOT "" CACHE PATH "VST3 SDK checkout with submodules (v3.8.1_build_84)")
if(NOT EXISTS "${VST3_SDK_ROOT}/vstgui4/vstgui/CMakeLists.txt")
    message(FATAL_ERROR "Set VST3_SDK_ROOT to a recursive checkout of the Steinberg SDK")
endif()

add_subdirectory(core)
if(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()

set(SMTG_ENABLE_VST3_PLUGIN_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SMTG_ENABLE_VST3_HOSTING_EXAMPLES OFF CACHE BOOL "Build SDK example hosts")
set(SMTG_ENABLE_VSTGUI_SUPPORT ON CACHE BOOL "" FORCE)
set(SMTG_CREATE_PLUGIN_LINK OFF CACHE BOOL "" FORCE)
set(SMTG_CREATE_BUNDLE_FOR_WINDOWS ON CACHE BOOL "" FORCE)
set(SMTG_RUN_VST_VALIDATOR OFF CACHE BOOL "" FORCE)
set(SMTG_USE_STATIC_CRT ON CACHE BOOL "" FORCE)
add_subdirectory("${VST3_SDK_ROOT}" vst3sdk EXCLUDE_FROM_ALL)
set(SDK_ROOT "${VST3_SDK_ROOT}")
set(public_sdk_SOURCE_DIR "${VST3_SDK_ROOT}/public.sdk")

smtg_add_vst3plugin(rtla_module PACKAGE_NAME RTLA SOURCES_LIST plugin.cpp editor.cpp)
target_link_libraries(rtla_module PRIVATE rtla_core sdk vstgui_support)
target_compile_definitions(rtla_module PRIVATE RTLA_VERSION="${PROJECT_VERSION}")
if(MSVC)
    target_compile_options(rtla_module PRIVATE /utf-8)
endif()

# Отдельная цель восстанавливает копию даже при сборке без перелинковки модуля.
get_target_property(rtla_bundle rtla_module SMTG_PLUGIN_PACKAGE_PATH)
string(TOLOWER "${CMAKE_SYSTEM_NAME}" rtla_platform)
set(rtla_output "${CMAKE_CURRENT_SOURCE_DIR}/vst3/${rtla_platform}/$<CONFIG>")
add_custom_target(RTLA ALL
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${rtla_bundle}" "${rtla_output}/RTLA.vst3"
    DEPENDS rtla_module
    COMMENT "Saving RTLA.vst3 to tools/rtla/vst3/${rtla_platform}/$<CONFIG>"
    VERBATIM)
if(WIN32)
    add_custom_command(TARGET RTLA POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/setup_firewall.ps1" "${rtla_output}/setup_firewall.ps1"
        VERBATIM)
endif()

if(RTLA_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
