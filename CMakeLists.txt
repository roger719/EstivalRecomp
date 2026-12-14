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

# 1. Recompiler toolchain & graphical Setup App (PC host only — skipped on Nintendo Switch cross-build)
if(NOT NINTENDO_SWITCH)
    add_executable(vita_inspect tools/vita_inspect.cpp)
    target_link_libraries(vita_inspect capstone z)

    add_executable(lifter_generator tools/lifter_generator.cpp)
    target_link_libraries(lifter_generator capstone)

    add_executable(sk_setup tools/sk_setup.cpp)
    target_link_libraries(sk_setup SDL2 GL dl pthread)
    set_source_files_properties(tools/sk_setup.cpp PROPERTIES COMPILE_FLAGS "-O2")
endif()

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

    if(NINTENDO_SWITCH)
        # Switch Cortex-A57 tuned optimization (Switch.cmake already sets -march=armv8-a+crc+crypto -mtune=cortex-a57):
        # - Runtime at -O3 for max GPU/HLE throughput
        # - Lifted chunks at -O1 -fomit-frame-pointer: full SSA regalloc, DCE/DSE (dead flag elim), combine &
        #   branch folding in linear compile time (avoids quadratic GCSE/PRE on huge lifted goto functions)
        # - Dispatch table at -O2 (with 4096-entry direct-mapped cache)
        set_source_files_properties(
            src/main.cpp
            runtime/src/pal/pal_memory.cpp
            runtime/src/hle/hle_registry.cpp
            runtime/src/hle/mod_manager.cpp
            runtime/src/gpu/gpu_renderer.cpp
            runtime/src/gpu/overlay_menu.cpp
            runtime/src/gpu/button_icons.cpp
            PROPERTIES COMPILE_FLAGS "-O3 -fno-math-errno -fno-trapping-math"
        )
        set_source_files_properties(
            ${RECOMP_CHUNKS}
            PROPERTIES COMPILE_FLAGS "-O2 -fno-strict-aliasing -fno-gcse -fno-tree-pre -fno-tree-partial-pre -fno-code-hoisting -fomit-frame-pointer -fno-math-errno -fno-trapping-math -g0 -fno-var-tracking -fno-var-tracking-assignments --param ggc-min-expand=20 --param ggc-min-heapsize=32768"
        )
        set_source_files_properties(
            generated/dispatch_table.cpp
            PROPERTIES COMPILE_FLAGS "-O2 -g0 -fno-var-tracking -fno-var-tracking-assignments --param ggc-min-expand=20 --param ggc-min-heapsize=32768"
        )
    else()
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
            PROPERTIES COMPILE_FLAGS "-O2 -g0 -fno-var-tracking -fno-var-tracking-assignments --param ggc-min-expand=20 --param ggc-min-heapsize=32768"
        )
    endif()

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
    if(NINTENDO_SWITCH)
        target_include_directories(sk_recomp PRIVATE
            "${DEVKITPRO}/portlibs/switch/include"
            "${DEVKITPRO}/libnx/include"
        )
        target_link_libraries(sk_recomp
            glad EGL glapi drm_nouveau
            SDL2
            avcodec swscale swresample avutil dav1d z bz2
            nx m
        )
        nx_generate_nacp(
            OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/sk_estival_versus.nacp"
            NAME "Senran Kagura: Estival Versus"
            AUTHOR "SK-Recomp"
            VERSION "1.0.0"
        )
        if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/switch_icon.jpg")
            nx_create_nro(sk_recomp
                OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/sk_estival_versus.nro"
                NACP "${CMAKE_CURRENT_BINARY_DIR}/sk_estival_versus.nacp"
                ICON "${CMAKE_CURRENT_BINARY_DIR}/switch_icon.jpg"
            )
        else()
            nx_create_nro(sk_recomp
                OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/sk_estival_versus.nro"
                NACP "${CMAKE_CURRENT_BINARY_DIR}/sk_estival_versus.nacp"
            )
        endif()
    else()
        target_link_libraries(sk_recomp SDL2 GL dl pthread avcodec swscale avutil)
    endif()
else()
    message(STATUS "[SK-Recomp] generated/ absent : lancez ./build/sk_setup avec votre dump PS Vita pour generer et compiler sk_recomp.")
endif()
