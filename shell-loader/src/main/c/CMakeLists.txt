cmake_minimum_required(VERSION 3.22)
project(loader CXX)

# An executable that exports its default-visibility symbols: termux-x11 runs it, programs can link against it or dlopen it.
add_executable(loader loader.cpp)
target_compile_options(loader PRIVATE -Wall -Werror -fno-exceptions -fno-rtti)
target_compile_definitions(loader PRIVATE
        LOADER_IMPL
        "APPLICATION_ID=\"${APPLICATION_ID}\""
        "CERTIFICATE=\"${CERTIFICATE}\""
        "COMMIT=\"${COMMIT}\"")
set_source_files_properties(loader.cpp PROPERTIES OBJECT_DEPENDS "${CERTIFICATE}")
string(REPLACE "armv7-a" "arm" HOSTTYPE "${CMAKE_SYSTEM_PROCESSOR}")
# Programs linked against the loader get its installed path as DT_NEEDED.
target_link_options(loader PRIVATE -s -nostdlib++ "-Wl,-soname,${TERMUX_PREFIX}/bin/termux-x11")
target_link_libraries(loader dl log)
set_target_properties(loader PROPERTIES ENABLE_EXPORTS TRUE CXX_VISIBILITY_PRESET hidden
        RUNTIME_OUTPUT_DIRECTORY "${OUTPUT_DIR}/${HOSTTYPE}")
