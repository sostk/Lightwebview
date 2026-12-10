# SPDX-License-Identifier: GPL-3.0-or-later
# lwv-embed: an example app with an lwv::WebView beside other kit views.
add_executable(lwv-embed main.cpp)
target_link_libraries(lwv-embed PRIVATE lwv_webview)
lwv_webview_add_fonts(lwv-embed)

lwv_webview_add_package(
        TARGET lwv-embed
        APPID org.lwv.embed
        TITLE "Lightwebview embedded"
        VERSION 0.1.0
        VENDOR "Lightwebview"
        ICON "${CMAKE_SOURCE_DIR}/viewer/icon.png"
        LARGE_ICON "${CMAKE_SOURCE_DIR}/viewer/largeIcon.png"
        ICON_COLOR "#2b4c7e"
        EXPECTED_NEEDED "${CMAKE_SOURCE_DIR}/viewer/expected-needed.txt")
