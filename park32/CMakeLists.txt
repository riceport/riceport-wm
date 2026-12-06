cmake_minimum_required(VERSION 3.20)
project(riceport-park32 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(RICEPORT_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../src")

add_library(riceport-window-park32 SHARED
    ${RICEPORT_SRC}/park_hook/park_hook.cpp
    ${RICEPORT_SRC}/park_hook/minhook/src/buffer.c
    ${RICEPORT_SRC}/park_hook/minhook/src/hook.c
    ${RICEPORT_SRC}/park_hook/minhook/src/trampoline.c
    ${RICEPORT_SRC}/park_hook/minhook/src/hde/hde32.c
)
set_target_properties(riceport-window-park32 PROPERTIES OUTPUT_NAME qs-window-park32)
target_include_directories(riceport-window-park32 PRIVATE ${RICEPORT_SRC}/park_hook/minhook/include ${RICEPORT_SRC})
target_compile_definitions(riceport-window-park32 PRIVATE QS_PARK_HAS_MINHOOK UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(riceport-window-park32 PRIVATE user32 advapi32 comctl32)

add_executable(riceport-park32 WIN32 ${RICEPORT_SRC}/park_hook/park32_host.cpp)
target_compile_definitions(riceport-park32 PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(riceport-park32 PRIVATE user32 shell32)
