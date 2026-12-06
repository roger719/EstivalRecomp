cmake_minimum_required(VERSION 3.15)
project(SK_EstivalVersus_Recomp CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}/lifter/include
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include
    ${CMAKE_CURRENT_SOURCE_DIR}/graphics/include
    ${CMAKE_CURRENT_SOURCE_DIR}/generated
)

# 1. Recompiler toolchain & graphical Setup App (always built, requires ZERO proprietary game files)
add_executable(vita_inspect tools/vita_inspect.cpp)
target_link_libraries(vita_inspect capstone z)

add_executable(lifter_generator tools/lifter_generator.cpp)
target_link_libraries(lifter_generator capstone)

add_executable(sk_setup tools/sk_setup.cpp)
target_link_libraries(sk_setup SDL2 GL dl pthread)
set_source_files_properties(tools/sk_setup.cpp PROPERTIES COMPILE_FLAGS "-O2")

# 2. Recompiled game executable (built automatically once sk_setup / lifter_generator has generated C++ sources)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/generated/dispatch_table.cpp")
    set(RECOMP_CHUNKS
        generated/recomp_chunk_00.cpp
        generated/recomp_chunk_01.cpp
        generated/recomp_chunk_02.cpp
        generated/recomp_chunk_03.cpp
        generated/recomp_chunk_04.cpp
        generated/recomp_chunk_05.cpp
        generated/recomp_chunk_06.cpp
        generated/recomp_chunk_07.cpp
        generated/recomp_chunk_08.cpp
        generated/recomp_chunk_09.cpp
        generated/recomp_chunk_10.cpp
        generated/recomp_chunk_11.cpp
        generated/recomp_chunk_12.cpp
        generated/recomp_chunk_13.cpp
        generated/recomp_chunk_14.cpp
        generated/recomp_chunk_15.cpp
    )

    set_source_files_properties(
        src/main.cpp
        runtime/src/pal/pal_memory.cpp
        runtime/src/hle/hle_registry.cpp
        runtime/src/hle/mod_manager.cpp
        runtime/src/gpu/gpu_renderer.cpp
        runtime/src/gpu/overlay_menu.cpp
        runtime/src/gpu/button_icons.cpp
        PROPERTIES COMPILE_FLAGS "-O2"
    )

    set_source_files_properties(
        ${RECOMP_CHUNKS}
        PROPERTIES COMPILE_FLAGS "-Og -g0 -fno-var-tracking -fno-var-tracking-assignments --param ggc-min-expand=20 --param ggc-min-heapsize=32768"
    )
    set_source_files_properties(
        generated/dispatch_table.cpp
        PROPERTIES COMPILE_FLAGS "-O0 -g0 -fno-var-tracking -fno-var-tracking-assignments --param ggc-min-expand=20 --param ggc-min-heapsize=32768"
    )

    set(SOURCES
        src/main.cpp
        generated/dispatch_table.cpp
        runtime/src/pal/pal_memory.cpp
        runtime/src/hle/hle_registry.cpp
        runtime/src/hle/mod_manager.cpp
        runtime/src/gpu/gpu_renderer.cpp
        runtime/src/gpu/overlay_menu.cpp
        runtime/src/gpu/button_icons.cpp
        ${RECOMP_CHUNKS}
    )

    add_executable(sk_recomp ${SOURCES})
    target_link_libraries(sk_recomp SDL2 GL dl pthread avcodec swscale avutil)
else()
    message(STATUS "[SK-Recomp] generated/ absent : lancez ./build/sk_setup avec votre dump PS Vita pour generer et compiler sk_recomp.")
endif()
