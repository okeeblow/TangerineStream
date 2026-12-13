cmake_minimum_required(VERSION 3.20...3.27)

if(NOT DEFINED ENV{HUNTER_ROOT} AND DEFINED ENV{USERPROFILE})
    file(TO_CMAKE_PATH "$ENV{USERPROFILE}/.hunter" default_hunter_root)
    set(HUNTER_ROOT "${default_hunter_root}" CACHE PATH "Hunter package cache")
endif()
set(HUNTER_USE_CACHE_SERVERS NO CACHE STRING "Use Hunter remote binary caches")
include(cmake/HunterGate.cmake)
HunterGate(
    URL "https://github.com/cpp-pm/hunter/archive/v0.26.12.tar.gz"
    SHA1 6498c5d0dec25d7fffb2b0574ebaf265179b894d
    LOCAL
)
project(ml_tangerinestream VERSION 0.90 LANGUAGES C CXX RC)
set(TANGERINE_PRODUCT_NAME "Tangerine Stream")
# Use decimal fields in VERSIONINFO. Each extra six after .66 is one revision.
string(SUBSTRING "${PROJECT_VERSION_MINOR}" 0 2 release_minor)
string(REGEX REPLACE "^0([0-9])$" "\\1" release_minor "${release_minor}")
string(LENGTH "${PROJECT_VERSION_MINOR}" minor_digits)
math(EXPR release_revision "${minor_digits} - 2")
set(TANGERINE_VERSION_TUPLE "${PROJECT_VERSION_MAJOR},${release_minor},${release_revision},0")
configure_file(cmake/product.h.in generated/tangerine_product.h @ONLY)

if(MSVC_VERSION GREATER_EQUAL 1950)
    message(FATAL_ERROR "The v145 runtime requires Windows 10. Select MSVC v143 to target Windows 7.")
endif()

hunter_add_package(date)
find_package(date CONFIG REQUIRED)
hunter_add_package(simdjson)
find_package(simdjson CONFIG REQUIRED)
hunter_add_package(uriparser)
find_package(uriparser CONFIG REQUIRED)

# SQLite publishes its amalgamation without a CMake project. Let Hunter cache
# the official source archive and compile it with the plug-in's toolchain.
include(hunter_private_data)
hunter_private_data(
    URL "https://www.sqlite.org/2026/sqlite-amalgamation-3540100.zip"
    SHA1 dbe0fa9aaeac8ad29fc3e094792896d556a57163
    LOCATION sqlite_source
)
add_library(tangerine_sqlite STATIC "${sqlite_source}/sqlite3.c")
target_include_directories(tangerine_sqlite PUBLIC "${sqlite_source}")
target_compile_definitions(tangerine_sqlite PRIVATE WINVER=0x0601 _WIN32_WINNT=0x0601 SQLITE_OMIT_LOAD_EXTENSION SQLITE_ENABLE_FTS5)
if(MSVC)
    set_property(TARGET tangerine_sqlite PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(WINAMP_SDK "" CACHE PATH "Winamp SDK directory override")
set(sdk_directory "${WINAMP_SDK}")
if(NOT sdk_directory)
    set(sdk_directory "$ENV{WACUP_SDK_HOME}")
endif()
if(NOT sdk_directory)
    set(sdk_directory "${CMAKE_CURRENT_SOURCE_DIR}/SDKs/Winamp-5.666")
endif()
file(TO_CMAKE_PATH "${sdk_directory}" sdk_directory)
cmake_path(ABSOLUTE_PATH sdk_directory BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
foreach(header IN ITEMS gen_ml/ml.h gen_ml/ml_ipc_0313.h Winamp/wa_ipc.h Winamp/in2.h)
    if(NOT EXISTS "${sdk_directory}/${header}")
        message(FATAL_ERROR "Missing ${header} in ${sdk_directory}. Set WACUP_SDK_HOME or WINAMP_SDK to a Winamp SDK directory.")
    endif()
endforeach()
message(STATUS "Using Winamp SDK at ${sdk_directory}")

option(TANGERINE_SCREENSHOTS "Build the screenshot tools and imposter-navidrome" OFF)
set(WACUP_PLUGINS_DIR "" CACHE PATH "WACUP Plugins directory (empty to detect the installed copy)")
include(cmake/WacupInstall.cmake)
set(plugin_destination "${WACUP_PLUGINS_DIR}")
if(NOT plugin_destination OR (TANGERINE_SCREENSHOTS AND DEFINED ENV{WACUP_PLUGINS_DIR}))
    set(plugin_destination "$ENV{WACUP_PLUGINS_DIR}")
endif()
math(EXPR wacup_bits "${CMAKE_SIZEOF_VOID_P} * 8")
if(NOT plugin_destination)
    find_wacup_plugins(plugin_destination ${wacup_bits})
endif()

if(NOT plugin_destination)
    install(CODE "message(FATAL_ERROR \"Could not find ${wacup_bits}-bit WACUP. Set WACUP_PLUGINS_DIR to its Plugins directory.\")")
else()
    file(TO_CMAKE_PATH "${plugin_destination}" plugin_destination)
    cmake_path(ABSOLUTE_PATH plugin_destination BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
    message(STATUS "${wacup_bits}-bit WACUP plugin install destination: ${plugin_destination}")
endif()

add_custom_target(wacup_plugins ALL)

function(add_wacup_plugin target)
    add_library(${target} MODULE ${ARGN})
    set_target_properties(${target} PROPERTIES PREFIX "" DEBUG_POSTFIX "")
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_compile_definitions(${target} PRIVATE WINVER=0x0601 _WIN32_WINNT=0x0601 UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_include_directories(${target} SYSTEM PRIVATE "${sdk_directory}")
    if(MINGW)
        target_link_options(${target} PRIVATE -static -static-libgcc -static-libstdc++)
        target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic>")
    elseif(MSVC)
        set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_sources(${target} PRIVATE "$<$<CONFIG:Debug>:${CMAKE_CURRENT_SOURCE_DIR}/src/core/debug_heap.cpp>")
    endif()
    add_dependencies(wacup_plugins ${target})
    set_property(GLOBAL APPEND PROPERTY tangerine_release_plugins ${target})
    if(plugin_destination)
        install(CODE "
            include([[${CMAKE_CURRENT_SOURCE_DIR}/cmake/WacupInstall.cmake]])
            check_wacup_destination([[${plugin_destination}]] [[$<TARGET_FILE:${target}>]])")
        install(TARGETS ${target} LIBRARY DESTINATION "${plugin_destination}")
    endif()
endfunction()

add_library(tangerine_migrations STATIC src/storage/migrations.cpp src/storage/database_error.cpp)
target_include_directories(tangerine_migrations PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(tangerine_migrations PRIVATE cxx_std_17)
target_link_libraries(tangerine_migrations PUBLIC tangerine_sqlite)
include(cmake/Migrations.cmake)
embed_migrations(tangerine_migrations)

add_library(tangerine_catalog STATIC
    src/catalog/browse.cpp src/catalog/browse_sort.cpp src/catalog/collection.cpp src/catalog/year_tag.cpp
    src/catalog/jump_search.cpp src/catalog/sync.cpp src/network/server.cpp src/network/event_stream.cpp
    src/storage/store.cpp src/storage/music_libraries.cpp src/storage/connection_backup.cpp src/storage/catalog_writer.cpp)
target_include_directories(tangerine_catalog PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src" PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_features(tangerine_catalog PUBLIC cxx_std_17)
target_compile_definitions(tangerine_catalog PRIVATE WINVER=0x0601 _WIN32_WINNT=0x0601 UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(tangerine_catalog PRIVATE tangerine_migrations date::date simdjson::simdjson uriparser::uriparser winhttp crypt32 bcrypt)
if(MINGW)
    target_compile_options(tangerine_catalog PRIVATE -Wall -Wextra -Wpedantic)
elseif(MSVC)
    set_property(TARGET tangerine_catalog tangerine_migrations PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set_property(SOURCE src/resources/input.rc src/resources/plugin.rc APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/resources/resources.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/resources/tangerine.ico"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/tangerine_product.h")
file(GLOB_RECURSE navigation_icons CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/resources/navigation/*.png")
set_property(SOURCE src/resources/plugin.rc APPEND PROPERTY OBJECT_DEPENDS ${navigation_icons}
    "${CMAKE_CURRENT_SOURCE_DIR}/src/resources/about.png" "${CMAKE_CURRENT_SOURCE_DIR}/whatsnew.txt")
set(host_player_sources src/host/host_player.cpp src/host/compat/winamp-2.9x/player.cpp)
add_wacup_plugin(in_tangerinestream
    src/playback/input.cpp src/playback/progressive_input.cpp
    ${host_player_sources} src/resources/input.rc)
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    target_sources(in_tangerinestream PRIVATE src/host/input/wacup_x64.cpp)
else()
    target_sources(in_tangerinestream PRIVATE src/host/input/decoder_x86.cpp src/host/compat/winamp-2.9x/input_abi.cpp)
endif()
target_compile_definitions(in_tangerinestream PRIVATE UNICODE_INPUT_PLUGIN)
target_link_libraries(in_tangerinestream PRIVATE user32)

add_wacup_plugin(ml_tangerinestream
    src/library/about_window.cpp src/host/flight_meter.cpp
    src/wasabi/textarea.cpp src/wasabi/scrollbar.cpp src/host/text_area_skin.cpp
    src/library/plugin.cpp src/library/backup_dialog.cpp src/library/smart_playlist_dialog.cpp src/library/library_view.cpp src/library/server_icons.cpp
    src/library/jukebox_dialog.cpp
    src/library/missing_tracks.cpp
    src/library/internet_radio.cpp
    src/library/scan_window.cpp
    src/library/player_profiles.cpp
    src/library/share_window.cpp
    src/ui/skinned_tool_frame.cpp
    src/library/user_access.cpp
    src/library/ordinary_playlist.cpp
    src/library/saved_queue.cpp
    src/library/report_columns.cpp src/ui/list_scroll.cpp src/ui/touch_input.cpp src/ui/split_pane_preview.cpp src/ui/view_editor.cpp
    src/playback/playback.cpp src/media/artwork.cpp
    src/host/jump_to_file.cpp src/host/host_metadata.cpp ${host_player_sources} src/host/host_library.cpp src/host/navigation_tree.cpp
    src/host/compat/winamp-2.9x/library.cpp src/host/compat/winamp-2.9x/skin.cpp src/resources/plugin.rc)
target_compile_definitions(ml_tangerinestream PRIVATE "$<$<CONFIG:Debug>:TANGERINE_DEBUG_TIMING>")
# The 5.666 package omits the Wasabi service headers.
foreach(target IN ITEMS in_tangerinestream ml_tangerinestream)
    target_include_directories(${target} SYSTEM PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/SDKs/Winamp-5.55/Wasabi"
        "${CMAKE_CURRENT_SOURCE_DIR}/SDKs/Winamp-5.55/Agave")
endforeach()
# Keep the standalone Plush install rules out of the plug-in installation.
option(TANGERINE_PLUSH_TEST "Build and exercise the Plush software renderer" OFF)
add_subdirectory(tools/plush EXCLUDE_FROM_ALL)
add_subdirectory(src/media/credits)
target_link_libraries(ml_tangerinestream PRIVATE
    tangerine_credits tangerine_catalog date::date comctl32 comdlg32 windowscodecs ole32 gdi32 uuid uxtheme)

set(avs_preset "${CMAKE_CURRENT_SOURCE_DIR}/src/media/avs/Yellow Black And Rectangular.avs")
if(plugin_destination)
    # AVS saves edits in place. Check at install time, not at configure time.
    cmake_path(GET avs_preset FILENAME preset_name)
    install(CODE "
        if(NOT EXISTS [[${plugin_destination}/AVS/${preset_name}]])
            file(INSTALL [[${avs_preset}]] DESTINATION [[${plugin_destination}/AVS]])
        endif()" COMPONENT avs)
endif()

if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    add_subdirectory(src/host/wasabi EXCLUDE_FROM_ALL)
    add_subdirectory(tools/release EXCLUDE_FROM_ALL)
endif()

if(TANGERINE_SCREENSHOTS)
    add_subdirectory(tools/screenshots)
endif()
