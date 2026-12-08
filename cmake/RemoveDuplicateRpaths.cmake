# Leaves one LC_RPATH entry RPATH where there are several, in EXECUTABLE and in every dylib in LIBS_DIR,
# and signs each file it changed again (ad hoc).
#   cmake -DEXECUTABLE=<path> -DLIBS_DIR=<dir> -DRPATH=<rpath> -P RemoveDuplicateRpaths.cmake
#
# dylibbundler rewrites every rpath of the files it fixes to its -p prefix. A sanitizer build links each
# of them with two more rpaths that clang adds for its runtime (@executable_path and the runtime's
# directory), so the executable and libprojectM carry the same rpath several times, and dyld refuses to
# load them: "duplicate LC_RPATH '@executable_path/../libs/'".

if(NOT EXECUTABLE OR NOT LIBS_DIR OR NOT RPATH)
    message(FATAL_ERROR "RemoveDuplicateRpaths.cmake needs EXECUTABLE, LIBS_DIR and RPATH.")
endif()

function(remove_duplicate_rpaths file)
    execute_process(
        COMMAND otool -l "${file}"
        OUTPUT_VARIABLE loadCommands
        RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "otool -l failed on ${file}.")
    endif()

    # An LC_RPATH entry reads "path <rpath> (offset <n>)".
    string(REGEX MATCHALL "path [^\n]* \\(offset [0-9]+\\)" entries "${loadCommands}")
    set(count 0)
    foreach(entry IN LISTS entries)
        string(REGEX REPLACE "^path (.*) \\(offset [0-9]+\\)$" "\\1" path "${entry}")
        if(path STREQUAL RPATH)
            math(EXPR count "${count} + 1")
        endif()
    endforeach()
    if(count LESS 2)
        return()
    endif()

    # Each -delete_rpath removes one entry.
    math(EXPR extra "${count} - 1")
    foreach(i RANGE 1 ${extra})
        execute_process(
            COMMAND install_name_tool -delete_rpath "${RPATH}" "${file}"
            RESULT_VARIABLE result
            ERROR_QUIET)
        if(NOT result EQUAL 0)
            message(FATAL_ERROR "install_name_tool could not delete rpath ${RPATH} from ${file}.")
        endif()
    endforeach()

    execute_process(
        COMMAND codesign --force --sign - "${file}"
        RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "codesign could not sign ${file} again.")
    endif()
    message(STATUS "Removed ${extra} duplicate rpath(s) ${RPATH} from ${file}.")
endfunction()

file(GLOB dylibs "${LIBS_DIR}/*.dylib")
foreach(file IN LISTS dylibs ITEMS "${EXECUTABLE}")
    remove_duplicate_rpaths("${file}")
endforeach()
