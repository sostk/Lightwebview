# SPDX-License-Identifier: GPL-3.0-or-later
# lwv_webview: lwv::WebView, a web page as a view of a webOS native app kit app (include/lwv/webview.hpp).
# It links the kit, so it (not the engine libraries) is GPL-3.0-or-later.
add_library(lwv_webview STATIC src/webview.cpp src/blend.cpp src/media_host.cpp src/mse_source.cpp)
target_include_directories(lwv_webview PUBLIC include PRIVATE src .)
target_link_libraries(lwv_webview PUBLIC lightwebview_render wnk_app PRIVATE wnk_media_ffmpeg wnk_storage)
target_compile_features(lwv_webview PUBLIC cxx_std_20)

if (WNK_WEBOS)
    target_link_libraries(lwv_webview PRIVATE wnk_media_ndl wnk_media_starfish)
else ()
    # Host: video decoded in software by liblwv-softdec.so, a static FFmpeg with every symbol hidden.
    set(LWV_SOFTDEC_PREFIX "${CMAKE_BINARY_DIR}/softdec-ffmpeg")
    execute_process(COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/softdec/build-ffmpeg.sh" "${LWV_SOFTDEC_PREFIX}"
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if (NOT _rc EQUAL 0)
        message(FATAL_ERROR "softdec/build-ffmpeg.sh failed:\n${_out}\n${_err}")
    endif ()
    find_package(Threads REQUIRED)
    add_library(lwv-softdec SHARED softdec/softdec.c)
    target_include_directories(lwv-softdec SYSTEM PRIVATE "${LWV_SOFTDEC_PREFIX}/include")
    target_link_libraries(lwv-softdec PRIVATE "${LWV_SOFTDEC_PREFIX}/lib/libavcodec.a" "${LWV_SOFTDEC_PREFIX}/lib/libswscale.a"
            "${LWV_SOFTDEC_PREFIX}/lib/libavutil.a" m Threads::Threads)
    target_link_options(lwv-softdec PRIVATE -Wl,--exclude-libs,ALL -Wl,-Bsymbolic -Wl,-z,noexecstack)
    set_target_properties(lwv-softdec PROPERTIES C_VISIBILITY_PRESET hidden)
    target_sources(lwv_webview PRIVATE src/soft_backend.cpp)
    target_compile_definitions(lwv_webview PRIVATE LWV_SOFT_VIDEO=1)
    target_link_libraries(lwv_webview PUBLIC lwv-softdec)
endif ()

# The kit's fonts and the WebView's (Liberation, tools/fetch-deps.sh) in one directory.
set(LWV_FONT_DIR "${CMAKE_BINARY_DIR}/lwv-fonts/fonts" CACHE INTERNAL "The kit's fonts and the WebView's")
file(GLOB _fonts "${WNK_FONT_DIR}/*" "${LWV_THIRD_PARTY}/liberation/*")
file(MAKE_DIRECTORY "${LWV_FONT_DIR}")
file(COPY ${_fonts} DESTINATION "${LWV_FONT_DIR}")

# Copies them next to an app's executable, as fonts/.
function(lwv_webview_add_fonts target)
    add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_directory "${LWV_FONT_DIR}" "$<TARGET_FILE_DIR:${target}>/fonts"
            VERBATIM)
endfunction()

# A webOS package for an app using the WebView (webOS builds only; elsewhere nothing): the kit's
# wnk_add_webos_package with the fonts and the kit's FFmpeg libraries bundled. Arguments are passed on.
function(lwv_webview_add_package)
    if (NOT WNK_WEBOS)
        return()
    endif ()
    # The kit computes WNK_FFMPEG_RUNTIME_LIBS inside its own directory scope, where an app that includes
    # WnkApp.cmake cannot see it: the same list, from the FFmpeg the kit built into this build tree.
    set(_libs ${WNK_FFMPEG_RUNTIME_LIBS})
    if (NOT _libs)
        foreach (_lib avformat avcodec swresample avutil)
            file(GLOB _so "${CMAKE_BINARY_DIR}/ffmpeg/lib/lib${_lib}-wnk.so.[0-9]*")
            list(FILTER _so INCLUDE REGEX "lib${_lib}-wnk\\.so\\.[0-9]+$")
            list(APPEND _libs ${_so})
        endforeach ()
    endif ()
    list(LENGTH _libs _n)
    if (NOT _n EQUAL 4)
        message(FATAL_ERROR "lwv_webview_add_package: expected the kit's 4 FFmpeg libraries, found: ${_libs}")
    endif ()
    wnk_add_webos_package(${ARGN} EXTRA_DIRS "${LWV_FONT_DIR}" BUNDLED_LIBS ${_libs})
endfunction()
