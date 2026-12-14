# apply_patch(<dir> <patch>)
#
# Applies the unified diff <patch> (-p1, no fuzz) to the source tree <dir>. A
# patch whose reverse applies cleanly counts as applied and is skipped. A
# patch that applies neither way stops the configure run before any file
# changes; the message names how to restore <dir> to its pristine state
# (needed when <dir> carries an older version of the patch): the git
# commands when <dir> is the top of a git work tree (a submodule), otherwise
# removing <dir> so that the component manager fetches it again. Nothing is
# restored automatically. In project mode a change of <patch> reruns the
# configure step. Works in project and script mode (cmake -P).
function(apply_patch dir patch)
    get_filename_component(name "${patch}" NAME)
    if(NOT CMAKE_SCRIPT_MODE_FILE)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}")
    endif()
    execute_process(
        COMMAND patch -p1 -R -f -F0 -s --dry-run -d "${dir}" -i "${patch}"
        RESULT_VARIABLE reverse_result
        OUTPUT_QUIET ERROR_QUIET
    )
    if(reverse_result EQUAL 0)
        return()
    endif()
    execute_process(
        COMMAND patch -p1 -N -f -F0 -s --dry-run -d "${dir}" -i "${patch}"
        RESULT_VARIABLE check_result
        OUTPUT_VARIABLE check_output
        ERROR_VARIABLE check_output
    )
    if(NOT check_result EQUAL 0)
        execute_process(
            COMMAND git -C "${dir}" rev-parse --show-toplevel
            RESULT_VARIABLE git_result
            OUTPUT_VARIABLE git_top
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        get_filename_component(dir_real "${dir}" REALPATH)
        if(git_result EQUAL 0)
            get_filename_component(git_top "${git_top}" REALPATH)
        endif()
        if(git_result EQUAL 0 AND git_top STREQUAL dir_real)
            set(restore
                "restore its checked-out state (this discards every local change in it) "
                "and build again:\n"
                "  git -C \"${dir}\" checkout -- . && git -C \"${dir}\" clean -fd\n")
        else()
            set(restore
                "remove it (the component manager fetches it again) and build again:\n"
                "  rm -rf \"${dir}\"\n")
        endif()
        message(FATAL_ERROR
            "${name} does not apply to ${dir}:\n${check_output}"
            "If ${dir} carries an older version of the patches, " ${restore})
    endif()
    execute_process(
        COMMAND patch -p1 -N -f -F0 -s -d "${dir}" -i "${patch}"
        RESULT_VARIABLE apply_result
    )
    if(NOT apply_result EQUAL 0)
        message(FATAL_ERROR "${name}: patch failed in ${dir}")
    endif()
    message(STATUS "${name} applied to ${dir}")
endfunction()
