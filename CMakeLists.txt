cmake_minimum_required(VERSION 3.21)
project(RiceportWindowManager LANGUAGES CXX)

find_package(Qt6 6.11 REQUIRED COMPONENTS Core Gui)

add_library(riceport-window-layout STATIC src/tiling_layout.cpp)
add_library(Riceport::WindowLayout ALIAS riceport-window-layout)
target_compile_features(riceport-window-layout PUBLIC cxx_std_20)
target_include_directories(riceport-window-layout PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(riceport-window-layout PUBLIC Qt6::Core)

add_library(riceport-window-manager STATIC src/dim_plan.cpp src/window_snap.cpp)
add_library(Riceport::WindowManager ALIAS riceport-window-manager)
target_compile_features(riceport-window-manager PUBLIC cxx_std_20)
target_include_directories(riceport-window-manager PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(riceport-window-manager PUBLIC Riceport::WindowLayout Qt6::Gui)

option(RICEPORT_WINDOW_MANAGER_TESTS "Build the window layout tests" ${PROJECT_IS_TOP_LEVEL})
if (RICEPORT_WINDOW_MANAGER_TESTS)
    enable_testing()
    find_package(Qt6 6.11 REQUIRED COMPONENTS Test)
    foreach(test_name IN ITEMS tiling_layout_test dwindle_fuzz_test dim_plan_test window_snap_test tile_state_test scratchpad_phase_test)
        add_executable(${test_name} "test/${test_name}.cpp")
        set_target_properties(${test_name} PROPERTIES
            AUTOMOC ON
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
        )
        target_link_libraries(${test_name} PRIVATE Riceport::WindowManager Qt6::Test)
        add_test(NAME ${test_name} COMMAND ${test_name})
    endforeach()
endif()

if (WIN32)
    add_executable(riceport-wm WIN32 app/main.cpp app/hub.cpp app/pipes.cpp app/supervisor.cpp)
    target_compile_features(riceport-wm PRIVATE cxx_std_20)
    target_compile_definitions(riceport-wm PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(riceport-wm PRIVATE advapi32 shell32)
endif()
