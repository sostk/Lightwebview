# SPDX-License-Identifier: GPL-3.0-or-later
# lwv-view links the native app kit, so it (not the engine libraries) is GPL-3.0-or-later.
add_executable(lwv-view main.cpp media_host.cpp)
target_link_libraries(lwv-view PRIVATE lightwebview_render wnk_app wnk_media_ffmpeg)
target_compile_features(lwv-view PRIVATE cxx_std_20)

if (WNK_WEBOS)
    target_link_libraries(lwv-view PRIVATE wnk_media_ndl wnk_media_starfish)
else ()
    # Host: video decoded in software by liblwv-softdec.so, a static FFmpeg with every symbol hidden.
    set(LWV_SOFTDEC_PREFIX "${CMAKE_BINARY_DIR}/softdec-ffmpeg")
    execute_process(COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/softdec/build-ffmpeg.sh" "${LWV_SOFTDEC_PREFIX}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if (NOT _rc EQUAL 0)
        message(FATAL_ERROR "softdec/build-ffmpeg.sh failed:\n${_out}\n${_err}")
    endif ()
    add_library(lwv-softdec SHARED softdec/softdec.c)
    target_include_directories(lwv-softdec SYSTEM PRIVATE "${LWV_SOFTDEC_PREFIX}/include")
    target_link_libraries(lwv-softdec PRIVATE "${LWV_SOFTDEC_PREFIX}/lib/libavcodec.a" "${LWV_SOFTDEC_PREFIX}/lib/libswscale.a"
            "${LWV_SOFTDEC_PREFIX}/lib/libavutil.a" m Threads::Threads)
    find_package(Threads REQUIRED)
    target_link_options(lwv-softdec PRIVATE -Wl,--exclude-libs,ALL -Wl,-Bsymbolic -Wl,-z,noexecstack)
    set_target_properties(lwv-softdec PROPERTIES C_VISIBILITY_PRESET hidden)
    target_sources(lwv-view PRIVATE soft_backend.cpp)
    target_compile_definitions(lwv-view PRIVATE LWV_SOFT_VIDEO=1)
    target_link_libraries(lwv-view PRIVATE lwv-softdec)
endif ()

add_custom_command(TARGET lwv-view POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${WNK_FONT_DIR}" "$<TARGET_FILE_DIR:lwv-view>/fonts"
        VERBATIM)
