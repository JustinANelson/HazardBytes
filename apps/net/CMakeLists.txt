add_library(hb_net_core STATIC
    core/src/net.cpp
)

target_include_directories(hb_net_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)

target_link_libraries(hb_net_core PUBLIC hb_common)

if(WIN32)
    target_link_libraries(hb_net_core PUBLIC ws2_32 iphlpapi)
    add_executable(hb_net WIN32 src/main_gui.cpp)
else()
    add_executable(hb_net src/main_gui.cpp)
endif()

target_link_libraries(hb_net PRIVATE hb_net_core hb_ui hb_common)
hb_apply_win32_resources(hb_net "HazardBytes Net" "Offline LAN scanner, port probe, ping monitor & active connections")

add_executable(hb_net_tests tests/net_tests.cpp)
target_link_libraries(hb_net_tests PRIVATE hb_net_core hb_common)
add_test(NAME hb_net_tests COMMAND hb_net_tests)
