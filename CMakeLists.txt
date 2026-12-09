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
option(LWV_BUILD_TESTS "Build the tests" ON)

# Third-party sources, pinned in deps.lock and fetched by tools/fetch-deps.sh.
set(LWV_THIRD_PARTY "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
foreach (dep quickjs lexbor curl)
    if (NOT EXISTS "${LWV_THIRD_PARTY}/${dep}")
        message(FATAL_ERROR "third_party/${dep} is missing: run tools/fetch-deps.sh")
    endif ()
endforeach ()

# QuickJS-ng: the library only (no CLI, no std modules).
set(QJS_BUILD_LIBC OFF CACHE BOOL "" FORCE)
set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${LWV_THIRD_PARTY}/quickjs" quickjs EXCLUDE_FROM_ALL)

# lexbor: one static library with the HTML, DOM, CSS, selectors and URL modules.
set(LEXBOR_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(LEXBOR_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(LEXBOR_INSTALL_HEADERS OFF CACHE BOOL "" FORCE)
add_subdirectory("${LWV_THIRD_PARTY}/lexbor" lexbor EXCLUDE_FROM_ALL)

# The prelude (src/prelude.js) is compiled in.
set(LWV_PRELUDE_INC "${CMAKE_CURRENT_BINARY_DIR}/generated/prelude.inc")
add_custom_command(
        OUTPUT "${LWV_PRELUDE_INC}"
        COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/src/prelude.js -DOUT=${LWV_PRELUDE_INC}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS src/prelude.js cmake/embed.cmake
        COMMENT "Embedding the prelude")

add_library(lightwebview STATIC src/browser.cpp src/dom.cpp src/net.cpp "${LWV_PRELUDE_INC}")
target_include_directories(lightwebview
        PUBLIC include
        PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated" "${LWV_THIRD_PARTY}/curl/include")
target_link_libraries(lightwebview PUBLIC qjs lexbor_static ${CMAKE_DL_LIBS})
target_compile_definitions(lightwebview PRIVATE LEXBOR_STATIC)
target_compile_options(lightwebview PRIVATE -Wall -Wextra -Wno-missing-field-initializers)

if (LWV_BUILD_CLI)
    add_executable(lwv tools/lwv.cpp)
    target_link_libraries(lwv PRIVATE lightwebview)
endif ()

if (LWV_BUILD_TESTS AND LWV_BUILD_CLI)
    enable_testing()
    find_package(Python3 COMPONENTS Interpreter)
    if (Python3_FOUND)
        add_test(NAME fixtures COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_fixtures.py $<TARGET_FILE:lwv>)
    endif ()
endif ()
