add_library(hb_calc_core STATIC core/src/calc.cpp)
target_include_directories(hb_calc_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/core/include)
target_link_libraries(hb_calc_core PUBLIC hb_common)

if(WIN32)
    add_executable(hb_calc WIN32 src/main_gui.cpp)
else()
    add_executable(hb_calc src/main_gui.cpp)
endif()
target_link_libraries(hb_calc PRIVATE hb_calc_core hb_ui hb_common)

add_executable(hb_calc_tests tests/calc_tests.cpp)
target_link_libraries(hb_calc_tests PRIVATE hb_calc_core hb_common)
add_test(NAME hb_calc_tests COMMAND hb_calc_tests)
