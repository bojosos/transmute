# Vision (src/alchemy/darwin/vision/): see its README. See
# cmake/AlchemyDarwin.cmake for the fragment pattern.
list(APPEND ALCHEMY_GUI_SOURCES
    src/alchemy/darwin/vision/install.cpp
    src/alchemy/darwin/vision/segmentation.cpp)
# The host GUI source glob picks up win32/gui/ocr.cpp. The default host is
# selected just after the Darwin fragments on a clean configure.
if(WIN32 AND MSVC AND (NOT DEFINED ALCHEMY_HOST OR ALCHEMY_HOST STREQUAL "win32"))
    list(APPEND ALCHEMY_GUI_LINK_LIBRARIES windowsapp)
    set_source_files_properties(src/alchemy/darwin/vision/install.cpp src/alchemy/host/win32/gui/ocr.cpp
        src/alchemy/darwin/vision/tests/analysis_tests.cpp
        PROPERTIES COMPILE_DEFINITIONS ALCHEMY_WINRT_OCR=1)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
        # C++/WinRT uses _InterlockedCompareExchange128 for factory cleanup.
        set_property(SOURCE src/alchemy/host/win32/gui/ocr.cpp APPEND PROPERTY COMPILE_OPTIONS /clang:-mcx16)
    endif()
endif()
alchemy_gui_add_framework_case(vision src/alchemy/darwin/vision/tests/vision_tests.cpp)
function(alchemy_gui_vision_analysis_tests)
    alchemy_gui_add_unit_test(alchemy_gui_vision_analysis src/alchemy/darwin/vision/tests/analysis_tests.cpp)
endfunction()
alchemy_gui_register_tests(alchemy_gui_vision_analysis_tests)
