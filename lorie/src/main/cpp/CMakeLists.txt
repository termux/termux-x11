cmake_minimum_required(VERSION 3.22)
project(lorie)

set(can_use_assembler TRUE)
enable_language(ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_BUILD_TYPE RelWithDebInfo)

include(TestBigEndian)
include(CheckIncludeFile)
include(CheckSourceCompiles)
include(CheckCCompilerFlag)
include(CheckSymbolExists)
include(CheckFunctionExists)
include(CheckTypeSize)

# The NDK ships its own Python, python3/bin/python3 or python3/python.exe on Windows; any other one is a fallback
find_program(PYTHON NAMES python3 python PATHS "${ANDROID_TOOLCHAIN_ROOT}/python3/bin" "${ANDROID_TOOLCHAIN_ROOT}/python3" NO_DEFAULT_PATH)
find_program(PYTHON NAMES python3 python REQUIRED)
if (CMAKE_HOST_WIN32)
    include(FetchContent)
    FetchContent_Declare(winflexbison
            URL https://github.com/lexxmark/winflexbison/releases/download/v2.5.26/win_flex_bison-2.5.26.zip
            URL_HASH SHA256=d6b348e63ef2a1101298ace92f70db4ce917af9ac85afd4e822bea9aa7f9e18a)
    FetchContent_MakeAvailable(winflexbison)
    set(BISON_EXECUTABLE "${winflexbison_SOURCE_DIR}/win_bison.exe")
endif ()
find_package(BISON REQUIRED)

# On Windows it finds the patch of Git for Windows
find_package(Patch REQUIRED)

# Applies the patch unless it is applied already
function(target_apply_patch patch_target d p)
    execute_process(COMMAND "${Patch_EXECUTABLE}" -p1 -d "${d}" -i "${p}" -R -f --dry-run
            RESULT_VARIABLE not_applied OUTPUT_QUIET ERROR_QUIET)
    if (not_applied)
        execute_process(COMMAND "${Patch_EXECUTABLE}" -p1 -N -d "${d}" -i "${p}" -r - COMMAND_ERROR_IS_FATAL ANY)
    endif ()
endfunction()

set(test_compile_options
        "-Wall"
        "-Wpointer-arith"
        "-Wmissing-declarations"
        "-Wformat=2"
        "-Winvalid-pch"
        "-Wstrict-prototypes"
        "-Wmissing-prototypes"
        "-Wnested-externs"
        "-Wbad-function-cast"
        "-Wold-style-definition"
        "-Wunused"
        "-Wuninitialized"
        "-Wshadow"
        "-Wmissing-noreturn"
        "-Wmissing-format-attribute"
        "-Wredundant-decls"
        "-Wlogical-op"
        "-Werror=implicit"
        "-Werror=nonnull"
        "-Werror=init-self"
        "-Werror=main"
        "-Werror=missing-braces"
        "-Werror=sequence-point"
        "-Werror=return-type"
        "-Werror=trigraphs"
        "-Werror=array-bounds"
        "-Werror=write-strings"
        "-Werror=address"
        "-Werror=int-to-pointer-cast"
        "-Werror=pointer-to-int-cast"
        "-fno-strict-aliasing"
        "-Wno-unused-but-set-variable"
        "-Wno-unused-parameter"
        "-Wno-unused-variable"
        "-Wno-unused-function"
        "-Wno-missing-prototypes"
        "-Wno-macro-redefined"
        "-Wno-uninitialized"
        "-Wno-shadow")

set(CMAKE_REQUIRED_QUIET_OLD ${CMAKE_REQUIRED_QUIET})
set(CMAKE_REQUIRED_QUIET 1)
set(common_compile_options)
set(I 0)
foreach (option ${test_compile_options})
    check_c_compiler_flag(${option} COMPILER_TEST_${I})
    if (COMPILER_TEST_${I})
        set(common_compile_options ${common_compile_options} ${option})
    endif()
    MATH(EXPR I "${I}+1")
endforeach ()
set(CMAKE_REQUIRED_QUIET ${CMAKE_REQUIRED_QUIET_OLD})

foreach(project xorgproto fontenc md pixman xshmfence Xdmcp Xau Xfont2 xkbcomp xserver)
    include(recipes/${project}.cmake)
endforeach()

add_library(lorie-drm-shim SHARED "lorie/drm/evdev.c" "lorie/drm/fs.c" "lorie/drm/kms.c" "lorie/drm/udev.c" "lorie/drm/wlr.c")
target_compile_options(lorie-drm-shim PRIVATE "-Wall" "-Wno-unused-result")
target_link_libraries(lorie-drm-shim dl)
