set(wasabi_sdk "${PROJECT_SOURCE_DIR}/SDKs/Winamp3-build488/studio")
set(sdk_sources "${wasabi_sdk}/bfc/rootwnd.cpp"
    "${wasabi_sdk}/studio/services/servicei.cpp" "${wasabi_sdk}/studio/services/svc_wndcreate.cpp"
    "${wasabi_sdk}/studio/services/svc_xmlprov.cpp" "${wasabi_sdk}/studio/syscb.cpp"
    "${wasabi_sdk}/common/wndcb.cpp")
set_property(SOURCE sampler.rc PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/skin.xml" "${CMAKE_CURRENT_SOURCE_DIR}/thinger.png"
    "${CMAKE_CURRENT_SOURCE_DIR}/thinger-normal.xml" "${CMAKE_CURRENT_SOURCE_DIR}/thinger-fullsize.xml")
add_library(tangerinestream_wac MODULE component.cpp catalog.cpp profiles.cpp library_sources.cpp setup.cpp thinger.cpp sampler.rc
    "${PROJECT_SOURCE_DIR}/src/network/server.cpp" "${PROJECT_SOURCE_DIR}/src/storage/store.cpp" ${sdk_sources})
set_target_properties(tangerinestream_wac PROPERTIES
    PREFIX "" OUTPUT_NAME "tangerinestream" SUFFIX ".wac"
    LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
target_compile_features(tangerinestream_wac PRIVATE cxx_std_17)
target_compile_definitions(tangerinestream_wac PRIVATE WINVER=0x0601 _WIN32_WINNT=0x0601 NOMINMAX)
target_include_directories(tangerinestream_wac PRIVATE
    "${PROJECT_SOURCE_DIR}/src" "${PROJECT_BINARY_DIR}/generated"
    "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}")
target_include_directories(tangerinestream_wac SYSTEM PRIVATE "${wasabi_sdk}")
target_link_libraries(tangerinestream_wac PRIVATE
    simdjson::simdjson uriparser::uriparser tangerine_migrations winhttp crypt32 bcrypt ole32 advapi32 comctl32 gdi32)

# The build 488 SDK predates C++17.
set_property(SOURCE component.cpp library_sources.cpp setup.cpp thinger.cpp ${sdk_sources} APPEND PROPERTY COMPILE_DEFINITIONS WASABIDLLEXPORT=)
if(MINGW)
    set_property(SOURCE component.cpp library_sources.cpp setup.cpp thinger.cpp ${sdk_sources} APPEND PROPERTY COMPILE_OPTIONS -fpermissive -fno-operator-names)
    target_link_options(tangerinestream_wac PRIVATE -static -static-libgcc -static-libstdc++)
elseif(MSVC)
    set_property(TARGET tangerinestream_wac PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
