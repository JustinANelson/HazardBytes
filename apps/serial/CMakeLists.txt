add_library(hb_serial_core STATIC
    core/src/serial.cpp
)

target_include_directories(hb_serial_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)

target_link_libraries(hb_serial_core PUBLIC hb_common)

if(WIN32)
    target_link_libraries(hb_serial_core PUBLIC setupapi advapi32)
    add_executable(hb_serial WIN32 src/main_gui.cpp)
else()
    add_executable(hb_serial src/main_gui.cpp)
endif()

target_link_libraries(hb_serial PRIVATE hb_serial_core hb_ui hb_common)
hb_apply_win32_resources(hb_serial "HazardBytes Serial" "Modern auto-reconnecting serial / COM port console")

add_executable(hb_serial_tests tests/serial_tests.cpp)
target_link_libraries(hb_serial_tests PRIVATE hb_serial_core hb_common)
add_test(NAME hb_serial_tests COMMAND hb_serial_tests)
