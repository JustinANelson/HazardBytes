add_library(hb_view_core STATIC
    core/src/viewer.cpp
)

target_include_directories(hb_view_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)

target_link_libraries(hb_view_core PUBLIC hb_common)

if(WIN32)
    target_link_libraries(hb_view_core PUBLIC gdi32 user32)
    add_executable(hb_view WIN32 src/main_gui.cpp)
else()
    add_executable(hb_view src/main_gui.cpp)
endif()

target_link_libraries(hb_view PRIVATE hb_view_core hb_ui hb_common)
hb_apply_win32_resources(hb_view "HazardBytes View" "Fast native zero-lag image viewer & comparator")

add_executable(hb_view_tests tests/view_tests.cpp)
target_link_libraries(hb_view_tests PRIVATE hb_view_core hb_common)
add_test(NAME hb_view_tests COMMAND hb_view_tests)
