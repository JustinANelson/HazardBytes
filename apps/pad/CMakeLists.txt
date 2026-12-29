add_library(hb_pad_core STATIC core/src/pad.cpp)
target_include_directories(hb_pad_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/core/include)
target_link_libraries(hb_pad_core PUBLIC hb_common)

if(WIN32)
    add_executable(hb_pad WIN32 src/main_gui.cpp)
else()
    add_executable(hb_pad src/main_gui.cpp)
endif()
target_link_libraries(hb_pad PRIVATE hb_pad_core hb_ui hb_common)

add_executable(hb_pad_tests tests/pad_tests.cpp)
target_link_libraries(hb_pad_tests PRIVATE hb_pad_core hb_common)
add_test(NAME hb_pad_tests COMMAND hb_pad_tests)
