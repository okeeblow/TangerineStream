# Adapted from erysdren's Plush CMake package.
cmake_minimum_required(VERSION 3.21)
project(plush VERSION 1.2.0 DESCRIPTION "Portable 8-bit software renderer" LANGUAGES C)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(CheckLibraryExists)

add_library(plush STATIC
    cam.c clip.c light.c make.c mat.c math.c obj.c
    pf_ptex.c pf_solid.c pf_tex.c pf_trans.c plush.c
    read_3ds.c read_cob.c read_jaw.c read_obj.c read_pcx.c
    resource.c scene.c render.c spline.c text.c)
add_library(plush::plush ALIAS plush)
target_include_directories(plush PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")

set(PLUSH_MAX_LIGHTS 32 CACHE STRING "Maximum lights per render pass")
set(PLUSH_MAX_TRIANGLES 16384 CACHE STRING "Maximum triangles per render pass")
target_compile_definitions(plush PUBLIC
    PL_MAX_LIGHTS=${PLUSH_MAX_LIGHTS} PL_MAX_TRIANGLES=${PLUSH_MAX_TRIANGLES})

check_library_exists(m sqrt "" PLUSH_HAS_LIBM)
if(PLUSH_HAS_LIBM)
    target_link_libraries(plush PUBLIC m)
    set(PLUSH_MATH_LIBS "-lm")
endif()

if(PROJECT_IS_TOP_LEVEL)
    include(CTest)
    if(BUILD_TESTING)
        foreach(check IN ITEMS smoke readers loaders golden render scene)
            add_executable(plush-${check} tests/${check}.c)
            target_link_libraries(plush-${check} PRIVATE plush::plush)
            set(args)
            if(check STREQUAL "render")
                set(args tests/models/triangle.3ds tests/models/palette.pcx)
            endif()
            add_test(NAME ${check} COMMAND plush-${check} ${args})
            set_tests_properties(${check} PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
        endforeach()
    endif()
endif()

set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/plush")
file(RELATIVE_PATH PLUSH_PC_PREFIX "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig" "${CMAKE_INSTALL_PREFIX}")
foreach(dir IN ITEMS INCLUDEDIR LIBDIR)
    if(IS_ABSOLUTE "${CMAKE_INSTALL_${dir}}")
        set(PLUSH_PC_${dir} "${CMAKE_INSTALL_${dir}}")
    else()
        set(PLUSH_PC_${dir} "\${prefix}/${CMAKE_INSTALL_${dir}}")
    endif()
endforeach()
configure_file(cmake/plush.pc.in plush.pc @ONLY)
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/plush-config-version.cmake"
    COMPATIBILITY SameMajorVersion)
install(TARGETS plush EXPORT plush-targets ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(EXPORT plush-targets NAMESPACE plush:: FILE plush-config.cmake DESTINATION "${package_dir}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/plush-config-version.cmake" DESTINATION "${package_dir}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/plush.pc" DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
install(FILES plush.h pl_conf.h pl_defs.h pl_types.h pl_scene.h resource.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES plush/plush.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/plush")
