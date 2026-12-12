# CoreML (src/alchemy/darwin/coreml/): see its README. See
# cmake/AlchemyDarwin.cmake for the fragment pattern.
list(APPEND ALCHEMY_GUI_SOURCES
    src/alchemy/darwin/coreml/install.cpp
    src/alchemy/darwin/coreml/inference.cpp)
alchemy_gui_add_framework_case(coreml src/alchemy/darwin/coreml/tests/coreml_tests.cpp)
function(alchemy_gui_coreml_inference_tests)
    alchemy_gui_add_unit_test(alchemy_gui_coreml_inference src/alchemy/darwin/coreml/tests/inference_tests.cpp)
endfunction()
alchemy_gui_register_tests(alchemy_gui_coreml_inference_tests)
