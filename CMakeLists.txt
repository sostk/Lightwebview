# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.20)
project(lightwebview VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE MinSizeRel)
endif ()

option(LWV_BUILD_CLI "Build the lwv command-line tool" ON)
option(LWV_BUILD_VIEWER "Build lwv-view, the page viewer on the webOS native app kit (GPL-3.0-or-later)" OFF)
option(LWV_BUILD_WEBVIEW "Build lwv_webview, the page as a view of a kit app (GPL-3.0-or-later): what an app adds this project for" ${LWV_BUILD_VIEWER})
if (LWV_BUILD_VIEWER)
    set(LWV_BUILD_WEBVIEW ON)
endif ()
if (LWV_BUILD_WEBVIEW)
    # The kit's rules (compiler flags, webOS link rules, packaging) and libraries, with its FFmpeg for media.
    set(WNK_FFMPEG ON CACHE BOOL "" FORCE)
    set(WNK_KIT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/kit" CACHE PATH "The webOS native app kit")
    if (NOT TARGET wnk_app)  # an app that adds this project may have included the kit itself
        include("${WNK_KIT_DIR}/cmake/WnkApp.cmake")
    endif ()
endif ()
option(LWV_BUILD_TESTS "Build the tests" ON)

# Third-party sources, pinned in deps.lock and fetched by tools/fetch-deps.sh.
set(LWV_THIRD_PARTY "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
foreach (dep quickjs lexbor curl litehtml nanosvg woff2 brotli)
    if (NOT EXISTS "${LWV_THIRD_PARTY}/${dep}")
        message(FATAL_ERROR "third_party/${dep} is missing: run tools/fetch-deps.sh")
    endif ()
endforeach ()

# QuickJS-ng: the library only (no CLI, no std modules).
set(QJS_BUILD_LIBC OFF CACHE BOOL "" FORCE)
set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${LWV_THIRD_PARTY}/quickjs" quickjs EXCLUDE_FROM_ALL)
# The interpreter's loop is where pages spend their time (some toolchains' Release is -O2).
target_compile_options(qjs PRIVATE $<$<CONFIG:Release>:-O3>)

# lexbor: one static library with the HTML, DOM, CSS, selectors and URL modules.
set(LEXBOR_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(LEXBOR_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(LEXBOR_INSTALL_HEADERS OFF CACHE BOOL "" FORCE)
add_subdirectory("${LWV_THIRD_PARTY}/lexbor" lexbor EXCLUDE_FROM_ALL)

# litehtml: layout and drawing for lightwebview_render.
option(LWV_BUILD_RENDER "Build lightwebview_render (layout with litehtml)" ON)
if (LWV_BUILD_RENDER)
    set(LITEHTML_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(LITEHTML_ENABLE_LINT OFF CACHE BOOL "" FORCE)
    add_subdirectory("${LWV_THIRD_PARTY}/litehtml" litehtml EXCLUDE_FROM_ALL)
endif ()

# The prelude (src/prelude.js) is compiled in.
set(LWV_PRELUDE_INC "${CMAKE_CURRENT_BINARY_DIR}/generated/prelude.inc")
add_custom_command(
        OUTPUT "${LWV_PRELUDE_INC}"
        COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/src/prelude.js -DOUT=${LWV_PRELUDE_INC}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS src/prelude.js cmake/embed.cmake
        COMMENT "Embedding the prelude")

add_library(lightwebview STATIC src/browser.cpp src/cache.cpp src/canvas.cpp src/canvas_js.cpp src/crypto.cpp src/dom.cpp src/images.cpp src/mse.cpp src/net.cpp src/wasm.cpp src/wasm_js.cpp src/websocket.cpp src/zone.cpp "${LWV_PRELUDE_INC}")
# These are worth their size in speed whatever the rest is built for.
set_source_files_properties(src/crypto.cpp src/wasm.cpp PROPERTIES COMPILE_OPTIONS "-O2")
target_include_directories(lightwebview
        PUBLIC include
        PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated" "${LWV_THIRD_PARTY}/curl/include")
target_link_libraries(lightwebview PUBLIC qjs lexbor_static ${CMAKE_DL_LIBS})
# Compiled scripts are kept on disk, and only the QuickJS that wrote one can read it.
set(quickjs_id "")
foreach (file quickjs.c quickjs.h quickjs-atom.h quickjs-opcode.h libregexp.c libregexp-opcode.h)
    file(SHA256 "${LWV_THIRD_PARTY}/quickjs/${file}" sum)
    string(APPEND quickjs_id "${sum}")
endforeach ()
string(SHA256 quickjs_id "${quickjs_id}")
string(SUBSTRING "${quickjs_id}" 0 16 quickjs_id)
target_compile_definitions(lightwebview PRIVATE LEXBOR_STATIC LWV_QUICKJS_ID="${quickjs_id}")
target_compile_options(lightwebview PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
target_compile_features(lightwebview PUBLIC cxx_std_20)

if (LWV_BUILD_RENDER)
    # WOFF2 (MIT): its decoder, and Brotli's (MIT).
    file(GLOB _brotli "${LWV_THIRD_PARTY}/brotli/c/common/*.c" "${LWV_THIRD_PARTY}/brotli/c/dec/*.c")
    set(_woff2 ${_brotli})
    foreach (f table_tags variable_length woff2_common woff2_dec woff2_out)
        list(APPEND _woff2 "${LWV_THIRD_PARTY}/woff2/src/${f}.cc")
    endforeach ()
    add_library(lwv_woff2 STATIC ${_woff2})
    target_include_directories(lwv_woff2 SYSTEM PUBLIC "${LWV_THIRD_PARTY}/woff2/include" "${LWV_THIRD_PARTY}/brotli/c/include")
    target_compile_options(lwv_woff2 PRIVATE -w)
    add_library(lightwebview_render STATIC src/render/page.cpp src/render/svg.cpp src/render/svg_text.cpp src/render/effects.cpp src/render/faces.cpp src/render/motion.cpp src/render/webfont.cpp)
    target_include_directories(lightwebview_render PUBLIC include PRIVATE src)
    # nanosvg (zlib): SVG images. A system include: its own code is not held to our warnings.
    target_include_directories(lightwebview_render SYSTEM PRIVATE "${LWV_THIRD_PARTY}/nanosvg/src")
    target_link_libraries(lightwebview_render PUBLIC lightwebview PRIVATE litehtml lwv_woff2)
    target_compile_definitions(lightwebview_render PRIVATE LEXBOR_STATIC)
    target_compile_options(lightwebview_render PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
endif ()

if (LWV_BUILD_CLI)
    add_executable(lwv tools/lwv.cpp)
    target_link_libraries(lwv PRIVATE lightwebview)
    add_executable(lwv-host tools/lwv-host.cpp)
    target_link_libraries(lwv-host PRIVATE lightwebview)
endif ()

if (LWV_BUILD_WEBVIEW)
    add_subdirectory(webview)
endif ()
if (LWV_BUILD_VIEWER)
    add_subdirectory(viewer)
    add_subdirectory(examples/embed)
endif ()

if (LWV_BUILD_TESTS AND LWV_BUILD_CLI)
    enable_testing()
    find_package(Python3 COMPONENTS Interpreter)
    if (Python3_FOUND)
        add_test(NAME fixtures COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_fixtures.py $<TARGET_FILE:lwv>)
        add_test(NAME host COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_host.py $<TARGET_FILE:lwv-host>)
        add_test(NAME tls COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_tls.py $<TARGET_FILE:lwv>)
        add_test(NAME cache COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_cache.py $<TARGET_FILE:lwv>)
        if (LWV_BUILD_VIEWER)
            add_test(NAME viewer COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_viewer.py $<TARGET_FILE:lwv-view>
                    --embed $<TARGET_FILE:lwv-embed>)
            set_tests_properties(viewer PROPERTIES SKIP_RETURN_CODE 77)
        endif ()
    endif ()
endif ()
