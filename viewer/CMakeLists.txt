# SPDX-License-Identifier: GPL-3.0-or-later
# lwv-view links the native app kit, so it (not the engine libraries) is GPL-3.0-or-later.
add_executable(lwv-view main.cpp)
target_link_libraries(lwv-view PRIVATE lwv_webview)
lwv_webview_add_fonts(lwv-view)

lwv_webview_add_package(
        TARGET lwv-view
        APPID org.lwv.view
        TITLE "Lightwebview"
        VERSION 0.1.0
        VENDOR "Lightwebview"
        ICON "${CMAKE_CURRENT_SOURCE_DIR}/icon.png"
        LARGE_ICON "${CMAKE_CURRENT_SOURCE_DIR}/largeIcon.png"
        ICON_COLOR "#2b4c7e"
        EXPECTED_NEEDED "${CMAKE_CURRENT_SOURCE_DIR}/expected-needed.txt")
