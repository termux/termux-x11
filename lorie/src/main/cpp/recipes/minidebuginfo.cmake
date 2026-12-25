# Embeds MiniDebugInfo (an xz-compressed symbol table of the functions missing from .dynsym) as .gnu_debugdata,
# so tombstones and debuggerd backtraces show function names even after the library is stripped.
# Usage: cmake -DLIBRARY=<lib.so> -DNM=<llvm-nm> -DOBJCOPY=<llvm-objcopy> -P minidebuginfo.cmake

function(run)
    execute_process(COMMAND ${ARGV} COMMAND_ERROR_IS_FATAL ANY)
endfunction()

function(functions result)
    execute_process(COMMAND "${NM}" ${ARGN} --defined-only --format=posix "${LIBRARY}"
            OUTPUT_VARIABLE output COMMAND_ERROR_IS_FATAL ANY)
    string(REGEX MATCHALL "[^ \n]+ [Tt] " names "${output}")
    list(TRANSFORM names REPLACE " . $" "")
    set(${result} ${names} PARENT_SCOPE)
endfunction()

functions(keep)
functions(exported -D)
list(REMOVE_ITEM keep ${exported})
list(JOIN keep "\n" keep)

set(tmp "${LIBRARY}.minidebuginfo")
file(MAKE_DIRECTORY "${tmp}")
file(WRITE "${tmp}/keep" "${keep}\n")
run("${OBJCOPY}" --only-keep-debug "${LIBRARY}" "${tmp}/mini")
run("${OBJCOPY}" --strip-debug --remove-section=.comment --remove-section=.gdb_index
        "--keep-symbols=${tmp}/keep" --strip-unneeded "${tmp}/mini")
file(ARCHIVE_CREATE OUTPUT "${tmp}/mini.xz" PATHS "${tmp}/mini" FORMAT raw COMPRESSION XZ COMPRESSION_LEVEL 9)
run("${OBJCOPY}" --remove-section=.gnu_debugdata "--add-section=.gnu_debugdata=${tmp}/mini.xz" "${LIBRARY}")
file(REMOVE_RECURSE "${tmp}")
