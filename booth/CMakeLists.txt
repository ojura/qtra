# This file builds the booth's stage modules, and the cube's host loads them.
# The modules reach into the cube widget and share its scene compositor
# (include/demo/scene.h), so they are built with the root's include
# directories and -fno-access-control. Their headers are beside them in
# stage/. The guard that keeps their callbacks out of the cube's paint is
# party::drawingGuard (stage/des_commands.h), and it asks
# qtra::drawingWidget() (include/agent/painting.h).
#
# The modules are written to the top of the build directory, beside the host
# and the cube's modules, because the launchers, the tests and a running
# host's module list refer to them there.
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(BOOTH_STAGE_INCLUDES ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/stage
    ${CMAKE_CURRENT_BINARY_DIR}/generated)

# Each fact shared by the party service and the stage modules is kept in one
# JSON file under plugins/. The service reads the file, and the stage modules
# embed it as booth::<symbol> in generated/<header>. A change to the file
# reconfigures the build, so the modules are rebuilt with it.
function(booth_embed_json file header symbol)
    set(source ${CMAKE_CURRENT_SOURCE_DIR}/plugins/${file})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${source})
    file(READ ${source} BOOTH_EMBEDDED_JSON)
    file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/generated/${header}
         CONTENT "#pragma once\n// Generated from booth/plugins/${file}; edit that file.\nnamespace booth { inline constexpr char ${symbol}[] = R\"json(@BOOTH_EMBEDDED_JSON@)json\"; }\n"
         @ONLY)
endfunction()
# The list of song props, read in stage/themes.h.
booth_embed_json(song-themes.json song_themes_json.h songThemesJson)
# The scene's default energy and the rule for how long a caption shows, read
# in stage/scene_defaults.h.
booth_embed_json(scene-defaults.json scene_defaults_json.h sceneDefaultsJson)
# The scene's effects and their bits in scene.effect, read in
# stage/scene_effects.h.
booth_embed_json(scene-effects.json scene_effects_json.h sceneEffectsJson)

add_library(agent_snippet_party_stage MODULE stage/stage.cpp stage/stage_draw.cpp)
target_include_directories(agent_snippet_party_stage PRIVATE ${BOOTH_STAGE_INCLUDES})
target_link_libraries(agent_snippet_party_stage PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_party_stage PRIVATE -fno-access-control)
set_target_properties(agent_snippet_party_stage PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_party_stage")
# Use the native feedback protocol when the Qt Wayland interface and the
# protocol development files are available.
find_package(Qt6GuiPrivate QUIET)
find_program(BOOTH_WAYLAND_SCANNER wayland-scanner)
find_file(BOOTH_PRESENTATION_XML presentation-time.xml
    PATH_SUFFIXES share/wayland-protocols/stable/presentation-time)
if(PkgConfig_FOUND)
    pkg_check_modules(BOOTH_WAYLAND QUIET IMPORTED_TARGET wayland-client)
endif()
get_target_property(BOOTH_QT_GUI_FEATURES Qt6::Gui QT_ENABLED_PUBLIC_FEATURES)
if("wayland" IN_LIST BOOTH_QT_GUI_FEATURES AND TARGET Qt6::GuiPrivate AND TARGET PkgConfig::BOOTH_WAYLAND
   AND BOOTH_WAYLAND_SCANNER AND BOOTH_PRESENTATION_XML)
    set(BOOTH_PRESENTATION_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/generated/presentation-time-code.inc)
    set(BOOTH_PRESENTATION_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/presentation-time-client.h)
    add_custom_command(OUTPUT ${BOOTH_PRESENTATION_SOURCE} ${BOOTH_PRESENTATION_HEADER}
        COMMAND ${BOOTH_WAYLAND_SCANNER} private-code ${BOOTH_PRESENTATION_XML} ${BOOTH_PRESENTATION_SOURCE}
        COMMAND ${BOOTH_WAYLAND_SCANNER} client-header ${BOOTH_PRESENTATION_XML} ${BOOTH_PRESENTATION_HEADER}
        DEPENDS ${BOOTH_PRESENTATION_XML} VERBATIM)
    target_sources(agent_snippet_party_stage PRIVATE ${BOOTH_PRESENTATION_SOURCE} ${BOOTH_PRESENTATION_HEADER})
    # The generated files hold only the protocol's C code and do not declare
    # any Qt class, so AUTOMOC skips them. That also keeps their generation
    # out of the stage's autogen step, so the build oracle can run that step
    # alone (ninja_autogen_command in tools/compile_snippet.py).
    set_source_files_properties(${BOOTH_PRESENTATION_SOURCE} ${BOOTH_PRESENTATION_HEADER}
        PROPERTIES SKIP_AUTOGEN ON)
    target_link_libraries(agent_snippet_party_stage PRIVATE Qt6::GuiPrivate PkgConfig::BOOTH_WAYLAND)
    target_compile_definitions(agent_snippet_party_stage PRIVATE QTRA_WAYLAND_PRESENTATION)
endif()
agent_module(agent_snippet_party_stage)

add_library(agent_snippet_party_dance MODULE stage/dance.cpp)
target_include_directories(agent_snippet_party_dance PRIVATE ${BOOTH_STAGE_INCLUDES})
target_link_libraries(agent_snippet_party_dance PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_party_dance PRIVATE -fno-access-control)
set_target_properties(agent_snippet_party_dance PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_party_dance")
agent_module(agent_snippet_party_dance)

# The songs ahead as planets orbiting the playing song (stage/song_orbits.cpp).
# It adds its entry to the Cube menu as the cube's scene modules do
# (snippets/scene_toggle.h).
add_library(agent_snippet_song_orbits MODULE stage/song_orbits.cpp)
target_include_directories(agent_snippet_song_orbits PRIVATE ${BOOTH_STAGE_INCLUDES} ${PROJECT_SOURCE_DIR}/snippets)
target_link_libraries(agent_snippet_song_orbits PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_song_orbits PRIVATE -fno-access-control)
set_target_properties(agent_snippet_song_orbits PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_song_orbits")
agent_module(agent_snippet_song_orbits)

# test_party_dance_layout_shift is a test build of the dance that joins the
# party's shared objects at a second identity (QTRA_SHARED_IDENTITY_VARIANT,
# include/agent/shared_object.h), so that tests/test_dance.py can run two
# builds of the registries in one host. The dance tests build the variant
# before starting their private hosts.
add_library(test_party_dance_layout_shift MODULE EXCLUDE_FROM_ALL tests/dance_layout_shift.cpp)
target_include_directories(test_party_dance_layout_shift PRIVATE ${BOOTH_STAGE_INCLUDES})
target_compile_definitions(test_party_dance_layout_shift PRIVATE QTRA_SHARED_IDENTITY_VARIANT=shift)
target_link_libraries(test_party_dance_layout_shift PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(test_party_dance_layout_shift PRIVATE -fno-access-control)
set_target_properties(test_party_dance_layout_shift PROPERTIES
    PREFIX "" OUTPUT_NAME "test_party_dance_layout_shift")
agent_module(test_party_dance_layout_shift)
# The registry tests load both builds of the dance.
add_dependencies(test_party_dance_layout_shift agent_snippet_party_dance)

if(BUILD_TESTING AND Python3_Interpreter_FOUND)
    # These test generations change only the drawing. They use the installed
    # module's runtime sources and flags, and CMake recompiles them when those
    # change.
    function(drawing_test_generation target module runtime renderer)
        add_library(${target} MODULE EXCLUDE_FROM_ALL ${runtime} ${renderer})
        target_include_directories(${target} PRIVATE $<TARGET_PROPERTY:${module},INCLUDE_DIRECTORIES>)
        target_link_libraries(${target} PRIVATE $<TARGET_PROPERTY:${module},LINK_LIBRARIES>)
        target_compile_options(${target} PRIVATE -fno-access-control)
        target_compile_definitions(${target} PRIVATE $<TARGET_PROPERTY:${module},COMPILE_DEFINITIONS>)
        if(module STREQUAL "agent_snippet_party_stage" AND BOOTH_PRESENTATION_SOURCE)
            target_sources(${target} PRIVATE ${BOOTH_PRESENTATION_SOURCE} ${BOOTH_PRESENTATION_HEADER})
        endif()
        set_target_properties(${target} PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        agent_module(${target})
    endfunction()
    find_package(X11 QUIET)
    if(TARGET agent_snippet_audio_pulse AND TARGET X11::Xcomposite AND TARGET X11::Xfixes AND TARGET X11::Xrender)
        add_executable(test_booth_presenter EXCLUDE_FROM_ALL tests/present_cube_window.cpp)
        target_link_libraries(test_booth_presenter PRIVATE X11::X11 X11::Xcomposite X11::Xfixes X11::Xrender)
        set_target_properties(test_booth_presenter PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        drawing_test_generation(test_audio_draw agent_snippet_audio_pulse
            ${PROJECT_SOURCE_DIR}/snippets/audio_pulse.cpp tests/marked_audio.cpp)
        drawing_test_generation(test_stage_draw agent_snippet_party_stage stage/stage.cpp tests/marked_stage.cpp)
        add_custom_target(booth-visual-test-builds DEPENDS test_booth_presenter test_audio_draw test_stage_draw
            qt_runtime_cube agent_snippet_audio_pulse agent_snippet_party_stage agent_snippet_orbit_sphere agent_snippet_mobius_ring)
    endif()

    # service/deps.py prints the folder of the booth's Python packages, and
    # the folder is the same from every worktree of the clone. Both suites run
    # with it on their import path.
    execute_process(
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/service/deps.py
        OUTPUT_VARIABLE BOOTH_PYTHON_DEPS OUTPUT_STRIP_TRAILING_WHITESPACE
        COMMAND_ERROR_IS_FATAL ANY)
    if(NOT IS_DIRECTORY "${BOOTH_PYTHON_DEPS}")
        message(STATUS "The booth's Python packages are not installed in ${BOOTH_PYTHON_DEPS}; "
                       "booth/README.md says how to install them")
    endif()

    # Each file runs against a private host of this build and gets its own
    # time limit. The longer suites can exceed CTest's default timeout when
    # several software-rendered hosts are drawing at once.
    set(BOOTH_STAGE_TEST_SECONDS 3600)
    file(GLOB booth_stage_test_files CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_*.py)
    foreach(test_file IN LISTS booth_stage_test_files)
        get_filename_component(test_module ${test_file} NAME_WE)
        string(REGEX REPLACE "^test_" "" test_name ${test_module})
        if(test_name STREQUAL "visual_reload" AND (NOT TARGET booth-visual-test-builds OR
                NOT RUNTIME_AGENT_CAN_RECORD OR CMAKE_INTERPROCEDURAL_OPTIMIZATION))
            continue()
        endif()
        add_test(NAME booth-stage-tests.${test_name}
                 COMMAND ${Python3_EXECUTABLE} -m unittest discover
                         -s ${CMAKE_CURRENT_SOURCE_DIR}/tests -p "${test_module}.py" -v)
        set_tests_properties(booth-stage-tests.${test_name} PROPERTIES
            TIMEOUT ${BOOTH_STAGE_TEST_SECONDS} ENVIRONMENT
            "PYTHONPATH=${BOOTH_PYTHON_DEPS}:${PROJECT_SOURCE_DIR}/tools;BOOTH_PYTHON_DEPS=${BOOTH_PYTHON_DEPS};RUNTIME_AGENT_TEST_BUILD_DIR=${CMAKE_BINARY_DIR}")
    endforeach()
    # The window switcher's tests wait for a test host to answer requests, and
    # the host answers between frames. In a run beside other test files, a
    # test host at niceness 10 left every request unanswered for 2 s at a time
    # over 15 s, so ctest runs this file alone (RUN_SERIAL).
    set_tests_properties(booth-stage-tests.window_toggle PROPERTIES RUN_SERIAL TRUE)

    # booth-service-tests tests the request service, its desk, its launcher
    # and its helpers, without a display.
    add_test(NAME booth-service-tests
             COMMAND ${Python3_EXECUTABLE} -m unittest discover
                     -s ${CMAKE_CURRENT_SOURCE_DIR}/service -p "test_*.py" -v)
    set_tests_properties(booth-service-tests PROPERTIES ENVIRONMENT
        "PYTHONPATH=${BOOTH_PYTHON_DEPS};BOOTH_PYTHON_DEPS=${BOOTH_PYTHON_DEPS}")

    # The files whose change each test checks (test_covers in the top-level
    # CMakeLists.txt). The stage tests run the booth's modules in a host of
    # this build and use the service's window switcher and launcher.
    test_covers(booth-service-tests "booth/service/**" "booth/*.py" "booth/plugins/**" "booth/seeds/**"
                "tools/**")
    get_property(booth_tests DIRECTORY PROPERTY TESTS)
    list(REMOVE_ITEM booth_tests booth-service-tests)
    foreach(test IN LISTS booth_tests)
        test_covers(${test} ${HOST_COVERS} "tools/**" "booth/stage/**" "booth/tests/**" "booth/plugins/**"
                    "booth/seeds/**" "booth/service/**" "booth/CMakeLists.txt")
    endforeach()
endif()
