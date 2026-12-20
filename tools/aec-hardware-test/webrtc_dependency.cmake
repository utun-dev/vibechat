# Собираем тот же APM, что в upstream Meson 2.1, в toolchain CMake стенда.
# Группы исходников берём из проверенного архива, без GLOB по тестам и SIMD-файлам.
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/../prepare_dependencies.py" --only webrtc --if-needed
    RESULT_VARIABLE prepared)
if(NOT prepared EQUAL 0)
    message(FATAL_ERROR "Could not prepare WebRTC AudioProcessing and Abseil (${prepared})")
endif()

include(FetchContent)
set(archive_dir "${CMAKE_CURRENT_LIST_DIR}/../../.cache/dependencies/webrtc")
set(ABSL_BUILD_TESTING OFF)
set(ABSL_ENABLE_INSTALL OFF)
set(ABSL_PROPAGATE_CXX_STD ON)
set(BUILD_SHARED_LIBS OFF)
FetchContent_Declare(utun_abseil URL "${archive_dir}/abseil-cpp-20240722.0.tar.gz" DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(utun_wap URL "${archive_dir}/webrtc-audio-processing-2.1.tar.xz" DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(utun_abseil utun_wap)
if(MINGW)
    # CCTZ из Abseil включает несовместимые WinRT-заголовки MinGW при новом NTDDI.
    # APM не использует WinRT для часового пояса; сохраняем штатный fallback Abseil.
    target_compile_definitions(absl_time_zone PRIVATE NTDDI_VERSION=0x0A000000)
endif()
set(wap_root "${utun_wap_SOURCE_DIR}/webrtc")

function(wap_sources dir group)
    file(READ "${wap_root}/${dir}/meson.build" manifest)
    string(REGEX MATCH "${group} = \\[[^]]+\\]" group_sources "${manifest}")
    string(REGEX MATCHALL "'[^']+\\.(cc|c)'" files "${group_sources}")
    if(NOT files)
        message(FATAL_ERROR "WebRTC 2.1 source list not found: ${dir}/${group}")
    endif()
    foreach(file IN LISTS files)
        string(REPLACE "'" "" file "${file}")
        target_sources(aec_webrtc_apm PRIVATE "${wap_root}/${dir}/${file}")
    endforeach()
endfunction()

add_library(aec_webrtc_apm STATIC)
wap_sources(api api_sources)
wap_sources(rtc_base base_sources)
wap_sources(common_audio common_audio_sources)
wap_sources(system_wrappers system_wrappers_sources)
wap_sources(modules/audio_coding isac_vad_sources)
wap_sources(modules/audio_processing webrtc_audio_processing_sources)
wap_sources(third_party/pffft pffft_sources)
wap_sources(third_party/rnnoise rnnoise_sources)
target_sources(aec_webrtc_apm PRIVATE "${wap_root}/modules/audio_processing/aecm/aecm_core_c.cc")
target_include_directories(aec_webrtc_apm SYSTEM PUBLIC "${wap_root}")
target_compile_definitions(aec_webrtc_apm PRIVATE NDEBUG WEBRTC_APM_DEBUG_DUMP=0)
target_link_libraries(aec_webrtc_apm PUBLIC absl::base absl::flags absl::strings absl::numeric absl::synchronization absl::bad_optional_access
    PRIVATE Threads::Threads)
if(WIN32)
    target_compile_definitions(aec_webrtc_apm PUBLIC WEBRTC_WIN NOMINMAX PRIVATE _USE_MATH_DEFINES _WINSOCKAPI_ __STDC_FORMAT_MACROS=1)
    target_link_libraries(aec_webrtc_apm PRIVATE winmm)
else()
    target_compile_definitions(aec_webrtc_apm PUBLIC WEBRTC_POSIX WEBRTC_LINUX)
endif()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|i.86|x86)$")
    target_sources(aec_webrtc_apm PRIVATE
        "${wap_root}/common_audio/fir_filter_sse.cc"
        "${wap_root}/common_audio/resampler/sinc_resampler_sse.cc"
        "${wap_root}/common_audio/third_party/ooura/fft_size_128/ooura_fft_sse2.cc")
    if(NOT MSVC)
        target_compile_options(aec_webrtc_apm PRIVATE -msse2)
    endif()
    # AVX2 только в файлах с runtime dispatch, а не для всей программы.
    set(avx_sources
        "${wap_root}/common_audio/fir_filter_avx2.cc"
        "${wap_root}/common_audio/resampler/sinc_resampler_avx2.cc"
        "${wap_root}/modules/audio_processing/aec3/adaptive_fir_filter_avx2.cc"
        "${wap_root}/modules/audio_processing/aec3/adaptive_fir_filter_erl_avx2.cc"
        "${wap_root}/modules/audio_processing/aec3/fft_data_avx2.cc"
        "${wap_root}/modules/audio_processing/aec3/matched_filter_avx2.cc"
        "${wap_root}/modules/audio_processing/aec3/vector_math_avx2.cc"
        "${wap_root}/modules/audio_processing/agc2/rnn_vad/vector_math_avx2.cc")
    target_sources(aec_webrtc_apm PRIVATE ${avx_sources})
    target_compile_definitions(aec_webrtc_apm PRIVATE WEBRTC_ENABLE_AVX2)
    if(MSVC)
        set_source_files_properties(${avx_sources} PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
    else()
        set_source_files_properties(${avx_sources} PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma")
    endif()
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    target_compile_definitions(aec_webrtc_apm PRIVATE WEBRTC_HAS_NEON)
    target_sources(aec_webrtc_apm PRIVATE
        "${wap_root}/common_audio/fir_filter_neon.cc"
        "${wap_root}/common_audio/resampler/sinc_resampler_neon.cc"
        "${wap_root}/common_audio/signal_processing/cross_correlation_neon.c"
        "${wap_root}/common_audio/signal_processing/downsample_fast_neon.c"
        "${wap_root}/common_audio/signal_processing/min_max_operations_neon.c"
        "${wap_root}/common_audio/third_party/ooura/fft_size_128/ooura_fft_neon.cc"
        "${wap_root}/modules/audio_processing/aecm/aecm_core_neon.cc")
else()
    target_compile_definitions(aec_webrtc_apm PRIVATE PFFFT_SIMD_DISABLE)
endif()
if(NOT WIN32)
    set_source_files_properties("${wap_root}/third_party/pffft/src/pffft.c" PROPERTIES COMPILE_DEFINITIONS _GNU_SOURCE)
endif()
