# Direct host-Vulkan pass-through for macOS MoltenVK / Vulkan guests
# (src/alchemy/darwin/vulkan/): intercepts libMoltenVK.dylib, MoltenVK.framework,
# libvulkan*.dylib and Vulkan.framework before disk lookup and calls the host
# Vulkan loader directly (alchemy-fx only).
if(ALCHEMY_VULKAN_INCLUDE)
    list(APPEND ALCHEMY_GUI_SOURCES src/alchemy/darwin/vulkan/install.cpp)
    list(APPEND ALCHEMY_GUI_INCLUDE_DIRECTORIES "${ALCHEMY_VULKAN_INCLUDE}")
    list(APPEND ALCHEMY_GUI_COMPILE_DEFINITIONS ALCHEMY_HAVE_VULKAN_HEADERS=1)

    alchemy_gui_add_framework_case(vulkan src/alchemy/darwin/vulkan/tests/vulkan_tests.cpp)

    function(alchemy_gui_vulkan_tests)
        alchemy_gui_add_unit_test(alchemy_gui_vulkan_live src/alchemy/darwin/vulkan/tests/vulkan_live_tests.cpp TIMEOUT 120)
        set_tests_properties(alchemy_gui_vulkan_live PROPERTIES SKIP_RETURN_CODE 77)
    endfunction()
    alchemy_gui_register_tests(alchemy_gui_vulkan_tests)
else()
    list(APPEND ALCHEMY_GUI_SOURCES src/alchemy/darwin/vulkan/vulkan_unavailable.cpp)
endif()
