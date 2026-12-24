# CMakeLists.txt
# Implementation of CMakeLists for Sinter language
# https://github.com/is-nobody/sinter-language
# MIT license

cmake_minimum_required(VERSION 3.13)
project(Sinter VERSION 27.03 LANGUAGES C)

# enables gnu extensions for posix functions (readlink, setenv, etc.)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# enables the jit
option(SINTER_JIT_ENABLED "Enable the JIT compiler" ON)

# enables debug tracing of the jit
option(SINTER_JIT_TRACE "Enable JIT debug tracing" OFF)

# path to a local checkout of the Sinter UI project; leave empty to fetch it
set(SINTER_UI_DIR "" CACHE PATH "Path to a local Sinter UI checkout")

# sinter ui dependency
if(SINTER_UI_DIR)
    add_subdirectory(${SINTER_UI_DIR} ${CMAKE_BINARY_DIR}/sinter-ui EXCLUDE_FROM_ALL)
else()
    include(FetchContent)
    FetchContent_Declare(sinterui
        GIT_REPOSITORY https://github.com/is-nobody/sinter-ui.git
        GIT_TAG        main)
    set(SINTERUI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(sinterui)
    set_property(DIRECTORY ${sinterui_SOURCE_DIR} PROPERTY EXCLUDE_FROM_ALL TRUE)
endif()

# normalizes the target cpu name into a short arch tag
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(GET CMAKE_OSX_ARCHITECTURES 0 SINTER_PROC_NAME)
else()
    set(SINTER_PROC_NAME "${CMAKE_SYSTEM_PROCESSOR}")
endif()
string(TOLOWER "${SINTER_PROC_NAME}" SINTER_PROC_LOWER)
if(SINTER_PROC_LOWER MATCHES "^(x86_64|amd64)")
    set(SINTER_HOST_ARCH "x86-64")
elseif(SINTER_PROC_LOWER MATCHES "^(aarch64|arm64)")
    set(SINTER_HOST_ARCH "aarch64")
else()
    set(SINTER_HOST_ARCH "${SINTER_PROC_LOWER}")
endif()

# checks if the jit backend is supported on this target
if(SINTER_JIT_ENABLED AND SINTER_HOST_ARCH STREQUAL "x86-64" AND
   (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
    CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR
    WIN32))
    set(SINTER_JIT_AVAILABLE TRUE)
else()
    set(SINTER_JIT_AVAILABLE FALSE)
endif()

# auto-discovery
file(GLOB_RECURSE SINTER_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/source/*.c")
# Exclude gen_vm_asm_offsets.c as it's built as a separate executable
list(FILTER SINTER_SOURCES EXCLUDE REGEX "gen_vm_asm_offsets\\.c$")
list(APPEND SINTER_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/main.c")

# pure-asm vm dispatcher (vm_asm_x86-64.S)
# only on native x86-64 builds; everything else falls back to C VM
option(SINTER_ASM_VM "Use the pure-asm x86-64 VM dispatcher" ON)
if(SINTER_ASM_VM AND NOT CMAKE_CROSSCOMPILING AND
   SINTER_HOST_ARCH STREQUAL "x86-64")
    set(SINTER_ASM_VM_AVAILABLE TRUE)
else()
    set(SINTER_ASM_VM_AVAILABLE FALSE)
endif()
if(SINTER_ASM_VM_AVAILABLE)
    # the assembler only needs to exist on hosts that build the asm vm
    enable_language(ASM OPTIONAL)
    # derive the struct offsets the kernel reads from the real headers
    add_executable(gen_vm_asm_offsets source/utils/gen_vm_asm_offsets.c)
    target_include_directories(gen_vm_asm_offsets PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} source source/vm
        source/core source/libraries source/utils source/jit source/compiler)
    target_compile_definitions(gen_vm_asm_offsets PRIVATE SINTER_JIT_ENABLED=1)
    set(SINTER_OFFSETS_INC "${CMAKE_CURRENT_BINARY_DIR}/vm_asm_offsets.inc")
    add_custom_command(OUTPUT "${SINTER_OFFSETS_INC}"
        COMMAND $<TARGET_FILE:gen_vm_asm_offsets> "${SINTER_OFFSETS_INC}"
        DEPENDS gen_vm_asm_offsets
        COMMENT "Generating asm VM struct offsets"
        VERBATIM)
    # the .S #includes "vm_asm_offsets.inc" next to itself
    add_custom_target(vm_asm_offsets_sync ALL
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${SINTER_OFFSETS_INC}"
            "${CMAKE_CURRENT_SOURCE_DIR}/source/vm/vm_asm_offsets.inc"
        DEPENDS "${SINTER_OFFSETS_INC}"
        COMMENT "Syncing vm_asm_offsets.inc into source tree")
    if(APPLE)
        # clang's integrated assembler mishandles $N immediates inside .macro bodies
        set(SINTER_ASM_COMPILE_FLAGS "-fno-integrated-as")
    else()
        set(SINTER_ASM_COMPILE_FLAGS "")
    endif()
    list(APPEND SINTER_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/source/vm/vm_asm_x86-64.S")
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/source/vm/vm_asm_x86-64.S"
                                PROPERTIES LANGUAGE ASM
                                COMPILE_OPTIONS "${SINTER_ASM_COMPILE_FLAGS}")
    message(STATUS "VM dispatcher: ASM x86-64 VM")
else()
    message(STATUS "VM dispatcher: C VM (ASM x86-64 VM unavailable)")
endif()

# jit sources are only compiled when the backend is available
set(SINTER_JIT_SOURCES "")
foreach(src IN LISTS SINTER_SOURCES)
    if(src MATCHES "/source/jit/")
        list(APPEND SINTER_JIT_SOURCES "${src}")
    endif()
endforeach()
if(SINTER_JIT_SOURCES)
    list(REMOVE_ITEM SINTER_SOURCES ${SINTER_JIT_SOURCES})
endif()

if(SINTER_JIT_AVAILABLE)
    # only the backend for the current os
    list(FILTER SINTER_JIT_SOURCES EXCLUDE
        REGEX "/x86-64/x86_64_(linux|macos|windows)\\.c$")

    if(WIN32)
        list(APPEND SINTER_JIT_SOURCES
            "${CMAKE_CURRENT_SOURCE_DIR}/source/jit/x86-64/x86_64_windows.c")
    elseif(APPLE)
        list(APPEND SINTER_JIT_SOURCES
            "${CMAKE_CURRENT_SOURCE_DIR}/source/jit/x86-64/x86_64_macos.c")
    else()
        list(APPEND SINTER_JIT_SOURCES
            "${CMAKE_CURRENT_SOURCE_DIR}/source/jit/x86-64/x86_64_linux.c")
    endif()

    if(NOT SINTER_JIT_TRACE)
        list(FILTER SINTER_JIT_SOURCES EXCLUDE REGEX "/jit_disasm\\.c$")
    endif()

    list(APPEND SINTER_SOURCES ${SINTER_JIT_SOURCES})
endif()

add_executable(sinter ${SINTER_SOURCES})

# the .S consumes the synced offsets file: generate before compiling it
if(SINTER_ASM_VM_AVAILABLE)
    add_dependencies(sinter gen_vm_asm_offsets vm_asm_offsets_sync)
endif()

# auto-discovery
file(GLOB_RECURSE SINTER_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.h")

set(SINTER_INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")
foreach(header IN LISTS SINTER_HEADERS)
    get_filename_component(dir "${header}" DIRECTORY)
    list(APPEND SINTER_INCLUDE_DIRS "${dir}")
endforeach()
list(REMOVE_DUPLICATES SINTER_INCLUDE_DIRS)

target_include_directories(sinter PRIVATE ${SINTER_INCLUDE_DIRS})

# propagates the jit toggle into c preprocessor
if(SINTER_JIT_AVAILABLE)
    target_compile_definitions(sinter PRIVATE SINTER_JIT_ENABLED=1)
    if(SINTER_JIT_TRACE)
        target_compile_definitions(sinter PRIVATE SINTER_JIT_TRACE_BUILD=1)
    endif()
endif()

# propagates the asm-vm toggle
if(SINTER_ASM_VM_AVAILABLE)
    target_compile_definitions(sinter PRIVATE SINTER_ASM_VM=1)
else()
    target_compile_definitions(sinter PRIVATE SINTER_ASM_VM=0)
endif()

# baseline warnings and posix compatibility
set(BASE_FLAGS -Wall -Wextra -D_DEFAULT_SOURCE)

# applies gcc/clang-specific performance and base flags
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(sinter PRIVATE
        ${BASE_FLAGS}
        $<$<CONFIG:Release>:-O3>
    )

    include(CheckIPOSupported)
    check_ipo_supported(RESULT SINTER_IPO_OK OUTPUT SINTER_IPO_ERR LANGUAGES C)
    if(SINTER_IPO_OK)
        set_property(TARGET sinter PROPERTY
            INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    else()
        message(WARNING "IPO/LTO not supported: ${SINTER_IPO_ERR}")
    endif()
endif()

# windows-specific defines to suppress deprecation warnings
if(WIN32)
    target_compile_definitions(sinter PRIVATE
        _WIN32_WINNT=0x0601
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
        _CRT_NONSTDC_NO_DEPRECATE
        _WINSOCK_DEPRECATED_NO_WARNINGS
    )
endif()

# threading support for background i/o workers
find_package(Threads REQUIRED)
target_link_libraries(sinter PRIVATE Threads::Threads)

# the ui backend
target_link_libraries(sinter PRIVATE sinter-ui)

# strips debug symbols in release builds
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    add_custom_command(TARGET sinter POST_BUILD
        COMMAND ${CMAKE_STRIP} $<TARGET_FILE:sinter>
    )
endif()

#[[
# standard build command
cmake -S . -B build/ -DCMAKE_BUILD_TYPE=Release
cmake --build build/ --parallel
]]