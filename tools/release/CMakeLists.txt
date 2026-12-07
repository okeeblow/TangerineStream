add_library(player_picker MODULE player_picker.cpp)
set_target_properties(player_picker PROPERTIES PREFIX "")
target_compile_features(player_picker PRIVATE cxx_std_17)
target_compile_definitions(player_picker PRIVATE UNICODE _UNICODE NOMINMAX WINVER=0x0601 _WIN32_WINNT=0x0601)
target_link_libraries(player_picker PRIVATE comctl32 advapi32 version shlwapi shell32 uxtheme)
if(MINGW)
    target_link_options(player_picker PRIVATE -static -static-libgcc -static-libstdc++ -Wl,--kill-at)
elseif(MSVC)
    set_property(TARGET player_picker PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_link_options(player_picker PRIVATE /EXPORT:BindPlayers=_BindPlayers@4 /EXPORT:AddPlayer=_AddPlayer@4
        /EXPORT:SavePlayerSelection=_SavePlayerSelection@0 /EXPORT:NextFolder=_NextFolder@8)
endif()

add_custom_target(release_payload DEPENDS wacup_plugins tangerinestream_wac player_picker)
get_property(plugins GLOBAL PROPERTY tangerine_release_plugins)
string(JOIN "\n" plugin_paths ${plugins})
string(REPLACE "," "." file_version "${TANGERINE_VERSION_TUPLE}")
file(GENERATE OUTPUT "${PROJECT_BINARY_DIR}/release-payload-$<CONFIG>.txt"
    CONTENT "${PROJECT_VERSION}\n${file_version}\n$<TARGET_FILE:player_picker>\n$<TARGET_FILE:tangerinestream_wac>\n${plugin_paths}\n")
