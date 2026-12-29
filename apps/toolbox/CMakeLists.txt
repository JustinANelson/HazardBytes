add_library(hb_toolbox_core STATIC
    core/src/downloader.cpp
    core/src/catalog.cpp
)

target_include_directories(hb_toolbox_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)

target_link_libraries(hb_toolbox_core PUBLIC hb_common)

if(WIN32)
    target_link_libraries(hb_toolbox_core PUBLIC winhttp version)
endif()

if(WIN32)
    add_executable(hb_toolbox WIN32
        src/main_gui.cpp
    )
else()
    add_executable(hb_toolbox
        src/main_gui.cpp
    )
endif()

# Links hb_sweep_core so 1-time "Quick Run" actions work instantly with zero downloads or installs.
target_link_libraries(hb_toolbox PRIVATE hb_toolbox_core hb_sweep_core hb_ui hb_common)
hb_apply_win32_resources(hb_toolbox "HazardBytes Toolbox" "Launcher, verified downloader & offline portable toolkit")

add_executable(hb_toolbox_tests
    tests/toolbox_tests.cpp
)

target_link_libraries(hb_toolbox_tests PRIVATE hb_toolbox_core hb_common)

add_test(NAME hb_toolbox_tests COMMAND hb_toolbox_tests)
