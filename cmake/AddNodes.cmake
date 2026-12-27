include(CMakeParseArguments)

function(GEN_NODES_JSON TARGET_NAME)
    set(options)
    set(oneValueArgs OUTPUT_JSON USERNAME PALETTE)
    set(multiValueArgs NODES_DIRS NODES_FILES CONVERSIONS_DIRS CONVERSIONS_FILES MANIFEST_DEPENDS)
    cmake_parse_arguments(GEN_NODES_JSON "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    # Convert each directory path to absolute if it is not already
    foreach(dir IN LISTS GEN_NODES_JSON_NODES_DIRS)
        if(NOT IS_ABSOLUTE "${dir}")
            get_filename_component(dir "${dir}" ABSOLUTE)
        endif()
        list(APPEND ABS_NODES_DIRS "${dir}")
    endforeach()

    foreach(file IN LISTS GEN_NODES_JSON_NODES_FILES)
        if(NOT IS_ABSOLUTE ("${file}"))
            get_filename_component(file "${file}" ABSOLUTE)
        endif()
        list(APPEND ABS_NODES_FILES "${file}")
    endforeach()

    foreach(dir IN LISTS GEN_NODES_JSON_CONVERSIONS_DIRS)
        if(NOT IS_ABSOLUTE ("${dir}"))
            get_filename_component(dir "${dir}" ABSOLUTE)
        endif()
        list(APPEND ABS_CONVERSIONS_DIRS "${dir}")
    endforeach()

    foreach(file IN LISTS GEN_NODES_JSON_CONVERSIONS_FILES)
        if(NOT IS_ABSOLUTE ("${file}"))
            get_filename_component(file "${file}" ABSOLUTE)
        endif()
        list(APPEND ABS_CONVERSIONS_FILES "${file}")
    endforeach()

    # Construct the command to call the Python script
    # Pass lists directly to CMake so they expand properly as multiple arguments
    set(COMMAND_ARGS ${Python3_EXECUTABLE} ${RZNODES_DIR}/cmake/nodes_json.py)
    if(GEN_NODES_JSON_PALETTE)
        get_filename_component(palette "${GEN_NODES_JSON_PALETTE}" ABSOLUTE)
        list(APPEND COMMAND_ARGS --palette "${palette}")
        list(APPEND GEN_NODES_JSON_MANIFEST_DEPENDS "${palette}")
    endif()

    if(ABS_NODES_DIRS)
        list(APPEND COMMAND_ARGS --nodes-dir)
        list(APPEND COMMAND_ARGS ${ABS_NODES_DIRS})
    endif()

    if(ABS_NODES_FILES)
        list(APPEND COMMAND_ARGS --nodes-files)
        list(APPEND COMMAND_ARGS ${ABS_NODES_FILES})
    endif()

    if(ABS_CONVERSIONS_DIRS)
        list(APPEND COMMAND_ARGS --conversions-dir)
        list(APPEND COMMAND_ARGS ${ABS_CONVERSIONS_DIRS})
    endif()

    if(ABS_CONVERSIONS_FILES)
        list(APPEND COMMAND_ARGS --conversions-files)
        list(APPEND COMMAND_ARGS ${ABS_CONVERSIONS_FILES})
    endif()

    if (GEN_NODES_JSON_USERNAME)
        list(APPEND COMMAND_ARGS --username ${GEN_NODES_JSON_USERNAME})
        # message(STATUS "[User name] " ${GEN_NODES_JSON_USERNAME})
    else()
        # message(STATUS "[User name] NOT SPECIFIED! Target " ${TARGET_NAME})
    endif ()

    list(APPEND COMMAND_ARGS --output ${GEN_NODES_JSON_OUTPUT_JSON})

    add_custom_command(
        OUTPUT ${GEN_NODES_JSON_OUTPUT_JSON}
        COMMAND ${COMMAND_ARGS}
        # One module can export several nodes. Editing an existing source
        # does not update the directory timestamp.
        DEPENDS ${ABS_NODES_DIRS} ${ABS_NODES_FILES} ${ABS_CONVERSIONS_DIRS} ${ABS_CONVERSIONS_FILES}
                ${GEN_NODES_JSON_MANIFEST_DEPENDS} ${RZNODES_DIR}/cmake/nodes_json.py
        COMMENT "Generating JSON file with node and conversion information"
    )

    add_custom_target(
        ${TARGET_NAME} ALL
        DEPENDS ${GEN_NODES_JSON_OUTPUT_JSON}
    )

endfunction()

function(add_nodes)
    cmake_parse_arguments(ARG "" "TARGET_NAME;JSON_DIR;PCH;PALETTE" "NO_PCH;SRC_DIRS;SRC_FILES;CONVERSION_DIRS;CONVERSION_FILES;DEP_LIBS;COMPILE_DEFS;COMPILE_OPTIONS;EXTRA_INCLUDE_DIRS" ${ARGN})

    if(NOT ARG_TARGET_NAME)
        message(FATAL_ERROR "add_nodes: TARGET_NAME not specified")
    endif()

    if(NOT ARG_SRC_DIRS)
        set(ARG_SRC_DIRS ${CMAKE_CURRENT_SOURCE_DIR})
    endif()

    foreach(src_dir IN LISTS ARG_SRC_DIRS)
        file(GLOB src_files ${src_dir}/*.cpp)
        list(APPEND ARG_SRC_FILES_IN_DIRS ${src_files})
    endforeach()

    foreach(conversion_dir IN LISTS ARG_CONVERSION_DIRS)
        file(GLOB conversion_files ${conversion_dir}/*.cpp)
        list(APPEND ARG_CONVERSION_IN_DIRS ${conversion_files})
    endforeach()


    set(ALL_THAT_NEEDS_TO_BE_COMPILED ${ARG_SRC_FILES_IN_DIRS} ${ARG_CONVERSION_IN_DIRS} ${ARG_SRC_FILES} ${ARG_CONVERSION_FILES})

    # Private PCH per family. Keep SDK consumers and dissimilar targets separate.
    set(pch_target "")
    if(MSVC AND RZNODE_SHARED_PCH AND ARG_PCH AND NOT TARGET Ruzino::nodes_core)
        set(pch_target "${ARG_TARGET_NAME}_pch")
        set(pch_source "${CMAKE_CURRENT_BINARY_DIR}/${pch_target}.cpp")
        file(GENERATE OUTPUT "${pch_source}" CONTENT "// PCH producer only.\n")
        list(PREPEND ALL_THAT_NEEDS_TO_BE_COMPILED "${pch_source}")
    endif()
    foreach(source ${ALL_THAT_NEEDS_TO_BE_COMPILED})
        get_filename_component(target_name ${source} NAME_WE)
        if(target_name STREQUAL pch_target)
            add_library(${target_name} OBJECT ${source})
        else()
            add_library(${target_name} MODULE ${source})
        endif()
        set_target_properties(${target_name} PROPERTIES
            ${OUTPUT_DIR}
            FOLDER "Nodes/${ARG_TARGET_NAME}"
        )
        # Use Ruzino::nodes_core if available (external build), otherwise nodes_core (internal build)
        if(TARGET Ruzino::nodes_core)
            target_link_libraries(${target_name} PUBLIC Ruzino::nodes_core ${ARG_DEP_LIBS})
        else()
            target_link_libraries(${target_name} PUBLIC nodes_core ${ARG_DEP_LIBS})
        endif()
        if(ARG_COMPILE_DEFS)
            target_compile_definitions(${target_name} PRIVATE ${ARG_COMPILE_DEFS})
        endif()
        if(ARG_COMPILE_OPTIONS)
            target_compile_options(${target_name} PRIVATE ${ARG_COMPILE_OPTIONS})
        endif()
        if(ARG_EXTRA_INCLUDE_DIRS)
            target_include_directories(${target_name} PRIVATE ${ARG_EXTRA_INCLUDE_DIRS})
        endif()
        # Suppress C4251 warning for MSVC
        if(MSVC)
            target_compile_options(${target_name} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/wd4251 /wd4996>)
        endif()

        if(target_name STREQUAL pch_target)
            target_compile_definitions(${target_name} PRIVATE RZNODE_MODULE_EXPORTS)
            target_precompile_headers(${target_name} PRIVATE "${ARG_PCH}")
            continue()
        elseif(pch_target AND NOT target_name IN_LIST ARG_NO_PCH)
            # Node DLLs export their C entry points explicitly.
            set_property(TARGET ${target_name} PROPERTY DEFINE_SYMBOL RZNODE_MODULE_EXPORTS)
            target_precompile_headers(${target_name} REUSE_FROM ${pch_target})
        endif()

        # Install the node module
        install(TARGETS ${target_name}
            LIBRARY DESTINATION bin
            RUNTIME DESTINATION bin
        )

        list(APPEND all_nodes ${target_name})
    endforeach()


    # When JSON_DIR is specified, the manifest goes to OUT_BINARY_DIR/<JSON_DIR>/
    # (in-repo: Binaries/<Build>/Plugins; SDK/external builds: <sdk>/bin/Plugins,
    # as set by RuzinoConfig.cmake) — the directory the host apps scan at startup.
    # When JSON_DIR is not specified, write to OUT_BINARY_DIR itself.
    if(ARG_JSON_DIR)
        set(_json_output_path "${OUT_BINARY_DIR}/${ARG_JSON_DIR}/${ARG_TARGET_NAME}.json")
    else()
        set(_json_output_path "${OUT_BINARY_DIR}/${ARG_TARGET_NAME}.json")
    endif()

    GEN_NODES_JSON(${ARG_TARGET_NAME}_json_target
        PALETTE ${ARG_PALETTE}
        MANIFEST_DEPENDS ${ARG_SRC_FILES_IN_DIRS} ${ARG_CONVERSION_IN_DIRS}
        NODES_DIRS ${ARG_SRC_DIRS}
        NODES_FILES ${ARG_SRC_FILES}
        CONVERSIONS_DIRS ${ARG_CONVERSION_DIRS}
        CONVERSIONS_FILES ${ARG_CONVERSION_FILES}
        OUTPUT_JSON ${_json_output_path}
    )
    set_target_properties(${ARG_TARGET_NAME}_json_target PROPERTIES FOLDER "Nodes/JSON")

    # Install the generated manifest so `cmake --install` populates
    # <prefix>/bin/Plugins/ next to the node DLLs (bin/). Without this, an
    # installed SDK ships no plugin descriptors and the host apps find no
    # nodes under ./Plugins.
    if(ARG_JSON_DIR)
        install(FILES ${_json_output_path}
            DESTINATION bin/${ARG_JSON_DIR}
        )
    else()
        install(FILES ${_json_output_path}
            DESTINATION bin
        )
    endif()

    add_library(${ARG_TARGET_NAME} INTERFACE)
    add_dependencies(${ARG_TARGET_NAME} ${all_nodes} ${all_conversions} ${ARG_TARGET_NAME}_json_target)
endfunction()


function(add_nodes_with_prefix)
    cmake_parse_arguments(ARG "" "TARGET_NAME;CUS_PREFIX" "SRC_DIRS;SRC_FILES;CONVERSION_DIRS;CONVERSION_FILES;DEP_LIBS;COMPILE_DEFS;COMPILE_OPTIONS;EXTRA_INCLUDE_DIRS" ${ARGN})

    if(NOT ARG_TARGET_NAME)
        message(FATAL_ERROR "add_nodes_with_prefix: TARGET_NAME not specified")
    endif()

    if(NOT ARG_CUS_PREFIX)
        message(FATAL_ERROR "add_nodes_with_prefix: CUS_PREFIX not specified")
    endif()

    if(NOT ARG_SRC_DIRS)
        set(ARG_SRC_DIRS ${CMAKE_CURRENT_SOURCE_DIR})
    endif()

    foreach(src_dir IN LISTS ARG_SRC_DIRS)
        file(GLOB src_files ${src_dir}/*.cpp)
        list(APPEND ARG_SRC_FILES_IN_DIRS ${src_files})
    endforeach()

    foreach(conversion_dir IN LISTS ARG_CONVERSION_DIRS)
        file(GLOB conversion_files ${conversion_dir}/*.cpp)
        list(APPEND ARG_CONVERSION_IN_DIRS ${conversion_files})
    endforeach()


    set(ALL_THAT_NEEDS_TO_BE_COMPILED ${ARG_SRC_FILES_IN_DIRS} ${ARG_CONVERSION_IN_DIRS} ${ARG_SRC_FILES} ${ARG_CONVERSION_FILES})

    foreach(source ${ALL_THAT_NEEDS_TO_BE_COMPILED})
        get_filename_component(target_name ${source} NAME_WE)
        add_library(${ARG_CUS_PREFIX}_${target_name} MODULE ${source})
        set_target_properties(${ARG_CUS_PREFIX}_${target_name} PROPERTIES ${OUTPUT_DIR})
        target_link_libraries(${ARG_CUS_PREFIX}_${target_name} PUBLIC nodes_core ${ARG_DEP_LIBS})
        if(ARG_COMPILE_DEFS)
            target_compile_definitions(${ARG_CUS_PREFIX}_${target_name} PRIVATE ${ARG_COMPILE_DEFS})
        endif()
        if(ARG_COMPILE_OPTIONS)
            target_compile_options(${ARG_CUS_PREFIX}_${target_name} PRIVATE ${ARG_COMPILE_OPTIONS})
        endif()
        if(ARG_EXTRA_INCLUDE_DIRS)
            target_include_directories(${ARG_CUS_PREFIX}_${target_name} PRIVATE ${ARG_EXTRA_INCLUDE_DIRS})
        endif()
        
        # Install the node module
        install(TARGETS ${ARG_CUS_PREFIX}_${target_name}
            LIBRARY DESTINATION bin
            RUNTIME DESTINATION bin
        )
        
        list(APPEND all_nodes ${ARG_CUS_PREFIX}_${target_name})
    endforeach()


    GEN_NODES_JSON(${ARG_CUS_PREFIX}_${ARG_TARGET_NAME}_json_target
            USERNAME ${ARG_CUS_PREFIX}
        NODES_DIRS ${ARG_SRC_DIRS}
        NODES_FILES ${ARG_SRC_FILES}
        CONVERSIONS_DIRS ${ARG_CONVERSION_DIRS}
        CONVERSIONS_FILES ${ARG_CONVERSION_FILES}
        OUTPUT_JSON ${OUT_BINARY_DIR}/${ARG_CUS_PREFIX}_${ARG_TARGET_NAME}.json
    )

    # Install the generated JSON file
    install(FILES ${OUT_BINARY_DIR}/${ARG_CUS_PREFIX}_${ARG_TARGET_NAME}.json
        DESTINATION bin
    )

    add_library(${ARG_CUS_PREFIX}_${ARG_TARGET_NAME} INTERFACE)
    add_dependencies(${ARG_CUS_PREFIX}_${ARG_TARGET_NAME} ${all_nodes} ${all_conversions} ${ARG_CUS_PREFIX}_${ARG_TARGET_NAME}_json_target)
endfunction()

