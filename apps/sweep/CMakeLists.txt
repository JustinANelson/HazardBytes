add_library(hb_sweep_core STATIC
    core/src/tree.cpp
    core/src/scanner.cpp
    core/src/ntfs_mft.cpp
    core/src/treemap.cpp
    core/src/analysis.cpp
    core/src/cleanup.cpp
    core/src/triage.cpp
    core/src/startup.cpp
)

target_include_directories(hb_sweep_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)

target_link_libraries(hb_sweep_core PUBLIC hb_common)

if(WIN32)
    target_link_libraries(hb_sweep_core PUBLIC shell32 wintrust crypt32 advapi32)
endif()

add_executable(hb_sweep_cli
    src/main_cli.cpp
)

target_link_libraries(hb_sweep_cli PRIVATE hb_sweep_core hb_common)
hb_apply_win32_resources(hb_sweep_cli "HazardBytes Sweep CLI" "Command-line disk analyzer, cleanup & startup auditor")

if(WIN32)
    add_executable(hb_sweep WIN32
        src/main_gui.cpp
    )
else()
    add_executable(hb_sweep
        src/main_gui.cpp
    )
endif()

target_link_libraries(hb_sweep PRIVATE hb_sweep_core hb_ui hb_common)
hb_apply_win32_resources(hb_sweep "HazardBytes Sweep" "Fast disk analyzer, safe cleanup & startup auditor")

add_executable(hb_sweep_tests
    tests/disk_core_tests.cpp
)

target_link_libraries(hb_sweep_tests PRIVATE hb_sweep_core hb_common)

add_test(NAME hb_sweep_tests COMMAND hb_sweep_tests)
