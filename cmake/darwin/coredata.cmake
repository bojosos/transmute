# CoreData (src/alchemy/darwin/coredata/): see its README. See
# cmake/AlchemyDarwin.cmake for the fragment pattern.
enable_language(C)

add_library(alchemy_host_sqlite STATIC "${PROJECT_SOURCE_DIR}/third_party/sqlite/sqlite3.c")
set_target_properties(alchemy_host_sqlite PROPERTIES C_STANDARD 11 FOLDER third_party)
target_include_directories(alchemy_host_sqlite PUBLIC "${PROJECT_SOURCE_DIR}/third_party/sqlite")
target_compile_definitions(alchemy_host_sqlite PRIVATE SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION=1)
if(MSVC)
    target_compile_options(alchemy_host_sqlite PRIVATE /W0 /utf-8)
else()
    target_compile_options(alchemy_host_sqlite PRIVATE -w)
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(alchemy_host_sqlite PUBLIC pthread dl)
endif()

list(APPEND ALCHEMY_GUI_SOURCES
    src/alchemy/darwin/coredata/sqlite_store.cpp
    src/alchemy/darwin/coredata/install.cpp)
list(APPEND ALCHEMY_GUI_LINK_LIBRARIES alchemy_host_sqlite)
alchemy_gui_add_framework_case(coredata src/alchemy/darwin/coredata/tests/coredata_tests.cpp)
