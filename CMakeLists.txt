cmake_minimum_required(VERSION 3.21)
project(RiceportWindowManager LANGUAGES CXX)

find_package(Qt6 6.11 REQUIRED COMPONENTS Core)

add_library(riceport-window-layout STATIC src/tiling_layout.cpp)
add_library(Riceport::WindowLayout ALIAS riceport-window-layout)
target_compile_features(riceport-window-layout PUBLIC cxx_std_20)
target_include_directories(riceport-window-layout PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(riceport-window-layout PUBLIC Qt6::Core)

option(RICEPORT_WINDOW_MANAGER_TESTS "Build the window layout tests" ${PROJECT_IS_TOP_LEVEL})
if (RICEPORT_WINDOW_MANAGER_TESTS)
    enable_testing()
    find_package(Qt6 6.11 REQUIRED COMPONENTS Test)
    foreach(test_name IN ITEMS tiling_layout_test dwindle_fuzz_test)
        add_executable(${test_name} "test/${test_name}.cpp")
        set_target_properties(${test_name} PROPERTIES
            AUTOMOC ON
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
        )
        target_link_libraries(${test_name} PRIVATE Riceport::WindowLayout Qt6::Test)
        add_test(NAME ${test_name} COMMAND ${test_name})
    endforeach()
endif()
