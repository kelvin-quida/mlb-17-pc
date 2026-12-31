cmake_minimum_required(VERSION 3.24)
project(mlb17_compat VERSION 0.6.3 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MLB17_ENABLE_DIAGNOSTICS "Enable granular profiling and verbose diagnostic logs" ON)
option(MLB17_BUILD_TESTS "Build automated unit and integration tests" ON)
option(MLB17_ENABLE_TRACY "Enable Tracy Profiler client integration" OFF)
option(MLB17_BUILD_LAUNCHER "Build standalone Windows GUI launcher (MLB17Launcher.exe)" ON)
set(MLB17_TRACY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/tracy" CACHE PATH "Path to Tracy source tree")

if(MLB17_ENABLE_DIAGNOSTICS)
    add_compile_definitions(MLB17_ENABLE_DIAGNOSTICS=1)
else()
    add_compile_definitions(MLB17_ENABLE_DIAGNOSTICS=0)
endif()

set(MLB17_TRACY_ACTIVE FALSE)
if(MLB17_ENABLE_TRACY)
    if(EXISTS "${MLB17_TRACY_DIR}/public/TracyClient.cpp")
        message(STATUS "Tracy Profiler enabled from ${MLB17_TRACY_DIR}")
        add_compile_definitions(MLB17_ENABLE_TRACY=1 TRACY_ENABLE)
        set(MLB17_TRACY_ACTIVE TRUE)
    else()
        message(WARNING "MLB17_ENABLE_TRACY=ON but ${MLB17_TRACY_DIR}/public/TracyClient.cpp was not found; building without Tracy")
        add_compile_definitions(MLB17_ENABLE_TRACY=0)
    endif()
else()
    add_compile_definitions(MLB17_ENABLE_TRACY=0)
endif()

find_path(MLB17_RENDERDOC_INCLUDE_DIR
    NAMES renderdoc_app.h
    HINTS "C:/Program Files/RenderDoc" "/usr/include" "/usr/local/include"
)
if(MLB17_RENDERDOC_INCLUDE_DIR)
    message(STATUS "Found RenderDoc header: ${MLB17_RENDERDOC_INCLUDE_DIR}/renderdoc_app.h")
endif()

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options(
        -Wall -Wextra -Wshadow -Wformat=2
        -Wno-unused-parameter
        -fno-omit-frame-pointer
    )
endif()

if(WIN32)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
endif()

# Locate Vulkan SDK / headers & libraries
find_package(Vulkan REQUIRED)

# Locate SDL3 (Vulkan SDK bundles SDL3 on Windows; system package on Linux)
set(MLB17_SDL3_FOUND FALSE)
if(WIN32 AND DEFINED ENV{VULKAN_SDK})
    set(VK_SDK_ROOT "$ENV{VULKAN_SDK}")
    file(TO_CMAKE_PATH "${VK_SDK_ROOT}" VK_SDK_ROOT)
    if(EXISTS "${VK_SDK_ROOT}/Include/SDL3/SDL.h" AND EXISTS "${VK_SDK_ROOT}/Lib/SDL3.lib")
        add_library(SDL3::SDL3 SHARED IMPORTED)
        set_target_properties(SDL3::SDL3 PROPERTIES
            INTERFACE_INCLUDE_DIRECTORIES "${VK_SDK_ROOT}/Include"
            IMPORTED_IMPLIB "${VK_SDK_ROOT}/Lib/SDL3.lib"
            IMPORTED_LOCATION "${VK_SDK_ROOT}/Bin/SDL3.dll"
        )
        set(MLB17_SDL3_DLL "${VK_SDK_ROOT}/Bin/SDL3.dll")
        set(MLB17_SDL3_FOUND TRUE)
    endif()
endif()
if(NOT MLB17_SDL3_FOUND)
    find_package(SDL3 REQUIRED CONFIG)
endif()

# Helper to copy SDL3.dll next to executables on Windows
function(mlb17_copy_runtime_dlls target_name)
    if(WIN32 AND DEFINED MLB17_SDL3_DLL)
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MLB17_SDL3_DLL}"
                "$<TARGET_FILE_DIR:${target_name}>/SDL3.dll"
            VERBATIM
        )
    endif()
endfunction()

# Optional spirv-val for automated SPIR-V verification in tests
find_program(MLB17_SPIRV_VAL NAMES spirv-val HINTS "$ENV{VULKAN_SDK}/Bin")
if(MLB17_SPIRV_VAL)
    message(STATUS "Found spirv-val: ${MLB17_SPIRV_VAL}")
endif()

# Locate VulkanMemoryAllocator (bundled in Vulkan SDK on Windows; system package on Linux)
find_path(MLB17_VMA_INCLUDE_DIR
    NAMES vma/vk_mem_alloc.h vk_mem_alloc.h
    HINTS "$ENV{VULKAN_SDK}/Include" "$ENV{VULKAN_SDK}/Include/vma"
    PATH_SUFFIXES vma
)
if(MLB17_VMA_INCLUDE_DIR)
    message(STATUS "Found VMA headers: ${MLB17_VMA_INCLUDE_DIR}")
    add_library(MLB17_VMA INTERFACE)
    add_library(MLB17::VMA ALIAS MLB17_VMA)
    target_include_directories(MLB17_VMA INTERFACE "${MLB17_VMA_INCLUDE_DIR}")
endif()

# Third-party static dependencies: Zydis (MIT) and Sirit (BSD-3-Clause)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zydis/CMakeLists.txt")
    set(ZYDIS_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
    set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ZYDIS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(ZYDIS_BUILD_MAN OFF CACHE BOOL "" FORCE)
    set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
    set(ZYDIS_FEATURE_ENCODER OFF CACHE BOOL "" FORCE)
    set(ZYDIS_FEATURE_AVX512 OFF CACHE BOOL "" FORCE)
    set(ZYDIS_FEATURE_KNC OFF CACHE BOOL "" FORCE)
    add_subdirectory(third_party/zydis EXCLUDE_FROM_ALL)
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        if(TARGET Zydis)
            target_compile_options(Zydis PRIVATE -w)
        endif()
        if(TARGET Zycore)
            target_compile_options(Zycore PRIVATE -w)
        endif()
    endif()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sirit/CMakeLists.txt")
    set(SIRIT_TESTS OFF CACHE BOOL "" FORCE)
    set(SIRIT_USE_SYSTEM_SPIRV_HEADERS OFF CACHE BOOL "" FORCE)
    add_subdirectory(third_party/sirit EXCLUDE_FROM_ALL)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND TARGET sirit)
        target_compile_options(sirit PRIVATE -w)
    endif()
endif()

# Core library (Step 2+)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/core/log.c")
    add_library(mlb17_core STATIC
        src/core/log.c
        src/core/profiler.c
        src/core/diag.c
        src/core/cpu_sampler.c
        src/core/tracy_bridge.cpp
        $<$<BOOL:${MLB17_TRACY_ACTIVE}>:${MLB17_TRACY_DIR}/public/TracyClient.cpp>
        $<$<PLATFORM_ID:Windows>:src/core/platform_win.c>
        $<$<NOT:$<PLATFORM_ID:Windows>>:src/core/platform_posix.c>
    )
    target_include_directories(mlb17_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(MLB17_TRACY_ACTIVE)
        target_include_directories(mlb17_core PUBLIC "${MLB17_TRACY_DIR}/public")
        if(WIN32)
            target_link_libraries(mlb17_core PUBLIC ws2_32 dbghelp)
        endif()
    endif()
    if(NOT WIN32)
        target_link_libraries(mlb17_core PUBLIC pthread dl)
    endif()
endif()

# Loader library (Step 3+)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/loader/self_elf.c")
    add_library(mlb17_loader STATIC
        src/loader/param_sfo.c
        src/loader/nid.c
        src/loader/self_elf.c
        src/loader/module_manager.c
        src/loader/linker.c
    )
    target_include_directories(mlb17_loader PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(mlb17_loader PUBLIC mlb17_core)
endif()

# CPU feature detection & Zydis SSE4a / Red Zone patcher library
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/cpu/cpu_patch.c" AND TARGET Zydis)
    add_library(mlb17_cpu STATIC
        src/cpu/cpu_patch.c
        src/cpu/red_zone.c
    )
    target_include_directories(mlb17_cpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(mlb17_cpu PUBLIC mlb17_core Zydis)
endif()

# Runtime bootstrap, TCB/FS->GS patching, and VEH diagnostics library
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/runtime.c" AND TARGET mlb17_cpu)
    add_library(mlb17_runtime STATIC
        src/runtime/runtime.c
        src/gpu/bbgpu_bridge.c
    )
    target_include_directories(mlb17_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(mlb17_runtime PUBLIC mlb17_hle mlb17_cpu mlb17_loader mlb17_core)
endif()

# PM4 command processor library (shared cleanly between HLE GnmDriver and GPU backend)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/pm4.c")
    add_library(mlb17_pm4 STATIC
        src/gpu/pm4.c
    )
    target_include_directories(mlb17_pm4 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(mlb17_pm4 PUBLIC mlb17_core)
endif()

# LibAtrac9 pure-C ATRAC9 decoder (MIT) for libSceAjm
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/LibAtrac9/C/src/libatrac9.c")
    file(GLOB LIBATRAC9_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/LibAtrac9/C/src/*.c"
    )
    add_library(lib_atrac9 STATIC ${LIBATRAC9_SOURCES})
    target_include_directories(lib_atrac9 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/LibAtrac9/C/src")
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(lib_atrac9 PRIVATE -w)
    endif()
    if(NOT WIN32)
        target_link_libraries(lib_atrac9 PUBLIC m)
    endif()
endif()

# HLE runtime library (Step 4+)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/hle/vmem.c")
    add_library(mlb17_hle STATIC
        src/hle/vmem.c
        src/hle/sync.c
        src/hle/thread.c
        src/hle/vfs.c
        src/hle/hle_registry.c
        src/hle/libkernel_ext.c
        src/hle/libc_internal.c
        src/hle/json2.c
        src/hle/video_out.c
        src/hle/gnm_driver.c
        src/hle/sys_services.c
        src/hle/pad_input.c
        src/hle/imagedec.c
        src/hle/audio.c
        src/hle/ajm.c
        src/hle/net_offline.c
        src/hle/dialogs_aux.c
    )
    target_include_directories(mlb17_hle PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_include_directories(mlb17_hle PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/minimp3
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
    )
    target_link_libraries(mlb17_hle PUBLIC mlb17_core mlb17_loader mlb17_pm4)
    if(TARGET lib_atrac9)
        target_link_libraries(mlb17_hle PRIVATE lib_atrac9)
    endif()
endif()

# Host SDL3 audio output backend (kept separate so mlb17_hle stays SDL3-free)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/audio/sdl_audio.c" AND TARGET mlb17_hle)
    add_library(mlb17_audio STATIC
        src/audio/sdl_audio.c
    )
    target_include_directories(mlb17_audio PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(mlb17_audio PUBLIC mlb17_hle mlb17_core SDL3::SDL3)
endif()

# GPU foundation library (Step 5+)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/vk_context.c")
    add_library(mlb17_gpu STATIC
        src/gpu/gcn_decoder.c
        src/gpu/renderdoc_bridge.c
        src/gpu/vk_context.c
        src/gpu/vma_allocator.cpp
        src/gpu/gcn_recompiler.cpp
        src/gpu/video_core.cpp
    )
    target_include_directories(mlb17_gpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(MLB17_RENDERDOC_INCLUDE_DIR)
        target_include_directories(mlb17_gpu PRIVATE "${MLB17_RENDERDOC_INCLUDE_DIR}")
        target_compile_definitions(mlb17_gpu PRIVATE MLB17_HAS_RENDERDOC_HEADER=1)
    endif()
    target_link_libraries(mlb17_gpu PUBLIC mlb17_core mlb17_pm4 Vulkan::Vulkan SDL3::SDL3)
    if(TARGET MLB17::VMA)
        target_link_libraries(mlb17_gpu PUBLIC MLB17::VMA)
    endif()
    if(TARGET sirit)
        target_link_libraries(mlb17_gpu PUBLIC sirit)
    endif()
endif()

# Read-only game inspection CLI (Step 5+)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/mlb17_inspect.c")
    add_executable(mlb17-inspect tools/mlb17_inspect.c)
    target_link_libraries(mlb17-inspect PRIVATE mlb17_hle mlb17_loader mlb17_core)
endif()

# Instrumented boot bring-up runner (Phase 3.2+)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/mlb17_run.c" AND TARGET mlb17_runtime)
    add_executable(mlb17-run tools/mlb17_run.c)
    if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/mlb17.rc" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/mlb17.ico")
        find_program(MLB17_LLVM_RC NAMES llvm-rc)
        if(MLB17_LLVM_RC)
            set(MLB17_RC_TOOL "${MLB17_LLVM_RC}")
        else()
            set(MLB17_RC_TOOL "${CMAKE_RC_COMPILER}")
        endif()
        set(MLB17_ICON_RES "${CMAKE_CURRENT_BINARY_DIR}/mlb17_icon.res")
        add_custom_command(
            OUTPUT "${MLB17_ICON_RES}"
            COMMAND "${MLB17_RC_TOOL}" /I "${CMAKE_CURRENT_SOURCE_DIR}/resources" /FO "${MLB17_ICON_RES}" "${CMAKE_CURRENT_SOURCE_DIR}/resources/mlb17.rc"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/mlb17.rc" "${CMAKE_CURRENT_SOURCE_DIR}/resources/mlb17.ico"
            COMMENT "Compiling Windows icon resource (mlb17.rc)"
            VERBATIM
        )
        set_source_files_properties("${MLB17_ICON_RES}" PROPERTIES GENERATED TRUE EXTERNAL_OBJECT TRUE)
        target_sources(mlb17-run PRIVATE "${MLB17_ICON_RES}")
    endif()
    target_link_libraries(mlb17-run PRIVATE mlb17_runtime mlb17_gpu mlb17_audio mlb17_hle mlb17_cpu mlb17_loader mlb17_core)
    if(WIN32)
        target_link_options(mlb17-run PRIVATE "SHELL:-Xlinker /STACK:4194304,4194304")
    endif()
    mlb17_copy_runtime_dlls(mlb17-run)
    if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/build/bbgpu/runtime/bbgpu.dll")
        add_custom_command(TARGET mlb17-run POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_CURRENT_SOURCE_DIR}/build/bbgpu/runtime"
                "$<TARGET_FILE_DIR:mlb17-run>/bbgpu"
            VERBATIM
        )
    endif()
endif()

if(WIN32 AND MLB17_BUILD_LAUNCHER AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/launcher/CMakeLists.txt")
    add_subdirectory(launcher)
endif()

# Automated tests
if(MLB17_BUILD_TESTS)
    enable_testing()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_core_profiler.c")
        add_executable(test_core_profiler tests/test_core_profiler.c)
        target_link_libraries(test_core_profiler PRIVATE mlb17_core)
        add_test(NAME core_profiler COMMAND test_core_profiler)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_loader_nid.c")
        add_executable(test_loader_nid tests/test_loader_nid.c)
        target_link_libraries(test_loader_nid PRIVATE mlb17_loader mlb17_core)
        add_test(NAME loader_nid COMMAND test_loader_nid)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_linker_reloc.c")
        add_executable(test_linker_reloc tests/test_linker_reloc.c)
        target_link_libraries(test_linker_reloc PRIVATE mlb17_hle mlb17_loader mlb17_core)
        add_test(NAME loader_linker_reloc COMMAND test_linker_reloc)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_vmem.c")
        add_executable(test_vmem tests/test_vmem.c)
        target_link_libraries(test_vmem PRIVATE mlb17_hle mlb17_loader mlb17_core)
        add_test(NAME hle_vmem COMMAND test_vmem)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_sync_thread.c")
        add_executable(test_sync_thread tests/test_sync_thread.c)
        target_link_libraries(test_sync_thread PRIVATE mlb17_hle mlb17_loader mlb17_core)
        add_test(NAME hle_sync_thread COMMAND test_sync_thread)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_vfs.c")
        add_executable(test_vfs tests/test_vfs.c)
        target_link_libraries(test_vfs PRIVATE mlb17_hle mlb17_loader mlb17_core)
        add_test(NAME hle_vfs COMMAND test_vfs)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hle_kernel_libc.c")
        add_executable(test_hle_kernel_libc tests/test_hle_kernel_libc.c)
        target_link_libraries(test_hle_kernel_libc PRIVATE mlb17_hle mlb17_loader mlb17_core)
        add_test(NAME hle_kernel_libc COMMAND test_hle_kernel_libc)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hle_json2.c")
        add_executable(test_hle_json2 tests/test_hle_json2.c)
        target_link_libraries(test_hle_json2 PRIVATE mlb17_hle mlb17_loader mlb17_core)
        add_test(NAME hle_json2 COMMAND test_hle_json2)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hle_video_gnm.c")
        add_executable(test_hle_video_gnm tests/test_hle_video_gnm.c)
        target_link_libraries(test_hle_video_gnm PRIVATE mlb17_hle mlb17_pm4 mlb17_loader mlb17_core)
        add_test(NAME hle_video_gnm COMMAND test_hle_video_gnm)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hle_sys_pad_img.c")
        add_executable(test_hle_sys_pad_img tests/test_hle_sys_pad_img.c)
        target_link_libraries(test_hle_sys_pad_img PRIVATE mlb17_hle mlb17_loader mlb17_core)
        add_test(NAME hle_sys_pad_img COMMAND test_hle_sys_pad_img)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hle_audio_ajm.c")
        add_executable(test_hle_audio_ajm tests/test_hle_audio_ajm.c)
        target_link_libraries(test_hle_audio_ajm PRIVATE mlb17_hle mlb17_loader mlb17_core)
        add_test(NAME hle_audio_ajm COMMAND test_hle_audio_ajm)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hle_net_dialogs.c")
        add_executable(test_hle_net_dialogs tests/test_hle_net_dialogs.c)
        target_link_libraries(test_hle_net_dialogs PRIVATE mlb17_hle mlb17_loader mlb17_core)
        add_test(NAME hle_net_dialogs COMMAND test_hle_net_dialogs)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cpu_patch_zydis.c" AND TARGET mlb17_cpu)
        add_executable(test_cpu_patch_zydis tests/test_cpu_patch_zydis.c)
        target_link_libraries(test_cpu_patch_zydis PRIVATE mlb17_cpu mlb17_loader mlb17_core)
        add_test(NAME cpu_patch_zydis COMMAND test_cpu_patch_zydis)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_runtime_boot.c" AND TARGET mlb17_runtime)
        add_executable(test_runtime_boot tests/test_runtime_boot.c)
        target_link_libraries(test_runtime_boot PRIVATE mlb17_runtime mlb17_hle mlb17_cpu mlb17_loader mlb17_core)
        if(WIN32)
            target_link_options(test_runtime_boot PRIVATE "SHELL:-Xlinker /STACK:4194304,4194304")
        endif()
        add_test(NAME runtime_boot COMMAND test_runtime_boot)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_video_core_sirit_vma.cpp" AND TARGET sirit)
        add_executable(test_video_core_sirit_vma tests/test_video_core_sirit_vma.cpp)
        target_link_libraries(test_video_core_sirit_vma PRIVATE mlb17_gpu mlb17_core Vulkan::Vulkan SDL3::SDL3)
        if(MLB17_SPIRV_VAL)
            target_compile_definitions(test_video_core_sirit_vma PRIVATE MLB17_SPIRV_VAL_PATH="${MLB17_SPIRV_VAL}")
        endif()
        mlb17_copy_runtime_dlls(test_video_core_sirit_vma)
        add_test(NAME video_core_sirit_vma COMMAND test_video_core_sirit_vma)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_pm4_gpu.c")
        add_executable(test_pm4_gpu tests/test_pm4_gpu.c)
        target_link_libraries(test_pm4_gpu PRIVATE mlb17_gpu mlb17_core Vulkan::Vulkan SDL3::SDL3)
        if(MLB17_SPIRV_VAL)
            target_compile_definitions(test_pm4_gpu PRIVATE MLB17_SPIRV_VAL_PATH="${MLB17_SPIRV_VAL}")
        endif()
        mlb17_copy_runtime_dlls(test_pm4_gpu)
        add_test(NAME gpu_pm4_vulkan COMMAND test_pm4_gpu)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compat_diag.c")
        add_executable(test_compat_diag tests/test_compat_diag.c)
        target_link_libraries(test_compat_diag PRIVATE mlb17_gpu mlb17_hle mlb17_loader mlb17_core Vulkan::Vulkan SDL3::SDL3)
        mlb17_copy_runtime_dlls(test_compat_diag)
        add_test(NAME compat_diag COMMAND test_compat_diag)
    endif()
endif()
