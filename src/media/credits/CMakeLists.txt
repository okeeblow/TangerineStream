add_library(tangerine_credits STATIC title.cpp flight.cpp cockpit.cpp console.cpp exhaust.cpp)
target_compile_features(tangerine_credits PUBLIC cxx_std_17)
target_link_libraries(tangerine_credits PUBLIC plush::plush)
if(MSVC)
    set_property(TARGET plush tangerine_credits PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
elseif(MINGW)
    target_compile_options(tangerine_credits PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(NOT TANGERINE_PLUSH_TEST)
    return()
endif()

add_executable(plush-render-test render_test.c)
target_compile_features(plush-render-test PRIVATE c_std_11)
target_link_libraries(plush-render-test PRIVATE plush::plush)

add_executable(credits-haze-test haze_test.cpp)
target_compile_features(credits-haze-test PRIVATE cxx_std_17)
add_executable(credits-exhaust-test exhaust_test.cpp)
target_compile_features(credits-exhaust-test PRIVATE cxx_std_17)
target_link_libraries(credits-exhaust-test PRIVATE tangerine_credits)
add_executable(credits-flight-test flight_test.cpp)
target_link_libraries(credits-flight-test PRIVATE tangerine_credits)

if(MSVC)
    set_property(TARGET plush-render-test credits-haze-test credits-exhaust-test credits-flight-test PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
elseif(MINGW)
    target_link_options(plush-render-test PRIVATE -static)
    target_link_options(credits-haze-test PRIVATE -static)
    target_link_options(credits-exhaust-test PRIVATE -static)
    target_link_options(credits-flight-test PRIVATE -static)
endif()

set(models "${PROJECT_SOURCE_DIR}/tools/plush/tests/models")
add_custom_target(check-plush
    COMMAND plush-render-test "${models}/triangle.3ds" "${models}/palette.pcx"
    COMMAND credits-haze-test
    COMMAND credits-exhaust-test
    COMMAND credits-flight-test
    DEPENDS plush-render-test credits-haze-test credits-exhaust-test credits-flight-test VERBATIM)
