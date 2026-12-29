include(FetchContent)

FetchContent_Declare(
    stb
    GIT_REPOSITORY https://github.com/nothings/stb.git
    GIT_TAG master
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(stb)

add_library(hb_common STATIC
    src/portable.cpp
    src/hash.cpp
    src/image_io.cpp
    src/prefs.cpp
)

target_include_directories(hb_common PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${stb_SOURCE_DIR}
)

if(DEFINED HB_VERSION_STRING)
    target_compile_definitions(hb_common PUBLIC HB_VERSION_STRING="${HB_VERSION_STRING}")
endif()
