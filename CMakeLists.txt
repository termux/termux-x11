cmake_minimum_required(VERSION 3.22)
project(termux-x11 CXX)

# Builds and installs termux-x11 and termux-x11-preference into a Termux prefix; the app itself is built with Gradle.
set(APPLICATION_ID "com.termux.x11" CACHE STRING "Package name of the termux-x11 app")
set(KEYSTORE "${CMAKE_CURRENT_SOURCE_DIR}/lorie-app/testkey_untrusted.jks" CACHE FILEPATH "Keystore the app is signed with")
set(TERMUX_PREFIX "${CMAKE_INSTALL_PREFIX}" CACHE PATH "Prefix termux-x11 is installed to")
if (NOT DEFINED COMMIT AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
    execute_process(COMMAND git rev-parse HEAD WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            OUTPUT_VARIABLE COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
endif ()
if (NOT COMMIT)
    set(COMMIT "NO_COMMIT")
endif ()

add_subdirectory(shell-loader/src/main/c)

install(PROGRAMS "$<TARGET_FILE:loader>" DESTINATION bin RENAME termux-x11)
install(CODE "file(CREATE_LINK termux-x11 \"\$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/bin/termux-x11-preference\" SYMBOLIC)")
