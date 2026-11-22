# The booth's stage modules, loaded into the cube's host. They reach into the
# cube widget and share its scene compositor (include/demo/scene.h),
# hence the root's include directories and -fno-access-control. Their headers
# are beside them in stage/; snippets/ holds the cube demo's scene_toggle.h,
# whose check that the cube's own context is current keeps the modules from
# running inside the cube's paint.
#
# The modules are written to the top of the build directory, beside the host
# and the cube's modules, where the launchers, the tests and a running host's
# module list name them.
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(BOOTH_STAGE_INCLUDES ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/snippets ${CMAKE_CURRENT_SOURCE_DIR}/stage
    ${CMAKE_CURRENT_BINARY_DIR}/generated)

# A fact the party service and the stage modules share is kept in one JSON
# file under plugins/. The service reads the file; the stage modules embed it
# as booth::<symbol> in generated/<header>, and a change to it reconfigures
# the build so that they are rebuilt with it.
function(booth_embed_json file header symbol)
    set(source ${CMAKE_CURRENT_SOURCE_DIR}/plugins/${file})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${source})
    file(READ ${source} BOOTH_EMBEDDED_JSON)
    file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/generated/${header}
         CONTENT "#pragma once\n// Generated from booth/plugins/${file}; edit that file.\nnamespace booth { inline constexpr char ${symbol}[] = R\"json(@BOOTH_EMBEDDED_JSON@)json\"; }\n"
         @ONLY)
endfunction()
# The song props (stage/themes.h).
booth_embed_json(song-themes.json song_themes_json.h songThemesJson)
# The scene's energy when nothing has set it, and how long a caption shows
# (stage/scene_defaults.h).
booth_embed_json(scene-defaults.json scene_defaults_json.h sceneDefaultsJson)

add_library(agent_snippet_party_stage MODULE stage/stage.cpp stage/stage_draw.cpp)
target_include_directories(agent_snippet_party_stage PRIVATE ${BOOTH_STAGE_INCLUDES})
target_link_libraries(agent_snippet_party_stage PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_party_stage PRIVATE -fno-access-control)
set_target_properties(agent_snippet_party_stage PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_party_stage")
agent_module(agent_snippet_party_stage)

add_library(agent_snippet_party_dance MODULE stage/dance.cpp)
target_include_directories(agent_snippet_party_dance PRIVATE ${BOOTH_STAGE_INCLUDES})
target_link_libraries(agent_snippet_party_dance PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_party_dance PRIVATE -fno-access-control)
set_target_properties(agent_snippet_party_dance PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_party_dance")
agent_module(agent_snippet_party_dance)

# A test build of the dance that joins the party's shared objects at a second
# identity (QTRA_SHARED_IDENTITY_VARIANT, include/agent/shared_object.h), so
# that tests/test_dance.py can run two builds of the registries in one host.
# The default build leaves it out; the stage suite builds it first
# (booth-test-builds below).
add_library(test_party_dance_layout_shift MODULE EXCLUDE_FROM_ALL tests/dance_layout_shift.cpp)
target_include_directories(test_party_dance_layout_shift PRIVATE ${BOOTH_STAGE_INCLUDES})
target_compile_definitions(test_party_dance_layout_shift PRIVATE QTRA_SHARED_IDENTITY_VARIANT=shift)
target_link_libraries(test_party_dance_layout_shift PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(test_party_dance_layout_shift PRIVATE -fno-access-control)
set_target_properties(test_party_dance_layout_shift PROPERTIES
    PREFIX "" OUTPUT_NAME "test_party_dance_layout_shift")
agent_module(test_party_dance_layout_shift)
# tests/test_dance.py requires the variant to be newer than the dance it is
# built from, so it links after the dance.
add_dependencies(test_party_dance_layout_shift agent_snippet_party_dance)

if(BUILD_TESTING AND Python3_Interpreter_FOUND)
    # The booth's Python packages are where service/deps.py says, which is the
    # same folder from every worktree of the clone. Both suites run with it on
    # their import path.
    execute_process(
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/service/deps.py
        OUTPUT_VARIABLE BOOTH_PYTHON_DEPS OUTPUT_STRIP_TRAILING_WHITESPACE
        COMMAND_ERROR_IS_FATAL ANY)
    if(NOT IS_DIRECTORY "${BOOTH_PYTHON_DEPS}")
        message(STATUS "The booth's Python packages are not installed in ${BOOTH_PYTHON_DEPS}; "
                       "booth/README.md says how to install them")
    endif()

    # The targets the stage suite uses that the default build leaves out,
    # built before it runs.
    add_test(NAME booth-test-builds
             COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target test_party_dance_layout_shift)
    set_tests_properties(booth-test-builds PROPERTIES FIXTURES_SETUP booth-test-builds)

    # The stage, dance and window toggle tests, which start private hosts of
    # this configuration's build: one ctest test per file, booth-stage-tests.<file>,
    # so `ctest -R booth-stage-tests` runs them all, `-j` runs them side by side,
    # and each has a time limit of its own. Their hosts run below the live
    # ones (tools/private_display.py): all the files in one test reached
    # ctest's default limit of 1500 seconds in test_stage.py, and on their own
    # test_stage.py took 886 seconds and test_dance.py 976, side by side at a
    # load of about 9, so each file has BOOTH_STAGE_TEST_SECONDS.
    set(BOOTH_STAGE_TEST_SECONDS 3600)
    file(GLOB booth_stage_test_files CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_*.py)
    foreach(test_file IN LISTS booth_stage_test_files)
        get_filename_component(test_module ${test_file} NAME_WE)
        string(REGEX REPLACE "^test_" "" test_name ${test_module})
        add_test(NAME booth-stage-tests.${test_name}
                 COMMAND ${Python3_EXECUTABLE} -m unittest discover
                         -s ${CMAKE_CURRENT_SOURCE_DIR}/tests -p "${test_module}.py" -v)
        set_tests_properties(booth-stage-tests.${test_name} PROPERTIES
            FIXTURES_REQUIRED booth-test-builds TIMEOUT ${BOOTH_STAGE_TEST_SECONDS} ENVIRONMENT
            "PYTHONPATH=${BOOTH_PYTHON_DEPS}:${PROJECT_SOURCE_DIR}/tools;BOOTH_PYTHON_DEPS=${BOOTH_PYTHON_DEPS};RUNTIME_AGENT_TEST_BUILD_DIR=${CMAKE_BINARY_DIR}")
    endforeach()

    # The request service, its desk, launcher and helpers, without a display.
    add_test(NAME booth-service-tests
             COMMAND ${Python3_EXECUTABLE} -m unittest discover
                     -s ${CMAKE_CURRENT_SOURCE_DIR}/service -p "test_*.py" -v)
    set_tests_properties(booth-service-tests PROPERTIES ENVIRONMENT
        "PYTHONPATH=${BOOTH_PYTHON_DEPS};BOOTH_PYTHON_DEPS=${BOOTH_PYTHON_DEPS}")
endif()
