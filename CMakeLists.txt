cmake_minimum_required(VERSION 3.21)
project(RiceportWindowManager LANGUAGES C CXX)

if (MSVC)
    add_compile_options($<$<CONFIG:Release>:/Zi>)
    add_link_options($<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.11 REQUIRED COMPONENTS Core Gui Network CorePrivate)

add_library(riceport-window-layout STATIC src/tiling_layout.cpp src/focus_model.cpp)
add_library(Riceport::WindowLayout ALIAS riceport-window-layout)
target_compile_features(riceport-window-layout PUBLIC cxx_std_20)
target_include_directories(riceport-window-layout PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(riceport-window-layout PUBLIC Qt6::Core)

if (WIN32)
    set(RICEPORT_HELPER_TASK_PREFIX "Riceport" CACHE STRING "Prefix of the scheduled task that starts the elevated window helper")

    add_library(riceport-window-platform STATIC src/util.cpp src/key_input.cpp src/keyboard_hook.cpp src/key_names.cpp src/startup.cpp src/shell_bridge.cpp src/tray_menu_link.cpp src/elevated_helper/client.cpp)
    add_library(Riceport::WindowPlatform ALIAS riceport-window-platform)
    target_compile_features(riceport-window-platform PUBLIC cxx_std_20)
    target_include_directories(riceport-window-platform PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(riceport-window-platform
        PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN
        PRIVATE RICEPORT_HELPER_TASK_PREFIX="${RICEPORT_HELPER_TASK_PREFIX}"
    )
    target_link_libraries(riceport-window-platform PUBLIC Qt6::Gui PRIVATE advapi32 user32 shell32 dwmapi ole32)

    add_executable(riceport-window-helper WIN32 src/elevated_helper/helper_main.cpp)
    set_target_properties(riceport-window-helper PROPERTIES OUTPUT_NAME qs-window-helper)
    target_compile_features(riceport-window-helper PRIVATE cxx_std_20)
    target_compile_definitions(riceport-window-helper PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(riceport-window-helper PRIVATE advapi32 user32 ole32 dwmapi)

    add_library(riceport-window-park SHARED src/park_hook/park_hook.cpp)
    set_target_properties(riceport-window-park PROPERTIES OUTPUT_NAME qs-window-park)
    string(TOLOWER "${CMAKE_C_COMPILER_ARCHITECTURE_ID}" riceport_arch)
    if (riceport_arch STREQUAL "x64")
        target_sources(riceport-window-park PRIVATE
            src/park_hook/minhook/src/buffer.c
            src/park_hook/minhook/src/hook.c
            src/park_hook/minhook/src/trampoline.c
            src/park_hook/minhook/src/hde/hde64.c
        )
        target_include_directories(riceport-window-park PRIVATE src/park_hook/minhook/include)
        target_compile_definitions(riceport-window-park PRIVATE QS_PARK_HAS_MINHOOK)
    endif()
    target_compile_definitions(riceport-window-park PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(riceport-window-park PRIVATE user32 advapi32 comctl32)

    if (riceport_arch STREQUAL "x64")
        add_library(riceport-dwm-clip SHARED
            src/dwm_clip/clip_dll.cpp
            src/dwm_clip/backdrop.cpp
            src/park_hook/minhook/src/buffer.c
            src/park_hook/minhook/src/hook.c
            src/park_hook/minhook/src/trampoline.c
            src/park_hook/minhook/src/hde/hde64.c
        )
        set_target_properties(riceport-dwm-clip PROPERTIES OUTPUT_NAME qs-dwm-clip)
        target_include_directories(riceport-dwm-clip PRIVATE
            src/park_hook/minhook/include src/park_hook/minhook/src/hde)
        target_compile_definitions(riceport-dwm-clip PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(riceport-dwm-clip PRIVATE user32 advapi32 dwmapi windowsapp dxguid)
        target_compile_features(riceport-dwm-clip PRIVATE cxx_std_20)

        add_executable(riceport-dwm-clip-host
            src/dwm_clip/clip_host.cpp src/dwm_clip/symbols.cpp src/park_hook/minhook/src/hde/hde64.c)
        set_target_properties(riceport-dwm-clip-host PROPERTIES OUTPUT_NAME qs-dwm-clip-host)
        target_include_directories(riceport-dwm-clip-host PRIVATE src/park_hook/minhook/src/hde)
        target_compile_definitions(riceport-dwm-clip-host PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(riceport-dwm-clip-host PRIVATE dbghelp winhttp advapi32 shell32 ole32)

        add_executable(riceport-dwm-clip-geometry-test src/dwm_clip/geometry_test.cpp)
        target_compile_definitions(riceport-dwm-clip-geometry-test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    endif()
endif()

if (WIN32)
    add_library(riceport-ipc STATIC runtime/pipes.cpp)
    target_compile_features(riceport-ipc PUBLIC cxx_std_20)
    target_compile_definitions(riceport-ipc PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(riceport-ipc PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/runtime")
    target_link_libraries(riceport-ipc PUBLIC advapi32)

    add_library(riceport-runtime STATIC runtime/runtime.cpp runtime/profile.cpp runtime/file_engine.cpp runtime/hardware.cpp)
    add_library(Riceport::Runtime ALIAS riceport-runtime)
    target_compile_features(riceport-runtime PUBLIC cxx_std_20)
    target_compile_definitions(riceport-runtime PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(riceport-runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/runtime")
    target_link_libraries(riceport-runtime PUBLIC Qt6::Core riceport-ipc PRIVATE Qt6::CorePrivate advapi32 dxgi iphlpapi pdh psapi)

    add_library(riceport-state STATIC runtime/state_channel.cpp)
    add_library(Riceport::State ALIAS riceport-state)
    target_compile_features(riceport-state PUBLIC cxx_std_20)
    target_compile_definitions(riceport-state PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(riceport-state PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/runtime")
    target_link_libraries(riceport-state PUBLIC Qt6::Core Qt6::Network PRIVATE riceport-ipc)

    file(GLOB riceport_lua_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua/*.c")
    add_library(riceport-lua STATIC ${riceport_lua_sources})
    target_include_directories(riceport-lua PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua")
    set_target_properties(riceport-lua PROPERTIES LINKER_LANGUAGE C)
    if (MSVC)
        target_compile_options(riceport-lua PRIVATE /W0)
    endif()
endif()

add_library(riceport-window-manager STATIC src/dim_plan.cpp src/hypr_animation_styles.cpp src/hypr_animations.cpp src/hypr_window_rules.cpp src/hypr_workspace_rules.cpp src/layer_plan.cpp src/linux_class.cpp src/touchpad_swipe.cpp src/window_snap.cpp)
add_library(Riceport::WindowManager ALIAS riceport-window-manager)
target_compile_features(riceport-window-manager PUBLIC cxx_std_20)
target_include_directories(riceport-window-manager PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(riceport-window-manager PUBLIC Riceport::WindowLayout Qt6::Gui)
if (WIN32)
    target_sources(riceport-window-manager PRIVATE
        src/desktop_slide.cpp
        src/desktop_trimmer.cpp
        src/dispatcher.cpp
        src/mouse_hook.cpp
        src/panel_stack.cpp
        src/settings_table.cpp
        src/touchpad_driver.cpp
        src/touchpad_reader.cpp
        src/state_link.cpp
        src/hypr_model.cpp
        src/hypr_animations_lua.cpp
        src/hypr_options.cpp
        src/hypr_blur.cpp
        src/slide_backdrop.cpp
        src/blurred_wallpaper.cpp
        src/slide_shades.cpp
        src/slide_stage.cpp
        src/black_box.cpp
        src/blur_layer.cpp
        src/blur_sources.cpp
        src/panel_behind.cpp
        src/drag_stage.cpp
        src/hypr_binds.cpp
        src/lua_config.cpp
        src/bind_table.cpp
        src/key_binds.cpp
        src/dwindle_scene.cpp
        src/focus_on_activate.cpp
        src/focus_shadow.cpp
        src/inactive_dim.cpp
        src/kill_mode.cpp
        src/leave_watch.cpp
        src/live_capture.cpp
        src/park_hook_host.cpp
        src/scratchpad.cpp
        src/super_drag.cpp
        src/tiling.cpp
        src/touchpad_move.cpp
        src/virtual_desktops.cpp
        src/window_decorations.cpp
        src/window_manager.cpp
        src/window_motion.cpp
        src/window_rules.cpp
        src/window_tracker.cpp
    )
    target_link_libraries(riceport-window-manager
        PUBLIC Riceport::WindowPlatform Riceport::Runtime
        PRIVATE riceport-lua user32 hid shell32 dwmapi dcomp d2d1 dxguid d3d11 dxgi gdi32 advapi32 ole32 oleaut32 uuid pdh propsys windowsapp
    )
endif()

option(RICEPORT_WINDOW_MANAGER_TESTS "Build the window layout tests" ${PROJECT_IS_TOP_LEVEL})
if (RICEPORT_WINDOW_MANAGER_TESTS)
    enable_testing()
    find_package(Qt6 6.11 REQUIRED COMPONENTS Test)
    foreach(test_name IN ITEMS black_box_test focus_model_test tiling_layout_test dwindle_fuzz_test dim_plan_test window_snap_test tile_state_test scratchpad_phase_test touchpad_swipe_test layer_plan_test hypr_window_rules_test hypr_animation_styles_test)
        add_executable(${test_name} "test/${test_name}.cpp")
        set_target_properties(${test_name} PROPERTIES
            AUTOMOC ON
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
        )
        target_link_libraries(${test_name} PRIVATE Riceport::WindowManager Qt6::Test)
        add_test(NAME ${test_name} COMMAND ${test_name})
    endforeach()
    if (WIN32)
        add_executable(runtime_test test/runtime_test.cpp)
        set_target_properties(runtime_test PROPERTIES AUTOMOC ON RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        target_link_libraries(runtime_test PRIVATE Riceport::Runtime Qt6::Test)
        add_test(NAME runtime_test COMMAND runtime_test)

        add_executable(state_channel_test test/state_channel_test.cpp)
        set_target_properties(state_channel_test PROPERTIES AUTOMOC ON RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        target_link_libraries(state_channel_test PRIVATE Riceport::State Qt6::Test)
        add_test(NAME state_channel_test COMMAND state_channel_test)

        add_executable(hypr_binds_test test/hypr_binds_test.cpp)
        set_target_properties(hypr_binds_test PROPERTIES AUTOMOC ON RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        target_link_libraries(hypr_binds_test PRIVATE Riceport::WindowManager Qt6::Test)
        add_test(NAME hypr_binds_test COMMAND hypr_binds_test)

        add_executable(hypr_animations_test test/hypr_animations_test.cpp)
        set_target_properties(hypr_animations_test PROPERTIES AUTOMOC ON RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        target_compile_definitions(hypr_animations_test PRIVATE RICEPORT_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/test/data")
        target_link_libraries(hypr_animations_test PRIVATE Riceport::WindowManager riceport-lua Qt6::Test)
        add_test(NAME hypr_animations_test COMMAND hypr_animations_test)

        add_executable(bind_table_test test/bind_table_test.cpp)
        set_target_properties(bind_table_test PROPERTIES AUTOMOC ON RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        target_link_libraries(bind_table_test PRIVATE Riceport::WindowManager Qt6::Test)
        add_test(NAME bind_table_test COMMAND bind_table_test)

        add_executable(key_names_test test/key_names_test.cpp)
        set_target_properties(key_names_test PROPERTIES AUTOMOC ON RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        target_link_libraries(key_names_test PRIVATE Riceport::WindowPlatform Qt6::Test)
        add_test(NAME key_names_test COMMAND key_names_test)

        add_executable(riceport-focus-window WIN32 test/focus_window.cpp)
        set_target_properties(riceport-focus-window PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        target_compile_definitions(riceport-focus-window PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(riceport-focus-window PRIVATE user32 gdi32 shell32)

        add_executable(hypr_model_test test/hypr_model_test.cpp)
        set_target_properties(hypr_model_test PROPERTIES AUTOMOC ON RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        target_link_libraries(hypr_model_test PRIVATE Riceport::WindowManager Riceport::Runtime Qt6::Test)
        add_test(NAME hypr_model_test COMMAND hypr_model_test)
        set_tests_properties(hypr_model_test PROPERTIES
            ENVIRONMENT "QT_PLUGIN_PATH=$<TARGET_FILE_DIR:Qt6::Core>/../plugins"
            TIMEOUT 60
        )
    endif()
endif()

if (WIN32)
    set(RICEPORT_PRODUCT_NAME "Riceport" CACHE STRING "Product folder under LOCALAPPDATA shared with the shell")
    add_executable(riceport-wm WIN32 app/main.cpp app/hub.cpp app/supervisor.cpp app/wm_host.cpp)
    target_compile_features(riceport-wm PRIVATE cxx_std_20)
    target_compile_definitions(riceport-wm PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX RICEPORT_PRODUCT_NAME="${RICEPORT_PRODUCT_NAME}")
    target_link_libraries(riceport-wm PRIVATE riceport-ipc Riceport::State Riceport::WindowManager Riceport::Runtime Qt6::Gui shell32 dbghelp)

    add_executable(hyprctl app/hyprctl.cpp)
    target_compile_features(hyprctl PRIVATE cxx_std_20)
    target_compile_definitions(hyprctl PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(hyprctl PRIVATE riceport-ipc)
endif()
