add_library(hb_capture_core STATIC
    core/src/capture.cpp
)

target_include_directories(hb_capture_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)

target_link_libraries(hb_capture_core PUBLIC hb_common)

if(WIN32)
    target_link_libraries(hb_capture_core PUBLIC gdi32 user32)
    add_executable(hb_capture WIN32 src/main_gui.cpp)
else()
    add_executable(hb_capture src/main_gui.cpp)
endif()

target_link_libraries(hb_capture PRIVATE hb_capture_core hb_ui hb_common)
hb_apply_win32_resources(hb_capture "HazardBytes Capture" "Fast offline screenshot snip, annotate & redact tool")

add_executable(hb_capture_tests tests/capture_tests.cpp)
target_link_libraries(hb_capture_tests PRIVATE hb_capture_core hb_common)
add_test(NAME hb_capture_tests COMMAND hb_capture_tests)
