add_library(hb_deck_core STATIC
    core/src/deck.cpp
)

target_include_directories(hb_deck_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)

target_link_libraries(hb_deck_core PUBLIC hb_common hb_net_core)

if(WIN32)
    target_link_libraries(hb_deck_core PUBLIC shell32)
    add_executable(hb_deck WIN32 src/main_gui.cpp)
else()
    add_executable(hb_deck src/main_gui.cpp)
endif()

target_link_libraries(hb_deck PRIVATE hb_deck_core hb_net_core hb_ui hb_common)
hb_apply_win32_resources(hb_deck "HazardBytes Deck" "Homelab & multi-project launcher, health checks & snippets")

add_executable(hb_deck_tests tests/deck_tests.cpp)
target_link_libraries(hb_deck_tests PRIVATE hb_deck_core hb_net_core hb_common)
add_test(NAME hb_deck_tests COMMAND hb_deck_tests)
