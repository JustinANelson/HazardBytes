add_library(hb_log_core STATIC
    core/src/log_reader.cpp
)

target_include_directories(hb_log_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)

target_link_libraries(hb_log_core PUBLIC hb_common)

if(WIN32)
    add_executable(hb_log WIN32 src/main_gui.cpp)
else()
    add_executable(hb_log src/main_gui.cpp)
endif()

target_link_libraries(hb_log PRIVATE hb_log_core hb_ui hb_common)
hb_apply_win32_resources(hb_log "HazardBytes Log" "Multi-GB log viewer, live tail, filter & JSON inspector")

add_executable(hb_log_tests tests/log_tests.cpp)
target_link_libraries(hb_log_tests PRIVATE hb_log_core hb_common)
add_test(NAME hb_log_tests COMMAND hb_log_tests)
