# The PS Vita homebrew build, included by port/CMakeLists.txt with VitaSDK's toolchain
# ($VITASDK/share/vita.toolchain.cmake). Phase 1 of the Vita port: the game and Kazarov compiled for
# the Vita's 32-bit Cortex-A9, with a renderer that draws nothing (vita/src/gfx_null.cpp), so the game
# can boot and report how much memory and CPU it needs.

set(DC_VITA_DIR ${CMAKE_CURRENT_LIST_DIR})
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
# The Vita has no POSIX mmap either; simdjson's optional mmap wrapper is unused by fastgltf, and the
# patch (from the Switch build's) removes it.
set(CMAKE_PROJECT_simdjson_INCLUDE_BEFORE "${CMAKE_CURRENT_LIST_DIR}/patch_simdjson.cmake")

set(VITA_APP_NAME "Chronicle")
set(VITA_TITLEID "DCHRON001")
set(VITA_VERSION "01.00")
# Extended memory mode (ATTRIBUTE2=12): about 365 MB for the app instead of about 256 MB. The game's
# newlib heap is 300 MB (vita/src/main.cpp), which the default budget cannot hold.
set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")

# What newlib lacks of POSIX (vita_compat.h), ahead of every unit.
include_directories(BEFORE SYSTEM ${DC_VITA_DIR}/include)
add_compile_options("SHELL:-include \"${DC_VITA_DIR}/include/vita_compat.h\"")
# vita-elf-create takes only the relocations of non-position-independent code.
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

# The Cortex-A9 with NEON; plain char signed, as on the PS2.
add_compile_options(-mcpu=cortex-a9 -mfpu=neon -fsigned-char)

# Kazarov's host library with the units that need an operating system's virtual memory replaced by
# Vita ones, and the renderer replaced by the one that draws nothing.
# The allocation tracer (vita/src/alloc_trace.cpp) wraps every allocation; for hunting memory only.
option(DC_VITA_ALLOC_TRACE "Trace every allocation on the PS Vita (slow)" OFF)

function(dc_vita_host target)
    set_source_files_properties(${KZ_PORT_ROOT}/platform/memory.cpp PROPERTIES HEADER_FILE_ONLY ON)
    target_sources(${target} PRIVATE ${DC_VITA_DIR}/src/memory.cpp
        ${DC_VITA_DIR}/src/gfx_vgl.cpp)
endfunction()

function(dc_vita_port target)
    target_sources(${target} PRIVATE ${DC_VITA_DIR}/src/assert.cpp ${DC_VITA_DIR}/src/discord.cpp
        ${DC_VITA_DIR}/src/firstrun.cpp ${DC_VITA_DIR}/src/main.cpp
        ${DC_VITA_DIR}/src/init_trace.cpp)
    if(DC_VITA_ALLOC_TRACE)
        target_sources(${target} PRIVATE ${DC_VITA_DIR}/src/alloc_trace.cpp)
    else()
        target_sources(${target} PRIVATE ${DC_VITA_DIR}/src/alloc_trace_off.cpp)
    endif()
    target_link_libraries(${target} PRIVATE SceDisplay_stub SceSysmem_stub)
endfunction()

# darkcloud.vpk: the executable as a signed SELF with its title for the LiveArea.
function(dc_vita_vpk target)
    # vitaGL and what it needs: the shader compiler glue (vitaShaRK, SceShaccCgExt), NEON maths, taiHEN.
    # DC_VITA_VITAGL: a vitaGL built from source (README.md says which); the packaged one lacks calls the renderer needs.
    set(DC_VITA_VITAGL "" CACHE FILEPATH "A vitaGL library to link instead of VitaSDK's")
    if(DC_VITA_VITAGL)
        target_link_libraries(${target} PRIVATE ${DC_VITA_VITAGL} vitashark SceShaccCgExt mathneon taihen_stub SceShaccCg_stub)
    else()
        target_link_libraries(${target} PRIVATE vitaGL vitashark SceShaccCgExt mathneon taihen_stub SceShaccCg_stub)
    endif()
    target_link_libraries(${target} PRIVATE
        SceAppMgr_stub SceAppUtil_stub SceAudio_stub SceAudioIn_stub SceCtrl_stub SceCommonDialog_stub
        SceDisplay_stub SceGxm_stub SceHid_stub SceIme_stub SceKernelDmacMgr_stub SceMotion_stub
        ScePower_stub SceSysmodule_stub SceTouch_stub SceLibKernel_stub m)
    if(DC_VITA_ALLOC_TRACE)
    target_link_options(${target} PRIVATE -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=memalign -Wl,--wrap=aligned_alloc -Wl,--wrap=_malloc_r -Wl,--wrap=_calloc_r -Wl,--wrap=_realloc_r -Wl,--wrap=_memalign_r -Wl,--wrap=_Znwj -Wl,--wrap=_Znaj -Wl,--wrap=free -Wl,--wrap=_free_r -Wl,--wrap=_ZnwjSt11align_val_t -Wl,--wrap=_ZnajSt11align_val_t)
    endif()
    vita_create_self(eboot.bin ${target} UNSAFE)
    # lang/ and glyphs/ are not bundled: an app0: holding them fails to launch (C1-2613-2). The game
    # also reads them from its save folder, so they are copied to ux0:data/chronicle/save/ instead
    # (see README.md).
    vita_create_vpk(darkcloud.vpk ${VITA_TITLEID} eboot.bin
        VERSION ${VITA_VERSION}
        NAME ${VITA_APP_NAME}

        FILE ${DC_VITA_DIR}/sce_sys/icon0.png sce_sys/icon0.png
        FILE ${DC_VITA_DIR}/sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
        FILE ${DC_VITA_DIR}/sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
        FILE ${DC_VITA_DIR}/sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml)
endfunction()
