include(FetchContent)

FetchContent_Declare(
    pdfium
    URL https://github.com/bblanchon/pdfium-binaries/releases/download/chromium/8230/pdfium-win-x64.tgz
    URL_HASH SHA256=87e9e231c61305fb571cd18e2fa19f9d95a2f3604bd2214a82153da9bfaebdfa
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(pdfium)

add_library(hb_pdf_core STATIC
    core/src/document.cpp
    core/src/annotations.cpp
    core/src/links.cpp
    core/src/render_queue.cpp
    core/src/recovery.cpp
)

target_include_directories(hb_pdf_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
    ${pdfium_SOURCE_DIR}/include
)

target_link_libraries(hb_pdf_core PUBLIC hb_common)

if(WIN32)
    target_link_libraries(hb_pdf_core PUBLIC "${pdfium_SOURCE_DIR}/bin/pdfium.dll")
endif()

if(WIN32)
    add_executable(hb_pdf WIN32
        src/main_gui.cpp
    )
else()
    add_executable(hb_pdf
        src/main_gui.cpp
    )
endif()

target_link_libraries(hb_pdf PRIVATE hb_pdf_core hb_ui hb_common)
hb_apply_win32_resources(hb_pdf "HazardBytes PDF" "Construction-document PDF viewer & markup tool")

add_executable(hb_pdf_tests
    tests/pdf_core_tests.cpp
    tests/annotation_tests.cpp
)

target_link_libraries(hb_pdf_tests PRIVATE hb_pdf_core hb_common)

add_test(NAME hb_pdf_tests COMMAND hb_pdf_tests)

if(WIN32)
    add_custom_command(TARGET hb_pdf POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${pdfium_SOURCE_DIR}/bin/pdfium.dll"
            "$<TARGET_FILE_DIR:hb_pdf>/pdfium.dll"
        COMMENT "Copying pdfium.dll next to hb_pdf.exe"
    )
    add_custom_command(TARGET hb_pdf_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${pdfium_SOURCE_DIR}/bin/pdfium.dll"
            "$<TARGET_FILE_DIR:hb_pdf_tests>/pdfium.dll"
        COMMENT "Copying pdfium.dll next to hb_pdf_tests.exe"
    )
endif()
