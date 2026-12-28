add_library(hb_common STATIC
    src/portable.cpp
    src/hash.cpp
)

target_include_directories(hb_common PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(DEFINED HB_VERSION_STRING)
    target_compile_definitions(hb_common PUBLIC HB_VERSION_STRING="${HB_VERSION_STRING}")
endif()
