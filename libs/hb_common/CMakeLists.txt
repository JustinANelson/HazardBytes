add_library(hb_common STATIC
    src/portable.cpp
    src/hash.cpp
)

target_include_directories(hb_common PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
