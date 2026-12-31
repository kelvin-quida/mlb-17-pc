if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.24)
    project(MLB17Launcher VERSION 1.1.1 LANGUAGES C CXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Minimal miniz inflator (tinfl) for decompressing FXZF chunks inside FidelityFX SDK DLL.
set(MLB17_MINIZ_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/bbgpu_src/gpu/third_party/miniz")
set(MLB17_MINIZ_STUB_DIR "${CMAKE_CURRENT_BINARY_DIR}/miniz_stub")
file(MAKE_DIRECTORY "${MLB17_MINIZ_STUB_DIR}")
file(WRITE "${MLB17_MINIZ_STUB_DIR}/miniz_export.h" "#pragma once\n#define MINIZ_EXPORT\n")

add_library(mlb17_miniz_tinfl STATIC
    "${MLB17_MINIZ_DIR}/miniz_tinfl.c"
)
target_include_directories(mlb17_miniz_tinfl PUBLIC
    "${MLB17_MINIZ_DIR}"
    "${MLB17_MINIZ_STUB_DIR}"
)
target_compile_definitions(mlb17_miniz_tinfl PUBLIC
    MINIZ_NO_DEFLATE_APIS
    MINIZ_NO_ARCHIVE_APIS
    MINIZ_NO_ZLIB_APIS
    MINIZ_NO_STDIO
    MINIZ_NO_TIME
)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(mlb17_miniz_tinfl PRIVATE -w)
endif()

add_executable(MLB17Launcher WIN32
    main.cpp
    fsr4_installer.cpp
    fsr4_installer.h
)

if(WIN32)
    set(MLB17_LAUNCHER_RC_CONTENT "")
    set(MLB17_LAUNCHER_RC_DEPS "")

    set(MLB17_LAUNCHER_ICON_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../resources/mlb17.ico")
    if(EXISTS "${MLB17_LAUNCHER_ICON_PATH}")
        file(TO_CMAKE_PATH "${MLB17_LAUNCHER_ICON_PATH}" MLB17_LAUNCHER_ICON_CMAKE)
        string(APPEND MLB17_LAUNCHER_RC_CONTENT "1 ICON \"${MLB17_LAUNCHER_ICON_CMAKE}\"\n")
        list(APPEND MLB17_LAUNCHER_RC_DEPS "${MLB17_LAUNCHER_ICON_PATH}")
    endif()

    set(MLB17_LAUNCHER_BG_PATH "${CMAKE_CURRENT_SOURCE_DIR}/assets/background.jpg")
    if(EXISTS "${MLB17_LAUNCHER_BG_PATH}")
        file(TO_CMAKE_PATH "${MLB17_LAUNCHER_BG_PATH}" MLB17_LAUNCHER_BG_CMAKE)
        string(APPEND MLB17_LAUNCHER_RC_CONTENT "101 RCDATA \"${MLB17_LAUNCHER_BG_CMAKE}\"\n")
        list(APPEND MLB17_LAUNCHER_RC_DEPS "${MLB17_LAUNCHER_BG_PATH}")
    endif()

    if(MLB17_LAUNCHER_RC_DEPS)
        find_program(MLB17_LAUNCHER_LLVM_RC NAMES llvm-rc)
        if(MLB17_LAUNCHER_LLVM_RC)
            set(MLB17_LAUNCHER_RC_TOOL "${MLB17_LAUNCHER_LLVM_RC}")
        else()
            set(MLB17_LAUNCHER_RC_TOOL "${CMAKE_RC_COMPILER}")
        endif()
        set(MLB17_LAUNCHER_RES_RC "${CMAKE_CURRENT_BINARY_DIR}/mlb17_launcher_res.rc")
        set(MLB17_LAUNCHER_RES_OUT "${CMAKE_CURRENT_BINARY_DIR}/mlb17_launcher_res.res")
        file(WRITE "${MLB17_LAUNCHER_RES_RC}" "${MLB17_LAUNCHER_RC_CONTENT}")
        add_custom_command(
            OUTPUT "${MLB17_LAUNCHER_RES_OUT}"
            COMMAND "${MLB17_LAUNCHER_RC_TOOL}" /FO "${MLB17_LAUNCHER_RES_OUT}" "${MLB17_LAUNCHER_RES_RC}"
            DEPENDS "${MLB17_LAUNCHER_RES_RC}" ${MLB17_LAUNCHER_RC_DEPS}
            COMMENT "Compiling Windows resources for MLB17Launcher (mlb17_launcher_res.rc)"
            VERBATIM
        )
        set_source_files_properties("${MLB17_LAUNCHER_RES_OUT}" PROPERTIES GENERATED TRUE EXTERNAL_OBJECT TRUE)
        target_sources(MLB17Launcher PRIVATE "${MLB17_LAUNCHER_RES_OUT}")
    endif()
endif()

target_compile_definitions(MLB17Launcher PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
)

target_link_libraries(MLB17Launcher PRIVATE
    mlb17_miniz_tinfl
    winhttp
    bcrypt
    gdiplus
    ole32
    shell32
    shlwapi
    dwmapi
    user32
    gdi32
    advapi32
)

if(MSVC)
    target_compile_options(MLB17Launcher PRIVATE /W3 /utf-8)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(MLB17Launcher PRIVATE -Wall -Wextra -Wshadow -Wformat=2 -Wno-unused-parameter)
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    # Standalone build: ensure linker uses wWinMainCRTStartup when needed.
    if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND NOT MSVC)
        target_link_options(MLB17Launcher PRIVATE "SHELL:-Xlinker /ENTRY:wWinMainCRTStartup")
    endif()
else()
    # Integrated build: place MLB17Launcher.exe right next to mlb17-run.exe.
    set_target_properties(MLB17Launcher PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    )
endif()
