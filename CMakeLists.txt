cmake_minimum_required(VERSION 3.14)
if(CMAKE_HOST_APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET AND "$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL "")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS deployment version" FORCE)
endif()
project(mcode VERSION 0.1.83 LANGUAGES C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(APP_NAME "Mcode" CACHE STRING "App name used for the window and OS metadata")
set(APP_DESCRIPTION "Native desktop control plane for AI coding agents." CACHE STRING "Short app description for OS metadata and About")
set(APP_AUTHOR "mzgs" CACHE STRING "Publisher / author name for OS executable metadata")
set(APP_COPYRIGHT "" CACHE STRING "Optional copyright notice for macOS Info.plist and Windows version info")
set(APP_BUNDLE_ID "com.mzgs.mcode" CACHE STRING "Reverse-DNS app identifier (macOS CFBundleIdentifier, Linux desktop/icon ID)")
set(APP_GITHUB_REPO "mzgs/Mcode" CACHE STRING "GitHub owner/repo for update checks (empty to disable)")

function(app_escape_xml out_var value)
    string(REPLACE "&" "&amp;" value "${value}")
    string(REPLACE "<" "&lt;" value "${value}")
    string(REPLACE ">" "&gt;" value "${value}")
    set(${out_var} "${value}" PARENT_SCOPE)
endfunction()

function(app_escape_c out_var value)
    string(REPLACE "\\" "\\\\" value "${value}")
    string(REPLACE "\"" "\\\"" value "${value}")
    set(${out_var} "${value}" PARENT_SCOPE)
endfunction()

function(app_escape_rc out_var value)
    string(REPLACE "\\" "\\\\" value "${value}")
    string(REPLACE "\"" "\"\"" value "${value}")
    set(${out_var} "${value}" PARENT_SCOPE)
endfunction()

function(app_escape_desktop out_var value)
    string(REPLACE "\\" "\\\\" value "${value}")
    string(REPLACE "\n" "\\n" value "${value}")
    string(REPLACE "\r" "\\r" value "${value}")
    string(REPLACE "\t" "\\t" value "${value}")
    set(${out_var} "${value}" PARENT_SCOPE)
endfunction()

find_package(Threads REQUIRED)

if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

include(FetchContent)
FetchContent_Declare(cui
    GIT_REPOSITORY https://github.com/mzgs/Better-C-UI.git
    GIT_TAG 4b5020f788431224fc029e9483e38fa36dd6f9d5)
FetchContent_Declare(yyjson
    GIT_REPOSITORY https://github.com/ibireme/yyjson.git
    GIT_TAG 6447536015f3d600f3d65323b10976103b337ca7)
FetchContent_Declare(sqlite3
    URL https://www.sqlite.org/2026/sqlite-amalgamation-3540100.zip
    URL_HASH SHA3_256=92281c86e2957f9b9305890f9ac04204caa7b677cc868dc326d942689df28e30)
FetchContent_MakeAvailable(yyjson sqlite3)
add_library(sqlite3 STATIC "${sqlite3_SOURCE_DIR}/sqlite3.c")
target_include_directories(sqlite3 PUBLIC "${sqlite3_SOURCE_DIR}")
target_compile_definitions(sqlite3 PUBLIC
    SQLITE_ENABLE_FTS5
    SQLITE_THREADSAFE=1
    SQLITE_DEFAULT_FOREIGN_KEYS=1
    SQLITE_OMIT_LOAD_EXTENSION
    SQLITE_DQS=0)
if(MSVC)
    target_compile_options(sqlite3 PRIVATE /w)
else()
    target_compile_options(sqlite3 PRIVATE -w)
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(sqlite3 PUBLIC Threads::Threads m)
else()
    target_link_libraries(sqlite3 PUBLIC Threads::Threads)
endif()
include(GNUInstallDirs)
set(CUI_VTERM ON CACHE BOOL "" FORCE)
if(WIN32 AND NOT IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
    # Work around Better-C-UI passing "/" to file(RELATIVE_PATH) on Windows.
    if(CMAKE_INSTALL_LIBDIR)
        get_filename_component(_cui_libdir "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}" ABSOLUTE)
    else()
        get_filename_component(_cui_libdir "${CMAKE_INSTALL_PREFIX}/lib" ABSOLUTE)
    endif()
    set(CMAKE_INSTALL_LIBDIR "${_cui_libdir}")
    FetchContent_MakeAvailable(cui)
    unset(CMAKE_INSTALL_LIBDIR)
else()
    FetchContent_MakeAvailable(cui)
endif()

app_escape_c(APP_C_NAME "${APP_NAME}")
app_escape_c(APP_C_DESCRIPTION "${APP_DESCRIPTION}")
app_escape_c(APP_C_BUNDLE_ID "${APP_BUNDLE_ID}")
app_escape_c(APP_C_GITHUB_REPO "${APP_GITHUB_REPO}")

configure_file(resources/app_config.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/app_config.h" @ONLY)

add_library(app_common INTERFACE)
target_include_directories(app_common INTERFACE "${CMAKE_CURRENT_BINARY_DIR}/generated")
if(MSVC)
    target_compile_options(app_common INTERFACE /utf-8 /W4)
else()
    target_compile_options(app_common INTERFACE -Wall -Wextra)
endif()

if(APPLE)
    enable_language(OBJC)
    add_library(app_platform STATIC src/platform/platform_macos.m)
    set_source_files_properties(src/platform/platform_macos.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(app_platform PRIVATE "-framework Cocoa" "-framework CoreServices" "-framework QuartzCore" "-framework QuickLookUI" "-framework ImageIO" "-framework UniformTypeIdentifiers")
elseif(WIN32)
    add_library(app_platform STATIC src/platform/platform_win32.c)
    target_link_libraries(app_platform PRIVATE advapi32 user32 comdlg32 winhttp shell32 ole32 windowscodecs)
else()
    add_library(app_platform STATIC src/platform/platform_x11.c)
    target_link_libraries(app_platform PRIVATE cui::cui Threads::Threads ${CMAKE_DL_LIBS})
endif()
target_include_directories(app_platform PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/platform")
target_link_libraries(app_platform PRIVATE app_common)

add_library(app_log STATIC src/log/app_log.c)
target_include_directories(app_log PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/log")
target_link_libraries(app_log PRIVATE app_common Threads::Threads)

add_library(app_settings STATIC src/settings/settings.c)
target_include_directories(app_settings PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/settings")
target_link_libraries(app_settings PUBLIC app_log app_platform cui::cui PRIVATE app_common yyjson)
if(WIN32)
    target_link_libraries(app_settings PRIVATE uuid shell32 ole32)
endif()

add_library(app_chrome STATIC
    src/chrome/app_chrome.c
    src/chrome/app_theme.c
    src/chrome/app_tooltip.c
    src/chrome/settings_dialog.c
    src/chrome/command_palette.c
    src/chrome/updater.c)
set_source_files_properties(src/chrome/app_tooltip.c PROPERTIES
    INCLUDE_DIRECTORIES "${cui_SOURCE_DIR}/src")
if(CUI_TEXT_SHAPING)
    set_source_files_properties(src/chrome/app_tooltip.c PROPERTIES
        COMPILE_DEFINITIONS "CUI_TEXT_SHAPING")
endif()
target_include_directories(app_chrome PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/chrome")
target_link_libraries(app_chrome PUBLIC app_settings PRIVATE app_common Threads::Threads)
if(APPLE)
    target_sources(app_chrome PRIVATE src/platform/app_menu_macos.m)
    set_source_files_properties(src/platform/app_menu_macos.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(app_chrome PRIVATE "-framework Cocoa")
endif()

add_library(app_remote STATIC
    src/remote/mcode_crypto.c
    src/remote/mcode_net.c
    src/remote/mcode_relay.c)
target_include_directories(app_remote PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/remote"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mcode")
target_link_libraries(app_remote PRIVATE app_common yyjson Threads::Threads)
if(WIN32)
    target_link_libraries(app_remote PRIVATE ws2_32 bcrypt)
endif()

add_executable(mcode-relay src/remote/mcode_relay_main.c)
target_link_libraries(mcode-relay PRIVATE app_remote app_common yyjson Threads::Threads)
if(WIN32)
    target_link_libraries(mcode-relay PRIVATE ws2_32 bcrypt)
endif()

add_library(app_mcode STATIC
    src/mcode/mcode_types.c
    src/mcode/mcode_proc.c
    src/mcode/mcode_editor.c
    src/mcode/mcode_git.c
    src/mcode/mcode_files.c
    src/mcode/mcode_agent.c
    src/mcode/mcode_android.c
    src/mcode/mcode_android_grpc.c
    src/mcode/mcode_ios.c
    src/mcode/mcode_cli_updates.c
    src/mcode/mcode_store.c
    src/mcode/mcode_remote_proto.c
    src/mcode/mcode_serve.c
    src/mcode/mcode_remote.c
    src/mcode/mcode_ui.c
    src/mcode/mcode_ui_sidebar.c
    src/mcode/mcode_ui_chat.c
    src/mcode/mcode_ui_images.c
    src/mcode/mcode_ui_diff.c
    src/mcode/mcode_ui_android.c
    src/mcode/mcode_ui_ios.c
    src/mcode/mcode_ui_terminal.c
    src/mcode/mcode_ui_usage.c
    src/mcode/mcode_ui_updates.c
    src/mcode/mcode_ui_dialogs.c
    src/mcode/mcode_ui_remote.c)
target_include_directories(app_mcode PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/mcode")
target_link_libraries(app_mcode PUBLIC app_chrome app_remote cui::vterm PRIVATE app_common yyjson sqlite3 Threads::Threads)
if(APPLE)
    target_sources(app_mcode PRIVATE src/mcode/mcode_ios_native.m)
    set_source_files_properties(src/mcode/mcode_ios_native.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(app_mcode PRIVATE "-framework Foundation" "-framework CoreGraphics" "-framework IOSurface")
endif()
if(WIN32)
    target_link_libraries(app_mcode PRIVATE advapi32)
endif()

add_executable(mcode MACOSX_BUNDLE main.c)
target_link_libraries(mcode PRIVATE app_mcode app_chrome app_common)
cui_app_target(mcode)
install(TARGETS mcode
    BUNDLE DESTINATION . COMPONENT app
    RUNTIME DESTINATION . COMPONENT app)
if(APPLE)
    set(APP_OSX_MIN_VERSION "${CMAKE_OSX_DEPLOYMENT_TARGET}")
    if(NOT APP_OSX_MIN_VERSION)
        set(APP_OSX_MIN_VERSION "12.0")
    endif()
    app_escape_xml(APP_PLIST_NAME "${APP_NAME}")
    app_escape_xml(APP_PLIST_BUNDLE_ID "${APP_BUNDLE_ID}")
    app_escape_xml(APP_PLIST_COPYRIGHT "${APP_COPYRIGHT}")

    set(APP_MACOS_ICON "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.icns")
    set_source_files_properties("${APP_MACOS_ICON}" PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources")
    target_sources(mcode PRIVATE "${APP_MACOS_ICON}")

    set_target_properties(mcode PROPERTIES
        OUTPUT_NAME "${APP_NAME}"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/resources/Info.plist.in"
        MACOSX_BUNDLE_BUNDLE_NAME "${APP_NAME}"
        MACOSX_BUNDLE_ICON_FILE "app.icns"
        MACOSX_BUNDLE_GUI_IDENTIFIER "${APP_BUNDLE_ID}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}")
    add_custom_command(TARGET mcode POST_BUILD
        COMMAND /bin/sh "${CMAKE_CURRENT_SOURCE_DIR}/scripts/codesign_macos.sh" "$<TARGET_BUNDLE_DIR:mcode>"
        COMMENT "Code signing ${APP_NAME}.app (if ~/.macos-codesign/macos-codesign.p12 is present)"
        VERBATIM)
    add_custom_target(run COMMAND $<TARGET_FILE:mcode> DEPENDS mcode
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL VERBATIM)
elseif(WIN32)
    set(APP_VER_MAJOR "${PROJECT_VERSION_MAJOR}")
    set(APP_VER_MINOR "${PROJECT_VERSION_MINOR}")
    set(APP_VER_PATCH "${PROJECT_VERSION_PATCH}")
    set(APP_VER_TWEAK "${PROJECT_VERSION_TWEAK}")
    if("${APP_VER_MAJOR}" STREQUAL "")
        set(APP_VER_MAJOR 0)
    endif()
    if("${APP_VER_MINOR}" STREQUAL "")
        set(APP_VER_MINOR 0)
    endif()
    if("${APP_VER_PATCH}" STREQUAL "")
        set(APP_VER_PATCH 0)
    endif()
    if("${APP_VER_TWEAK}" STREQUAL "")
        set(APP_VER_TWEAK 0)
    endif()
    get_target_property(APP_WIN32_OUTPUT_NAME mcode OUTPUT_NAME)
    if(NOT APP_WIN32_OUTPUT_NAME)
        set(APP_WIN32_OUTPUT_NAME "mcode")
    endif()
    app_escape_rc(APP_RC_NAME "${APP_NAME}")
    app_escape_rc(APP_RC_DESCRIPTION "${APP_DESCRIPTION}")
    app_escape_rc(APP_RC_AUTHOR "${APP_AUTHOR}")
    app_escape_rc(APP_RC_COPYRIGHT "${APP_COPYRIGHT}")
    app_escape_rc(APP_RC_TARGET "${APP_WIN32_OUTPUT_NAME}")
    set(APP_WIN32_ICON "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.ico")
    app_escape_rc(APP_RC_ICON_PATH "${APP_WIN32_ICON}")
    configure_file(resources/app.rc.in "${CMAKE_CURRENT_BINARY_DIR}/app.rc" @ONLY)
    set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/app.rc" PROPERTIES
        OBJECT_DEPENDS "${APP_WIN32_ICON}")
    target_sources(mcode PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/app.rc")
else()
    get_target_property(APP_LINUX_OUTPUT_NAME mcode OUTPUT_NAME)
    if(NOT APP_LINUX_OUTPUT_NAME)
        set(APP_LINUX_OUTPUT_NAME "mcode")
    endif()
    app_escape_desktop(APP_DESKTOP_NAME "${APP_NAME}")
    app_escape_desktop(APP_DESKTOP_DESCRIPTION "${APP_DESCRIPTION}")
    set(APP_EXEC_NAME "${APP_LINUX_OUTPUT_NAME}")
    configure_file(resources/app.desktop.in "${CMAKE_CURRENT_BINARY_DIR}/${APP_BUNDLE_ID}.desktop" @ONLY)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${APP_BUNDLE_ID}.desktop"
        DESTINATION share/applications COMPONENT app)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.png"
        DESTINATION share/icons/hicolor/512x512/apps
        RENAME "${APP_BUNDLE_ID}.png" COMPONENT app)
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(mcode_tests tests/mcode_tests.c)
    target_link_libraries(mcode_tests PRIVATE app_mcode app_chrome app_common)
    target_include_directories(mcode_tests PRIVATE
        $<TARGET_PROPERTY:sqlite3,INTERFACE_INCLUDE_DIRECTORIES>
        $<TARGET_PROPERTY:yyjson,INTERFACE_INCLUDE_DIRECTORIES>)
    add_test(NAME mcode_tests COMMAND mcode_tests)
    set_tests_properties(mcode_tests PROPERTIES TIMEOUT 120)

    add_executable(ui_tests tests/ui_tests.c)
    target_link_libraries(ui_tests PRIVATE app_mcode app_chrome app_common)
    add_test(NAME ui_tests COMMAND ui_tests)
    set_tests_properties(ui_tests PROPERTIES TIMEOUT 120)

    add_executable(settings_tests tests/settings_tests.c)
    target_link_libraries(settings_tests PRIVATE app_settings app_common)
    add_test(NAME settings_tests COMMAND settings_tests)
    set_tests_properties(settings_tests PROPERTIES TIMEOUT 15)

    add_executable(updater_tests tests/updater_tests.c)
    target_link_libraries(updater_tests PRIVATE app_chrome app_common)
    add_test(NAME updater_tests COMMAND updater_tests)
    set_tests_properties(updater_tests PROPERTIES TIMEOUT 15)

    add_executable(log_tests tests/log_tests.c)
    target_link_libraries(log_tests PRIVATE app_log app_common)
    add_test(NAME log_tests COMMAND log_tests)
    set_tests_properties(log_tests PROPERTIES TIMEOUT 15)

    add_test(NAME window_smoke COMMAND ${CMAKE_COMMAND} -E env
        "CUI_SCREENSHOT=${CMAKE_CURRENT_BINARY_DIR}/window-smoke.png"
        CUI_SCREENSHOT_FRAMES=1
        $<TARGET_FILE:mcode>
        --settings "${CMAKE_CURRENT_BINARY_DIR}/smoke-test/window-settings.json")
    set_tests_properties(window_smoke PROPERTIES
        TIMEOUT 15 PASS_REGULAR_EXPRESSION "cui: saved")

    if(APPLE)
        add_test(NAME run_script_smoke COMMAND ${CMAKE_COMMAND} -E env
            "BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "BUILD_CONFIG=$<CONFIG>"
            "APP_SETTINGS_PATH=${CMAKE_CURRENT_BINARY_DIR}/smoke-test/run-settings.json"
            "CUI_SCREENSHOT=${CMAKE_CURRENT_BINARY_DIR}/run-smoke.png"
            CUI_SCREENSHOT_FRAMES=1 ${CMAKE_CURRENT_SOURCE_DIR}/run.sh)
        set_tests_properties(run_script_smoke PROPERTIES
            TIMEOUT 120 PASS_REGULAR_EXPRESSION "cui: saved" RUN_SERIAL TRUE)
    endif()
endif()
