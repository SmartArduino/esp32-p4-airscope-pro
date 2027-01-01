# Writes the vendor files changed by esp-idf.patch to OUT_DIR. The submodule itself stays clean.
# Call: patch_vendor(<vendor dir> <output dir>)
function(patch_vendor vendor_dir out_dir)
    set(patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/esp-idf.patch")
    file(STRINGS "${patch}" headers REGEX "^\\+\\+\\+ b/")
    set(work "${out_dir}/tmp")
    file(REMOVE_RECURSE "${work}")

    foreach(header IN LISTS headers)
        string(REGEX REPLACE "^\\+\\+\\+ b/" "" name "${header}")
        configure_file("${vendor_dir}/${name}" "${work}/${name}" @ONLY NEWLINE_STYLE UNIX)
        list(APPEND names "${name}")
    endforeach()

    # Without the ceiling, git finds the surrounding repository and silently skips files outside its index
    get_filename_component(ceiling "${work}" DIRECTORY)
    find_package(Git REQUIRED QUIET)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env "GIT_CEILING_DIRECTORIES=${ceiling}"
                "${GIT_EXECUTABLE}" apply --ignore-whitespace --whitespace=nowarn "${patch}"
        WORKING_DIRECTORY "${work}" RESULT_VARIABLE result ERROR_VARIABLE error)

    foreach(name IN LISTS names)
        file(STRINGS "${work}/${name}" marker REGEX "\\[PLATFORM\\]" LIMIT_COUNT 1)
        if(result OR NOT marker)
            message(FATAL_ERROR "esp-idf.patch does not fit ${vendor_dir}/${name}. Is the submodule at the "
                                "pinned commit? Run: git submodule update --init\n${error}")
        endif()
        get_filename_component(dir "${out_dir}/${name}" DIRECTORY)
        file(MAKE_DIRECTORY "${dir}")
        execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${work}/${name}" "${out_dir}/${name}")
    endforeach()
    file(REMOVE_RECURSE "${work}")
endfunction()
