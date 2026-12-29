cmake_minimum_required(VERSION 3.22)
project(HazardBytes VERSION 0.1.0 LANGUAGES C CXX)

set(HB_VERSION_STRING "0.1.0-alpha.4")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(HB_PORTABLE_STATIC "Link runtime libraries statically for zero-dependency portable Windows executables" ON)

if(MINGW AND HB_PORTABLE_STATIC)
    add_link_options(-static -static-libgcc -static-libstdc++)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        add_compile_options(-ffunction-sections -fdata-sections)
        add_link_options(-s -Wl,--gc-sections)
    endif()
endif()

enable_testing()

add_subdirectory(libs/hb_common)
add_subdirectory(libs/hb_ui)
add_subdirectory(apps/sweep)
add_subdirectory(apps/toolbox)
add_subdirectory(apps/pdf_reader)
add_subdirectory(apps/convert)
add_subdirectory(apps/calc)
add_subdirectory(apps/pad)
add_subdirectory(apps/drop)
