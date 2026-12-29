add_library(hb_convert_core STATIC
    core/src/converter.cpp
)

target_include_directories(hb_convert_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)

target_link_libraries(hb_convert_core PUBLIC hb_common)

if(WIN32)
    add_executable(hb_convert WIN32 src/main_gui.cpp)
else()
    add_executable(hb_convert src/main_gui.cpp)
endif()

target_link_libraries(hb_convert PRIVATE hb_convert_core hb_ui hb_common)
hb_apply_win32_resources(hb_convert "HazardBytes Convert" "Offline batch image resizer, compressor & EXIF stripper")

add_executable(hb_convert_tests tests/convert_tests.cpp)
target_link_libraries(hb_convert_tests PRIVATE hb_convert_core hb_common)
add_test(NAME hb_convert_tests COMMAND hb_convert_tests)
