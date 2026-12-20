cmake_minimum_required(VERSION 3.22)
project(call_audio_probe LANGUAGES C CXX)
get_filename_component(UTUN_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../.." ABSOLUTE)
add_library(call_audio_probe SHARED probe.cpp "${UTUN_ROOT}/lib/debug_config.c")
target_include_directories(call_audio_probe PRIVATE "${UTUN_ROOT}/lib")
target_compile_options(call_audio_probe PRIVATE -Wall -Wextra -fvisibility=hidden -ffunction-sections -fdata-sections)
target_link_options(call_audio_probe PRIVATE -Wl,--gc-sections)
target_link_libraries(call_audio_probe aaudio log dl)

# Тот же AEC, что в AndroidMicDsp, без сети, кодеков и JNI основного приложения.
set(LIB "${UTUN_ROOT}/lib")
file(GLOB SPEEX "${LIB}/speexdsp/*.c")
target_sources(call_audio_probe PRIVATE acoustic.cpp ${SPEEX}
    "${LIB}/voice_dsp/mic_processor.cpp" "${LIB}/voice_dsp/mumble_echo.cpp"
    "${LIB}/voice_dsp/hihat_filter.cpp" "${LIB}/voice_dsp/hihat_alignment.cpp")
target_include_directories(call_audio_probe PRIVATE "${LIB}/speexdsp" "${LIB}/speexdsp/include" "${UTUN_ROOT}/tools/chatgui/src")
target_compile_definitions(call_audio_probe PRIVATE __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__ FLOATING_POINT USE_KISS_FFT "EXPORT=")
target_compile_features(call_audio_probe PRIVATE cxx_std_20)
target_compile_options(call_audio_probe PRIVATE -O2)
