# Tests that need only Qt (no KWin), so they can also be built on their own:
#   cmake -S tests -B build-tests && cmake --build build-tests && ctest --test-dir build-tests
cmake_minimum_required(VERSION 3.16)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(xorcursor-tests LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    enable_testing()
endif()

find_package(Qt6 REQUIRED COMPONENTS Gui Widgets OpenGL Test)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOUIC_SEARCH_PATHS ${CMAKE_CURRENT_SOURCE_DIR}/../src/kcm)

function(xorcursor_add_test name)
    add_executable(${name} ${name}.cpp)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
    # The same strictness KDE's build settings apply, so both build modes agree.
    target_compile_definitions(${name} PRIVATE
        QT_NO_CAST_FROM_ASCII QT_NO_CAST_TO_ASCII QT_NO_KEYWORDS
        XORCURSOR_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../src")
    target_link_libraries(${name} PRIVATE ${ARGN} Qt6::Test)
    add_test(NAME ${name} COMMAND ${name})
    # Report a skipped test (missing GL context or validator) as skipped, not passed.
    set_tests_properties(${name} PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP +:")
endfunction()

xorcursor_add_test(tst_cursormask Qt6::Gui)
xorcursor_add_test(tst_settings Qt6::Widgets)
xorcursor_add_test(tst_shadervalidation Qt6::Gui)
xorcursor_add_test(tst_shaderrender Qt6::Gui Qt6::OpenGL)
set_tests_properties(tst_cursormask tst_settings PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
