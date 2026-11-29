cmake_minimum_required(VERSION 3.21)

project(QtRuntimeAgentDemo VERSION 0.1.0 LANGUAGES CXX)

include(CTest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# Generate moc includes relative to the target's include directories, not
# relative to whichever binary directory contains the generated .cpp file.
set(CMAKE_AUTOMOC_PATH_PREFIX ON)

# Keep checkout and build paths out of debug information and __FILE__. Put the
# build mapping last so it takes precedence for a build inside the source tree.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options("-ffile-prefix-map=${PROJECT_SOURCE_DIR}=/qtra/source"
                        "-ffile-prefix-map=${PROJECT_BINARY_DIR}=/qtra/build")
endif()

option(BUILD_HOTPATCH_SELFTEST "Build the standalone raw hotpatch self-test" ON)
option(ENABLE_CET "Build x86-64 code with Intel CET/IBT landing pads" OFF)

# PATCH_READY keeps the build evidence used to decide whether replacing a
# function is safe.
#
# The decision needs three facts: whether callers could see the body, whether
# the entry has one name, and whether the compiler made copies of the function.
# The compiler knows all three at build time. The optimized binary keeps the
# names at each address and the symbols of clones, but it does not record
# which callers could see the body or where the body was inlined. The build
# therefore keeps the evidence beside the artifacts and the compile database,
# and the tools do not have to rediscover it later from the code in memory.
#
# Split DWARF keeps the debug information out of the running binary, and the
# binary stays optimized. The clone dumps record inlining and specialization
# directly, in a form that can be read without a DWARF reader.
option(PATCH_READY "Keep the build evidence a coverage decision needs" OFF)
if(PATCH_READY)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
        # GCC 13.3 may hash a compiler pointer into a split unit's ID when a
        # DW_OP_entry_value goes into that ID, so the binary's build ID can
        # differ between two builds in the same directory. Variable tracking
        # stays on anyway, because debugging optimized code needs it.
        #
        # The tools prove that a tree reproduces the host by compiling its
        # units with -ffunction-sections and comparing each function with the
        # host's copy. GCC 14 aligns some labels inside a function to 32 or 64
        # bytes, more than the function's own 16, so the padding before such a
        # label depends on the function's position. With a section for each
        # function, the linker places the function at its section's alignment,
        # and the host and the reproduction have the same padding.
        add_compile_options(-g -gsplit-dwarf -fdump-ipa-clones -ffunction-sections)
    else()
        message(FATAL_ERROR "PATCH_READY currently requires GCC")
    endif()
endif()

# Coverage decisions are read from manifests written after the link, because
# each manifest contains the build id of the described binary. There is one
# file per build id in a folder beside the executable, so a rebuild leaves the
# manifest of a host that is still running in place. The folder's name is set
# only here: the runtime gets it as a compile definition of
# coverage_manifest.cpp (coverageManifestPath), and the build writes each
# executable's manifests into that folder beside the executable
# ($<TARGET_FILE_DIR:...>), where the runtime looks for them. The file
# last-build-id in the folder records the build id analysed last, and the
# build depends on that file.
set(RUNTIME_AGENT_COVERAGE_FOLDER "patch-coverage" CACHE STRING
    "Folder beside an executable that holds its coverage manifests")
set_property(SOURCE src/agent/coverage_manifest.cpp APPEND PROPERTY COMPILE_DEFINITIONS
             "RUNTIME_AGENT_COVERAGE_FOLDER=\"${RUNTIME_AGENT_COVERAGE_FOLDER}\"")

# The build sets branch protection explicitly, both on and off.
#
# Distributions configure GCC with -fcf-protection=full by default, so a build
# that does not set the option emits landing pads and has the IBT property
# note. A preset meant as the control for the CET preset has to ask for
# -fcf-protection=none explicitly. Otherwise the two presets produce the same
# binary, and comparing them does not show the effect of CET: without the
# explicit option, both binaries had 2612 endbr64 instructions and the same
# note.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    if(ENABLE_CET)
        add_compile_options(-fcf-protection=full)
        add_link_options(-fcf-protection=full)
    else()
        add_compile_options(-fcf-protection=none)
        add_link_options(-fcf-protection=none)
    endif()
elseif(ENABLE_CET)
    message(FATAL_ERROR "ENABLE_CET currently requires GCC/Clang on x86-64")
endif()

# These options prepare a function for entry replacement.
#
# Three separate compile options are needed. The build sets all of them, and
# the target's source does not, because the tooling has to work on
# applications that were not written for it.
#
#   -fpatchable-function-entry  reserves a NOP area for the redirect. Without
#                               the area, the patcher has to relocate real
#                               instructions to make room for the redirect.
#   -fno-lto                    keeps this an ordinary object, so callers in
#                               other translation units see only the
#                               declaration. A caller therefore cannot assume
#                               that this body leaves a register untouched,
#                               and a replacement may change that register.
#                               Without -fno-lto, the LTO presets would remove
#                               that object boundary.
#   -fno-ipa-icf                stops the compiler from folding the body
#                               together with an identical one. Folding would
#                               leave two names for one entry, and the patched
#                               function would be ambiguous.
#
# This is weaker than GCC's noipa attribute: noipa is set per function, and it
# also turns off interprocedural optimizations that GCC adds in later
# versions. The options are enough here because cube_step.cpp does not contain
# callers of the function, so the object boundary separates the function from
# every caller. A target whose callers share a translation unit needs a
# compiler plugin or a much broader build profile.
#
# RUNTIME_AGENT_PATCH_AREA_BYTES is set only here. The flag reserves the area,
# and the generated header tells the code that resolves the site how large the
# area is, so both always use the same size. It is not a cache entry: a cached
# value would survive a change here, so an existing build directory would keep
# reserving the old size while the code that resolves the site expects the new
# one. The size follows from the encoding and is not a setting to tune: a
# gateway is 13 bytes and its continuation is 4.
set(RUNTIME_AGENT_PATCH_AREA_BYTES 20)
if(RUNTIME_AGENT_PATCH_AREA_BYTES LESS 17)
    message(FATAL_ERROR
        "a gateway needs 13 bytes and its ENDBR64 continuation needs 4, so the prepared "
        "area cannot be smaller than 17")
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    set_source_files_properties(src/cube_step.cpp tests/patch_service_selftest_twin.cpp PROPERTIES COMPILE_OPTIONS
        "-fpatchable-function-entry=${RUNTIME_AGENT_PATCH_AREA_BYTES},0;-fno-lto;-fno-ipa-icf")
endif()

configure_file(
    "${CMAKE_SOURCE_DIR}/src/agent/patch_area.h.in"
    "${CMAKE_BINARY_DIR}/generated/agent/patch_area.h"
    @ONLY)

# The module is loaded at run time, so its code is wherever the loader maps
# it, and that is far enough from the executable that a jump with a 32-bit
# displacement cannot reach it. The tests use the module because of that
# distance.
add_library(far_replacement MODULE tests/far_replacement.cpp)
set_target_properties(far_replacement PROPERTIES PREFIX "" OUTPUT_NAME "far_replacement")

add_library(cube_patch_wobble MODULE patches/wobble_patch.cpp)
target_include_directories(cube_patch_wobble PRIVATE include)
set_target_properties(cube_patch_wobble PROPERTIES PREFIX "" OUTPUT_NAME "cube_patch_wobble")

add_library(cube_patch_reverse MODULE patches/reverse_patch.cpp)
target_include_directories(cube_patch_reverse PRIVATE include)
set_target_properties(cube_patch_reverse PROPERTIES PREFIX "" OUTPUT_NAME "cube_patch_reverse")

if(BUILD_HOTPATCH_SELFTEST)
    add_executable(hotpatch_selftest
        tests/hotpatch_selftest.cpp
        tests/prologue_fixtures.cpp
        src/cube_step.cpp
        src/agent/entry_hotpatch.cpp
        src/agent/patch_site.cpp
        src/agent/got_site.cpp
        src/agent/prologue_relocation.cpp
        src/agent/elf_object.cpp
        src/agent/patch_manager.cpp
        src/agent/patch_registry.cpp
        src/agent/write_admission.cpp
        src/agent/quiescence_providers.cpp
        src/agent/stop_the_world.cpp
    )
    target_include_directories(hotpatch_selftest
        PRIVATE include src ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(hotpatch_selftest PRIVATE ${CMAKE_DL_LIBS})
    # Relocating a prologue needs the function's extent. --export-dynamic puts
    # this binary's functions in its dynamic symbol table, where the extent is
    # looked up first; without the option, the lookup falls back to the .symtab
    # of the executable file (src/agent/elf_object.h).
    target_link_options(hotpatch_selftest PRIVATE -Wl,--export-dynamic)
    target_compile_options(hotpatch_selftest PRIVATE
        -Wall -Wextra -Wpedantic
        $<$<CONFIG:Release>:-O3>
    )
    add_executable(thread_accounting_selftest
        tests/thread_accounting_selftest.cpp
        src/agent/stop_the_world.cpp
    )
    target_include_directories(thread_accounting_selftest PRIVATE include src)
    target_link_libraries(thread_accounting_selftest PRIVATE pthread)
    target_compile_options(thread_accounting_selftest PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME thread-accounting COMMAND thread_accounting_selftest)

    # The test runs in its own process because it installs a gateway. Gateways
    # are permanent, so it cannot share the one prepared entry with tests that
    # need the entry untouched.
    add_executable(writable_page_selftest
        tests/writable_page_selftest.cpp
        src/cube_step.cpp
        src/agent/entry_hotpatch.cpp
        src/agent/patch_site.cpp
        src/agent/patch_manager.cpp
        src/agent/prologue_relocation.cpp
        src/agent/elf_object.cpp
        src/agent/patch_registry.cpp
        src/agent/write_admission.cpp
        src/agent/quiescence_providers.cpp
        src/agent/stop_the_world.cpp
    )
    target_include_directories(writable_page_selftest
        PRIVATE include src ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(writable_page_selftest PRIVATE ${CMAKE_DL_LIBS})
    target_compile_options(writable_page_selftest PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME writable-page COMMAND writable_page_selftest)

    add_dependencies(hotpatch_selftest far_replacement)
    target_compile_definitions(hotpatch_selftest PRIVATE
        FAR_REPLACEMENT_MODULE="$<TARGET_FILE:far_replacement>")

    add_test(NAME raw-entry-hotpatch-wobble
             COMMAND hotpatch_selftest $<TARGET_FILE:cube_patch_wobble>)
    add_test(NAME raw-entry-hotpatch-reverse
             COMMAND hotpatch_selftest $<TARGET_FILE:cube_patch_reverse>)
endif()

find_package(Qt6 6.4 REQUIRED COMPONENTS
    Core Gui Widgets Network Concurrent OpenGL OpenGLWidgets)

qt_standard_project_setup()

qt_add_executable(qt_runtime_cube
    src/main.cpp
    src/main_window.h
    src/main_window.cpp
    src/cube_widget.h
    src/cube_widget.cpp
    src/cube_protocol.h
    src/cube_protocol.cpp
    src/cube_step.cpp
    src/cube_patches.h
    src/cube_patches.cpp
    src/agent/errno_text.h
    src/agent/page_span.h
    src/agent/entry_hotpatch.h
    src/agent/entry_hotpatch.cpp
    src/agent/patch_site.h
    src/agent/patch_site.cpp
    src/agent/got_site.h
    src/agent/got_site.cpp
    src/agent/prologue_relocation.h
    src/agent/prologue_relocation.cpp
    src/agent/elf_object.cpp
    src/agent/elf_object.h
    src/agent/function_json.h
    src/agent/gateway_record.h
    src/agent/quiescence.h
    src/agent/quiescence_providers.h
    src/agent/quiescence_providers.cpp
    src/agent/patch_manager.h
    src/agent/patch_manager.cpp
    src/agent/patch_registry.h
    src/agent/patch_registry.cpp
    src/agent/write_admission.h
    src/agent/write_admission.cpp
    src/agent/object_registry.h
    src/agent/object_registry.cpp
    src/agent/module_registry.h
    src/agent/module_interface.h
    src/agent/module_registry.cpp
    src/agent/module_interface.cpp
    src/agent/patch_service.h
    src/agent/patch_service.cpp
        src/agent/selection_publication.cpp
    src/agent/trap_gateway.cpp
    src/agent/got_registry.cpp
    src/agent/spin_drain.h
    src/agent/spin_drain.cpp
    src/agent/coverage_manifest.h
    src/agent/coverage_manifest.cpp
    src/agent/build_id.h
    src/agent/build_id.cpp
    src/agent/runtime_agent.h
    src/agent/runtime_agent.cpp
)

target_include_directories(qt_runtime_cube PRIVATE include src ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(qt_runtime_cube PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Network
    Qt6::Concurrent
    Qt6::OpenGL
    Qt6::OpenGLWidgets
    ${CMAKE_DL_LIBS}
)
target_compile_options(qt_runtime_cube PRIVATE
    -Wall -Wextra -Wpedantic
    $<$<CONFIG:Release>:-O3>
)
# Export the application's C++ symbols, so snippets built in this project can
# call them directly. The stable Host API remains the preferred route, because
# a direct call depends on the application's internal symbols and types.
if(UNIX AND NOT APPLE)
    target_link_options(qt_runtime_cube PRIVATE -Wl,--export-dynamic)
endif()

target_compile_definitions(qt_runtime_cube PRIVATE
    DEMO_BUILD_TYPE="$<CONFIG>"
)

# Each binary gets a record of the host interface used to compile it.
#
# tools/module_interface.py writes the record into the binary after the link,
# from the headers read by its translation units (listed again by the compiler
# with -M) and from the options that decide type layout. The record is written
# into the host, so a running host reads its own record from /proc/self/exe,
# and into each module, so the host compares the two records, reading the
# module's record from its file, before loading it
# (src/agent/module_interface.h).
#
# A module's record depends on its headers and options only, so building a
# module does not need the host: the two are built independently, and relinking
# the host leaves every module's record as it was.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    set_property(TARGET qt_runtime_cube APPEND PROPERTY LINK_DEPENDS
                 ${CMAKE_SOURCE_DIR}/tools/module_interface.py)
    add_custom_command(TARGET qt_runtime_cube POST_BUILD
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/module_interface.py target
                --build-dir ${CMAKE_BINARY_DIR} --target qt_runtime_cube
                --binary $<TARGET_FILE:qt_runtime_cube>
        COMMENT "Recording the interface the host was built from"
        VERBATIM)

    if(PATCH_READY)
        # The analysis runs after the link as part of the same build step, so a
        # host is never built without the manifest of its own build id.
        set_property(TARGET qt_runtime_cube APPEND PROPERTY LINK_DEPENDS
                     ${CMAKE_SOURCE_DIR}/tools/analyze_coverage.py)
        add_custom_command(TARGET qt_runtime_cube POST_BUILD
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/analyze_coverage.py
                    --binary $<TARGET_FILE:qt_runtime_cube>
                    --build-dir ${CMAKE_BINARY_DIR}
                    --all
                    --output-dir $<TARGET_FILE_DIR:qt_runtime_cube>/${RUNTIME_AGENT_COVERAGE_FOLDER}
                    --declare-domain cube_step_builtin declared
                    "the GUI thread only: the sole caller is\
 CubeWidget::advanceAnimation, connected to a QTimer owned by the widget, and the\
 agent's own request handler runs on that same thread"
                    "reentrancy that leaves this target on\
 the stack. A nested event loop only matters if a patch request can be admitted while a\
 frame of the target, or of something holding the patch region, is still active. This\
 target is arithmetic that returns before any modal path runs, so a dialog does not\
 reach it; a target that pumps events would need this restated"
                    --output $<TARGET_FILE_DIR:qt_runtime_cube>/${RUNTIME_AGENT_COVERAGE_FOLDER}/last-build-id
            COMMENT "Deciding, for every function, whether replacing it can be complete"
            VERBATIM)
    endif()
    set(RUNTIME_AGENT_CAN_RECORD TRUE)
else()
    message(STATUS
        "Python3 interpreter not found; binaries will be built without an interface record, "
        "and the agent loads a module only when asked to take it unchecked")
    # Without the post-link record, the build locations reported by hello are
    # compiled in.
    target_compile_definitions(qt_runtime_cube PRIVATE
        DEMO_SOURCE_DIR="${CMAKE_SOURCE_DIR}" DEMO_BUILD_DIR="${CMAKE_BINARY_DIR}")
    set(RUNTIME_AGENT_CAN_RECORD FALSE)
endif()

# A module loaded by the agent exports only the agent's entry point, and its
# other symbols bind to its own definitions. Without this, every inline
# function, every template instance and all data with vague linkage in C++
# (function-local statics of inline functions, static data members of class
# templates, inline variables) are dynamic symbols of the module. GCC marks
# that data STB_GNU_UNIQUE, and the dynamic linker gives every module that
# defines it the copy of the first module loaded, RTLD_LOCAL or not, so a newer
# generation of a module would go on using an older generation's statics; the
# module's other dynamic symbols resolve to the host's copy first whenever the
# host exports the same one. Hidden visibility makes the module's own code and
# data local, and the version script also makes local the symbols declared
# with default visibility by system and Qt headers. References to the host and
# to Qt stay ordinary imports. tests/test_module_statics.py checks both
# properties.
set(AGENT_MODULE_MAP "${CMAKE_SOURCE_DIR}/include/agent/agent_module.map")
function(limit_module_exports target)
    if(UNIX AND NOT APPLE)
        target_compile_options(${target} PRIVATE -fvisibility=hidden -fvisibility-inlines-hidden)
        target_link_options(${target} PRIVATE "-Wl,--version-script=${AGENT_MODULE_MAP}")
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${AGENT_MODULE_MAP}")
    endif()
endfunction()

# The build oracle (tools/compile_snippet.py, agentctl compile) needs these
# facts to build a module target outside the build: the target's output, its
# sources, its link libraries and the host binary. A configure step run by the
# oracle must leave the host binary unchanged. compile_commands.json records
# only compile options, so the build writes the rest here, one file per module
# target.
function(write_module_link_record target)
    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/module-links/${target}.json" CONTENT
"{\"target\": \"${target}\", \"output\": \"$<TARGET_FILE:${target}>\",
 \"sourceDir\": \"$<TARGET_PROPERTY:${target},SOURCE_DIR>\",
 \"sources\": [\"$<JOIN:$<TARGET_PROPERTY:${target},SOURCES>,\", \">\"],
 \"linkLibraries\": [\"$<JOIN:$<TARGET_PROPERTY:${target},LINK_LIBRARIES>,\", \">\"],
 \"hostBinary\": \"$<TARGET_FILE:qt_runtime_cube>\"}
")
endfunction()

# Records a module's interface; the host admits the module by this record
# (see above).
function(record_module_interface target)
    if(RUNTIME_AGENT_CAN_RECORD)
        # The module is relinked when the tool changes, so every record is made
        # by the same version of the tool.
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS
                     ${CMAKE_SOURCE_DIR}/tools/module_interface.py)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/module_interface.py target
                    --build-dir ${CMAKE_BINARY_DIR} --target ${target}
                    --binary $<TARGET_FILE:${target}>
            VERBATIM)
    endif()
endfunction()

# Set up a module loaded by the agent: limit its exports to the agent's entry
# points, record its interface, and write a link record for the build oracle.
# The oracle runs a module's autogen step alone (ninja_autogen_command in
# tools/compile_snippet.py), and moc reads only the module's own sources, so
# the step does not wait for the module's target dependencies
# (AUTOGEN_ORIGIN_DEPENDS). tests/test_compile_snippet.py checks the step of
# every module.
function(agent_module target)
    limit_module_exports(${target})
    write_module_link_record(${target})
    record_module_interface(${target})
    set_target_properties(${target} PROPERTIES AUTOGEN_ORIGIN_DEPENDS OFF)
endfunction()

# The step-function patches read CubeStepInput and CubeStepOutput, so they are
# admitted by their interface too. Their entry point is cube_step_patch_init,
# and limit_module_exports would hide it, so these modules get
# record_module_interface and not agent_module.
record_module_interface(cube_patch_wobble)
record_module_interface(cube_patch_reverse)

add_library(agent_snippet_inspect MODULE snippets/inspect_cube.cpp)
target_include_directories(agent_snippet_inspect PRIVATE include src)
target_link_libraries(agent_snippet_inspect PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_inspect PRIVATE -fno-access-control)
set_target_properties(agent_snippet_inspect PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_inspect")
agent_module(agent_snippet_inspect)

add_library(agent_snippet_observer MODULE snippets/install_observer.cpp)
target_include_directories(agent_snippet_observer PRIVATE include src)
target_link_libraries(agent_snippet_observer PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_observer PRIVATE -fno-access-control)
set_target_properties(agent_snippet_observer PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_observer")
agent_module(agent_snippet_observer)

add_library(agent_snippet_render_probe MODULE snippets/render_probe.cpp)
target_include_directories(agent_snippet_render_probe PRIVATE include src)
target_link_libraries(agent_snippet_render_probe PRIVATE
    Qt6::Core Qt6::Gui Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_render_probe PRIVATE -fno-access-control)
set_target_properties(agent_snippet_render_probe PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_render_probe")
agent_module(agent_snippet_render_probe)

# This module is the discrete-event controller's endpoint
# (include/agent/discrete_events.h): a program on the agent socket gets every
# verb available to a module, and receives the controller's jobs and outputs as
# events.
add_library(agent_snippet_des MODULE src/agent/modules/des_endpoint.cpp)
target_include_directories(agent_snippet_des PRIVATE include)
target_link_libraries(agent_snippet_des PRIVATE Qt6::Core)
set_target_properties(agent_snippet_des PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_des")
agent_module(agent_snippet_des)

# Puts a command layer in front of each command that writes the module
# registry (snippet.load, snippet.run, snippet.release and the application's
# writers), so those commands can be closed while the registry is published
# and opened again.
add_library(agent_snippet_registry_ingress MODULE src/agent/modules/registry_ingress.cpp)
target_include_directories(agent_snippet_registry_ingress PRIVATE include)
target_link_libraries(agent_snippet_registry_ingress PRIVATE Qt6::Core)
set_target_properties(agent_snippet_registry_ingress PROPERTIES PREFIX "")
agent_module(agent_snippet_registry_ingress)

# Captures a top-level window of the application to a file or as PNG bytes.
add_library(agent_snippet_window_capture MODULE src/agent/modules/window_capture.cpp)
target_include_directories(agent_snippet_window_capture PRIVATE include)
target_link_libraries(agent_snippet_window_capture PRIVATE Qt6::Widgets Qt6::OpenGLWidgets)
set_target_properties(agent_snippet_window_capture PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_window_capture")
agent_module(agent_snippet_window_capture)

# Scene modifications. Each one draws from CubeWidget::frameRendered,
# directly or through the scene compositor (include/demo/scene.h), and accepts
# {"restore": true} to remove itself. They read private CubeWidget state for
# the frame's angle, scale, tint, elapsed time and projection, hence
# -fno-access-control.
add_library(agent_snippet_orbit_sphere MODULE snippets/orbit_sphere.cpp)
target_include_directories(agent_snippet_orbit_sphere PRIVATE include src)
target_link_libraries(agent_snippet_orbit_sphere PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_orbit_sphere PRIVATE -fno-access-control)
set_target_properties(agent_snippet_orbit_sphere PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_orbit_sphere")
agent_module(agent_snippet_orbit_sphere)

add_library(agent_snippet_catmull_clark MODULE snippets/catmull_clark_cube.cpp)
target_include_directories(agent_snippet_catmull_clark PRIVATE include src)
target_link_libraries(agent_snippet_catmull_clark PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_catmull_clark PRIVATE -fno-access-control)
set_target_properties(agent_snippet_catmull_clark PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_catmull_clark")
agent_module(agent_snippet_catmull_clark)

add_library(agent_snippet_mobius_ring MODULE snippets/mobius_ring.cpp)
target_include_directories(agent_snippet_mobius_ring PRIVATE include src)
target_link_libraries(agent_snippet_mobius_ring PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_mobius_ring PRIVATE -fno-access-control)
set_target_properties(agent_snippet_mobius_ring PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_mobius_ring")
agent_module(agent_snippet_mobius_ring)

add_library(agent_snippet_pillow_cube MODULE snippets/pillow_cube.cpp)
target_include_directories(agent_snippet_pillow_cube PRIVATE include src)
target_link_libraries(agent_snippet_pillow_cube PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_pillow_cube PRIVATE -fno-access-control)
set_target_properties(agent_snippet_pillow_cube PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_pillow_cube")
agent_module(agent_snippet_pillow_cube)

# This module reads the system's output mix through PulseAudio, so it is built
# only where that library is present. Every other target here works without an
# audio stack, and a missing PulseAudio should cost this one target and not the
# configure step.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(PULSE_SIMPLE QUIET libpulse-simple)
endif()
if(PULSE_SIMPLE_FOUND)
    add_library(agent_snippet_audio_pulse MODULE snippets/audio_pulse.cpp snippets/audio_draw.cpp)
    target_include_directories(agent_snippet_audio_pulse PRIVATE
        include src ${PULSE_SIMPLE_INCLUDE_DIRS})
    target_link_libraries(agent_snippet_audio_pulse PRIVATE
        Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets
        ${PULSE_SIMPLE_LIBRARIES})
    target_compile_options(agent_snippet_audio_pulse PRIVATE -fno-access-control)
    set_target_properties(agent_snippet_audio_pulse PROPERTIES
        PREFIX "" OUTPUT_NAME "agent_snippet_audio_pulse")
    agent_module(agent_snippet_audio_pulse)
else()
    message(STATUS "libpulse-simple not found; skipping agent_snippet_audio_pulse")
endif()

# Reports the values handed to it by the host, so a test can check the
# protocol's actual answers.
add_library(agent_snippet_protocol_probe MODULE snippets/protocol_probe.cpp)
target_include_directories(agent_snippet_protocol_probe PRIVATE include src)
target_link_libraries(agent_snippet_protocol_probe PRIVATE Qt6::Core)
set_target_properties(agent_snippet_protocol_probe PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_protocol_probe")
agent_module(agent_snippet_protocol_probe)

# Binds a replacement through the host ABI and needs only the host and the
# step function's ABI, so the mixed-stack behaviour can be tested on a machine
# without an audio stack.
add_library(agent_snippet_bind_probe MODULE snippets/bind_probe.cpp)
target_include_directories(agent_snippet_bind_probe PRIVATE include src)
target_link_libraries(agent_snippet_bind_probe PRIVATE Qt6::Core)
set_target_properties(agent_snippet_bind_probe PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_bind_probe")
agent_module(agent_snippet_bind_probe)

add_library(agent_snippet_about_signature MODULE snippets/about_signature.cpp)
target_include_directories(agent_snippet_about_signature PRIVATE include src)
target_link_libraries(agent_snippet_about_signature PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_about_signature PRIVATE -fno-access-control)
set_target_properties(agent_snippet_about_signature PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_about_signature")
agent_module(agent_snippet_about_signature)

# This module draws captions over the cube: soliloquies, intermissions and an
# epilogue with a curtain. It uses widgets only, and it reads the cube's
# private frame count and clock for the numbers on screen, hence
# -fno-access-control.
add_library(agent_snippet_soliloquy_intermission MODULE snippets/soliloquy_intermission.cpp)
target_include_directories(agent_snippet_soliloquy_intermission PRIVATE include src)
target_link_libraries(agent_snippet_soliloquy_intermission PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_soliloquy_intermission PRIVATE -fno-access-control)
set_target_properties(agent_snippet_soliloquy_intermission PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_soliloquy_intermission")
agent_module(agent_snippet_soliloquy_intermission)

# Tests the shared text-fitting rule (include/demo/text_fit.h) on its own.
add_executable(text_fit_selftest tests/text_fit_selftest.cpp)
target_include_directories(text_fit_selftest PRIVATE include)
target_link_libraries(text_fit_selftest PRIVATE Qt6::Gui)
target_compile_options(text_fit_selftest PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME text-fit COMMAND text_fit_selftest)
set_tests_properties(text-fit PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# Tests the scene's changes over time (scene::Fade and scene::motion in
# include/demo/scene.h) on their own. The header reads the cube widget's
# private members, as the scene's modules do, so the test compiles as they do
# (-fno-access-control).
add_executable(scene_change_selftest tests/scene_change_selftest.cpp)
target_include_directories(scene_change_selftest PRIVATE include src)
target_link_libraries(scene_change_selftest PRIVATE Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(scene_change_selftest PRIVATE -Wall -fno-access-control)
add_test(NAME scene-change COMMAND scene_change_selftest)

add_library(agent_snippet_jack_in_the_box MODULE snippets/jack_in_the_box.cpp)
target_include_directories(agent_snippet_jack_in_the_box PRIVATE include src)
target_link_libraries(agent_snippet_jack_in_the_box PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_jack_in_the_box PRIVATE -fno-access-control)
set_target_properties(agent_snippet_jack_in_the_box PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_jack_in_the_box")
agent_module(agent_snippet_jack_in_the_box)

# This module shows the cube as a planet with a mob of kangaroos on it. It
# displaces the widget's mesh, draws from frameRendered, and binds the step
# function so the mob's pushes turn the planet. The physics headers beside it
# need only the standard library, so the self-test below can check them
# without Qt.
add_library(agent_snippet_kangaroo_planet MODULE snippets/kangaroo_planet.cpp)
target_include_directories(agent_snippet_kangaroo_planet PRIVATE include src)
target_link_libraries(agent_snippet_kangaroo_planet PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_kangaroo_planet PRIVATE -fno-access-control)
set_target_properties(agent_snippet_kangaroo_planet PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_kangaroo_planet")
agent_module(agent_snippet_kangaroo_planet)

# This module shows the cube as a tesseract turning through the fourth
# dimension, drawn in perspective, stereographically or sliced. It displaces the
# widget's mesh as the planet does, and its maths is in a header checked by the
# self-test below without Qt.
add_library(agent_snippet_tesseract MODULE snippets/tesseract.cpp)
target_include_directories(agent_snippet_tesseract PRIVATE include src)
target_link_libraries(agent_snippet_tesseract PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_tesseract PRIVATE -fno-access-control)
set_target_properties(agent_snippet_tesseract PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_tesseract")
agent_module(agent_snippet_tesseract)

if(BUILD_TESTING)
    # A module whose run only completes with an empty answer, for
    # module_teardown_selftest. This build of it does not have an interface
    # record, so the test loads it unchecked.
    add_library(teardown_module MODULE tests/teardown_module.cpp)
    target_include_directories(teardown_module PRIVATE include)
    set_target_properties(teardown_module PROPERTIES PREFIX "" OUTPUT_NAME "teardown_module")
    # The same trivial module with an interface record, for the check that a
    # process without a record of its own refuses a recorded module unless the
    # load takes it unchecked.
    add_library(recorded_module MODULE tests/teardown_module.cpp)
    target_include_directories(recorded_module PRIVATE include src)
    set_target_properties(recorded_module PROPERTIES PREFIX "" OUTPUT_NAME "recorded_module")
    agent_module(recorded_module)

    # Links the adapter and both registries, so the test destroys a real
    # adapter and not a substitute for one. The widget is never constructed,
    # because the checks do not involve it.
    qt_add_executable(module_teardown_selftest
        tests/module_teardown_selftest.cpp
        src/cube_step.cpp
        src/cube_widget.h
        src/cube_widget.cpp
        src/agent/entry_hotpatch.cpp
        src/agent/patch_site.cpp
        src/agent/got_site.cpp
        src/agent/patch_manager.cpp
        src/agent/prologue_relocation.cpp
        src/agent/elf_object.cpp
        src/agent/patch_registry.cpp
        src/agent/write_admission.cpp
        src/agent/quiescence_providers.cpp
        src/agent/stop_the_world.cpp
        src/agent/module_registry.cpp
        src/agent/module_interface.cpp
        src/agent/patch_service.cpp
        src/agent/selection_publication.cpp
        src/agent/trap_gateway.cpp
        src/agent/got_registry.cpp
        src/agent/spin_drain.cpp
        src/cube_patches.cpp
        src/agent/coverage_manifest.cpp
        src/agent/build_id.cpp
    )
    target_include_directories(module_teardown_selftest
        PRIVATE include src ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(module_teardown_selftest PRIVATE
        Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets ${CMAKE_DL_LIBS})
    target_compile_definitions(module_teardown_selftest PRIVATE
        DEMO_BUILD_DIR="${CMAKE_BINARY_DIR}" DEMO_BUILD_TYPE="${CMAKE_BUILD_TYPE}")
    # The test binds a replacement at cube_step_builtin, defined in this
    # executable (src/cube_step.cpp). --export-dynamic puts the executable's
    # functions in its dynamic symbol table, as the application's link does.
    target_link_options(module_teardown_selftest PRIVATE -Wl,--export-dynamic)
    add_dependencies(module_teardown_selftest recorded_module)
    target_compile_definitions(module_teardown_selftest PRIVATE
        RECORDED_MODULE_PATH="$<TARGET_FILE:recorded_module>")
    add_test(NAME module-teardown
             COMMAND module_teardown_selftest $<TARGET_FILE:teardown_module>)

    # Tests destroying an agent while module code runs. The test runs in its
    # own process, because other tests assume a process whose agent has not been
    # destroyed.
    add_library(lifetime_module MODULE tests/lifetime_module.cpp)
    target_include_directories(lifetime_module PRIVATE include src)
    set_target_properties(lifetime_module PROPERTIES PREFIX "" OUTPUT_NAME "lifetime_module")

    qt_add_executable(agent_lifetime_selftest
        tests/agent_lifetime_selftest.cpp
        src/agent/runtime_agent.h
        src/agent/runtime_agent.cpp
        src/agent/module_registry.h
        src/agent/module_registry.cpp
        src/agent/module_interface.cpp
        src/agent/elf_object.cpp
        src/agent/object_registry.h
        src/agent/object_registry.cpp
        src/agent/coverage_manifest.h
        src/agent/coverage_manifest.cpp
        src/agent/build_id.cpp
        src/agent/patch_service.cpp
        src/agent/selection_publication.cpp
        src/agent/trap_gateway.cpp
        src/agent/got_registry.cpp
        src/agent/got_site.cpp
        src/agent/spin_drain.cpp
        src/agent/patch_manager.cpp
        src/agent/patch_registry.cpp
        src/agent/prologue_relocation.cpp
        src/agent/patch_site.cpp
        src/agent/entry_hotpatch.cpp
        src/agent/write_admission.cpp
        src/agent/quiescence_providers.cpp
    )
    target_include_directories(agent_lifetime_selftest
        PRIVATE include src ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(agent_lifetime_selftest
        PRIVATE Qt6::Core Qt6::Network Qt6::Gui Qt6::Widgets ${CMAKE_DL_LIBS})
    target_compile_options(agent_lifetime_selftest PRIVATE -Wall -Wextra -Wpedantic)
    add_dependencies(agent_lifetime_selftest lifetime_module agent_snippet_registry_ingress)
    add_test(NAME agent-lifetime
             COMMAND agent_lifetime_selftest $<TARGET_FILE:lifetime_module>)
    add_test(NAME agent-registry-drain
             COMMAND agent_lifetime_selftest $<TARGET_FILE:lifetime_module> --migration
                     $<TARGET_FILE:agent_snippet_registry_ingress>)

    # Compile the real historical registry declarations and implementations
    # beside today's, rather than maintaining copies in the fixtures.
    find_package(Git QUIET)
    if(GIT_FOUND)
        function(qtra_registry_history directory revision result)
            foreach(file IN LISTS ARGN)
                execute_process(COMMAND "${GIT_EXECUTABLE}" show "${revision}:src/agent/${file}"
                    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                    OUTPUT_VARIABLE historical_source RESULT_VARIABLE show_result ERROR_QUIET)
                if(NOT show_result EQUAL 0)
                    set(${result} "${show_result}" PARENT_SCOPE)
                    return()
                endif()
                file(GENERATE OUTPUT "${directory}/agent/${file}" CONTENT "${historical_source}")
            endforeach()
            set(${result} 0 PARENT_SCOPE)
        endfunction()

        set(registry_history "${CMAKE_CURRENT_BINARY_DIR}/registry-migration/history")
        # The host and the deliveries use the same record declarations. This
        # fixture uses the implementation from the delivery's source revision,
        # registry_pin.
        set(registry_pin f0369bc)
        qtra_registry_history("${registry_history}" "${registry_pin}" registry_history_result
            module_registry.h module_registry.cpp)
        if(registry_history_result EQUAL 0)
            add_library(registry_migration_history OBJECT "${registry_history}/agent/module_registry.cpp")
            set_target_properties(registry_migration_history PROPERTIES AUTOMOC OFF AUTOUIC OFF)
            target_include_directories(registry_migration_history PRIVATE "${registry_history}" include src)
            target_compile_definitions(registry_migration_history PRIVATE
                ModuleRegistry=HistoricalModuleRegistry ModuleAcceptance=HistoricalModuleAcceptance)
            target_link_libraries(registry_migration_history PRIVATE Qt6::Core)
            add_executable(registry_migration_selftest
                tests/registry_migration_selftest.cpp
                src/agent/module_registry.cpp src/agent/module_interface.cpp src/agent/elf_object.cpp
                $<TARGET_OBJECTS:registry_migration_history>)
            set_target_properties(registry_migration_selftest PROPERTIES AUTOMOC OFF AUTOUIC OFF)
            target_include_directories(registry_migration_selftest PRIVATE include src "${CMAKE_CURRENT_BINARY_DIR}")
            target_link_libraries(registry_migration_selftest PRIVATE Qt6::Core Qt6::Network ${CMAKE_DL_LIBS})
            target_compile_options(registry_migration_selftest PRIVATE -Wall -Wextra -Wpedantic)
            record_module_interface(registry_migration_selftest)
            add_dependencies(registry_migration_selftest lifetime_module cube_patch_wobble)
            add_test(NAME registry-migration COMMAND registry_migration_selftest $<TARGET_FILE:lifetime_module>
                     $<TARGET_FILE:cube_patch_wobble>)
        else()
            message(STATUS "registry-migration requires the ${registry_pin} source history")
        endif()

        # The original host allocated the GOT registry. The fixture compiles the
        # code of that host revision (got_pin) separately from the delivery that
        # later called it.
        set(got_history "${CMAKE_CURRENT_BINARY_DIR}/got-migration/history")
        set(got_pin 898ef1c)
        qtra_registry_history("${got_history}" "${got_pin}" got_history_result
            got_registry.h got_registry.cpp)
        if(got_history_result EQUAL 0)
            add_library(got_migration_history OBJECT "${got_history}/agent/got_registry.cpp")
            set_target_properties(got_migration_history PROPERTIES AUTOMOC OFF AUTOUIC OFF)
            target_include_directories(got_migration_history PRIVATE "${got_history}" src)
            target_compile_definitions(got_migration_history PRIVATE GotRegistry=HistoricalGotRegistry
                GotBinding=HistoricalGotBinding GotSlotStatus=HistoricalGotSlotStatus
                LandingPadRule=HistoricalLandingPadRule)
            add_executable(got_migration_selftest
                tests/got_migration_selftest.cpp src/agent/got_registry.cpp
                src/agent/got_site.cpp src/agent/elf_object.cpp $<TARGET_OBJECTS:got_migration_history>)
            set_target_properties(got_migration_selftest PROPERTIES AUTOMOC OFF AUTOUIC OFF)
            target_include_directories(got_migration_selftest PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}")
            target_link_libraries(got_migration_selftest PRIVATE ${CMAKE_DL_LIBS})
            target_compile_options(got_migration_selftest PRIVATE -Wall -Wextra -Wpedantic)
            add_test(NAME got-migration COMMAND got_migration_selftest)
        else()
            message(STATUS "got-migration requires the ${got_pin} source history")
        endif()
    endif()

    # A caller whose calls go straight through a slot without a stub in between,
    # so the relocations that fill its slots are in the object's ordinary data
    # relocations and not in the table kept for stubs. A reader of only one of
    # those tables misses this object's calls, and the test checks that the
    # calls are found.
    add_library(no_plt_caller SHARED tests/no_plt_caller.cpp)
    target_include_directories(no_plt_caller PRIVATE tests)
    target_compile_options(no_plt_caller PRIVATE -fno-plt -Wall -Wextra -Wpedantic)

    # A second copy, named so that both file names end in the same characters.
    # A query for a caller by suffix then matches two loaded objects, and
    # taking the first match would be an arbitrary choice.
    add_library(second_no_plt_caller SHARED tests/no_plt_caller.cpp)
    target_include_directories(second_no_plt_caller PRIVATE tests)
    target_compile_options(second_no_plt_caller PRIVATE -fno-plt -Wall -Wextra -Wpedantic)
    set_target_properties(second_no_plt_caller PROPERTIES
        OUTPUT_NAME "second_no_plt_caller")

    # A library whose relative relocations are packed (DT_RELR), for the words
    # in it that hold a function's address.
    add_library(relr_words SHARED tests/relr_words.cpp)
    target_link_options(relr_words PRIVATE -Wl,-z,pack-relative-relocs)

    # The test links Qt so that the redirect can be pointed at calls made by
    # Qt's own code; the backends for unprepared functions exist for this case.
    # It does not open a display or a window.
    add_executable(got_reach_selftest
        tests/got_reach_selftest.cpp
        src/agent/got_site.cpp
        src/agent/got_registry.cpp
        src/agent/elf_object.cpp
    )
    target_include_directories(got_reach_selftest PRIVATE include src tests)
    target_link_libraries(got_reach_selftest PRIVATE
        Qt6::Core no_plt_caller second_no_plt_caller relr_words)
    # Built with -fcf-protection=branch, so its own functions start with
    # ENDBR64, the landing marker for indirect branches: a slot's destination is
    # always reached by an indirect branch. The test needs replacements that
    # satisfy the default rule and one replacement that deliberately does not,
    # and the nocf_check attribute makes that one.
    target_compile_options(got_reach_selftest PRIVATE
        -Wall -Wextra -Wpedantic -fcf-protection=branch)
    # The option is also given at link time, so it survives LTO. With link-time
    # code generation, the options given to the link decide what is emitted, and
    # the non-CET presets ask for -fcf-protection=none there. That would strip
    # the target's markers, and every replacement it offers would be refused.
    target_link_options(got_reach_selftest PRIVATE -fcf-protection=branch)
    # A caller whose slot for malloc is still unresolved. It is one half of a
    # mixture of resolved and unresolved slots, and a redirect must refuse that
    # mixture. The other *caller.so objects are the bound half, because the
    # loader fills their slots before anything runs. The mixture spans objects
    # because one symbol in one object gets one slot. The library is linked
    # lazily because toolchains with security hardening on by default link with
    # -z now and bind every slot at load time. That would resolve this slot and
    # remove the condition under test.
    add_library(mixed_slot_caller SHARED tests/mixed_slot_caller.cpp)
    target_compile_options(mixed_slot_caller PRIVATE -fplt)
    target_link_options(mixed_slot_caller PRIVATE -Wl,-z,lazy)
    target_link_libraries(got_reach_selftest PRIVATE mixed_slot_caller)
    # --no-as-needed keeps both no-stub objects loaded, although the test calls
    # into only one of them. The linker drops a library that is not referenced,
    # and the second library exists only to be a second match for a suffix, a
    # reason invisible to the linker.
    target_link_options(got_reach_selftest PRIVATE -Wl,--no-as-needed)
    add_test(NAME got-reach COMMAND got_reach_selftest)

    # Tests the kangaroo planet's physics against independent computations of
    # the same quantities, and runs the mob for simulated minutes at fixed
    # seeds.
    add_executable(kangaroo_physics_selftest tests/kangaroo_physics_selftest.cpp)
    target_include_directories(kangaroo_physics_selftest PRIVATE snippets)
    target_compile_options(kangaroo_physics_selftest PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME kangaroo-physics COMMAND kangaroo_physics_selftest)

    # Tests the tesseract's rotations, projections and slices, and checks that
    # every slice is a closed convex solid with one face for each cell it cuts.
    add_executable(tesseract_selftest tests/tesseract_selftest.cpp)
    target_include_directories(tesseract_selftest PRIVATE snippets)
    target_compile_options(tesseract_selftest PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME tesseract-maths COMMAND tesseract_selftest)

    # Tests the discrete-event controller without a display: the or/and
    # algebra, rule firing against the marking equation, conflicts, circular
    # waits, problems, guards and module lifetime. It compares the verbs with
    # the table in docs/discrete-events.md when that file is in the checkout.
    add_executable(discrete_events_selftest tests/discrete_events_selftest.cpp)
    target_include_directories(discrete_events_selftest PRIVATE include)
    target_link_libraries(discrete_events_selftest PRIVATE Qt6::Core)
    target_compile_options(discrete_events_selftest PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_definitions(discrete_events_selftest PRIVATE QTRA_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME discrete-events COMMAND discrete_events_selftest)
    add_executable(presented_input_selftest tests/presented_input_selftest.cpp)
    target_include_directories(presented_input_selftest PRIVATE include)
    add_test(NAME presented-input COMMAND presented_input_selftest)

    # Tests that the index of shared objects (include/agent/shared_object.h)
    # stays correct whatever a teardown disconnects.
    add_executable(shared_object_selftest tests/shared_object_selftest.cpp)
    target_include_directories(shared_object_selftest PRIVATE include)
    target_link_libraries(shared_object_selftest PRIVATE Qt6::Core ${CMAKE_DL_LIBS})
    target_compile_options(shared_object_selftest PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME shared-object-index COMMAND shared_object_selftest)

    # Tests binding replacements for functions being called by other threads,
    # through the service reached by a module's patch_bind. The test exports
    # its symbols, so the relocation backend finds each function's extent in
    # the dynamic symbol table; the backend reads that table before the
    # executable's .symtab (src/agent/elf_object.h).
    add_executable(patch_service_selftest
        tests/patch_service_selftest.cpp
        tests/patch_service_selftest_twin.cpp
        src/agent/patch_service.cpp
        src/agent/selection_publication.cpp
        src/agent/trap_gateway.cpp
        src/agent/got_registry.cpp
        src/agent/got_site.cpp
        src/agent/spin_drain.cpp
        src/agent/patch_manager.cpp
        src/agent/patch_registry.cpp
        src/agent/prologue_relocation.cpp
        src/agent/elf_object.cpp
        src/agent/patch_site.cpp
        src/agent/entry_hotpatch.cpp
        src/agent/write_admission.cpp
        src/agent/quiescence_providers.cpp
        src/agent/coverage_manifest.cpp
        src/agent/build_id.cpp
    )
    target_include_directories(patch_service_selftest
        PRIVATE include src ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(patch_service_selftest PRIVATE Qt6::Core ${CMAKE_DL_LIBS} pthread)
    target_link_options(patch_service_selftest PRIVATE -Wl,--export-dynamic)
    target_compile_options(patch_service_selftest PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_definitions(patch_service_selftest PRIVATE QTRA_PATCH_SERVICE_SELFTEST)
    add_test(NAME patch-service COMMAND patch_service_selftest)

    # A module for tests/test_patch_any_function.py. It puts a printf and a
    # counter into host functions outside the cube's code, and counts the calls
    # of any function, local ones included. It resolves the functions with
    # elf_object.cpp.
    add_library(test_patch_tracer MODULE tests/patch_tracer_module.cpp src/agent/elf_object.cpp)
    target_include_directories(test_patch_tracer PRIVATE include src)
    target_link_libraries(test_patch_tracer PRIVATE Qt6::Core)
    set_target_properties(test_patch_tracer PROPERTIES PREFIX "" OUTPUT_NAME "test_patch_tracer")
    agent_module(test_patch_tracer)

    # A module of two translation units with local functions of the same name
    # in both, for binding functions listed only in a .symtab.
    add_library(test_local_target MODULE tests/local_target_module.cpp tests/local_target_twin.cpp)
    target_include_directories(test_local_target PRIVATE include)
    target_link_libraries(test_local_target PRIVATE Qt6::Core)
    set_target_properties(test_local_target PROPERTIES PREFIX "" OUTPUT_NAME "test_local_target")
    agent_module(test_local_target)

    # Reads the answer of qtra::drawingWidget() and the GL state beside it, and
    # releases a context left current outside a drawing. It is used by
    # tests/test_drawing_widget.py and in an application's host; see the file.
    add_library(test_drawing_probe MODULE tests/drawing_probe_module.cpp)
    target_include_directories(test_drawing_probe PRIVATE include src)
    target_link_libraries(test_drawing_probe PRIVATE
        Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
    set_target_properties(test_drawing_probe PROPERTIES PREFIX "" OUTPUT_NAME "test_drawing_probe")
    agent_module(test_drawing_probe)

    # Writes the cube's original vertices back from the stash while a
    # whole-mesh replacement is installed, for the tests of the replacements'
    # claims (tests/test_patch_activation.py, MeshClaims).
    add_library(test_mesh_writer MODULE tests/mesh_writer_module.cpp)
    target_include_directories(test_mesh_writer PRIVATE include src snippets)
    target_link_libraries(test_mesh_writer PRIVATE
        Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
    target_compile_options(test_mesh_writer PRIVATE -fno-access-control)
    set_target_properties(test_mesh_writer PROPERTIES PREFIX "" OUTPUT_NAME "test_mesh_writer")
    agent_module(test_mesh_writer)

    # This module makes one module's reads of a vertex buffer fail and records
    # a stash entry under a replacement's key, for the tests of the
    # replacements' claims (tests/test_patch_activation.py, MeshClaims).
    add_library(test_mesh_fault MODULE tests/mesh_fault_module.cpp)
    target_include_directories(test_mesh_fault PRIVATE include)
    target_link_libraries(test_mesh_fault PRIVATE Qt6::Core)
    set_target_properties(test_mesh_fault PROPERTIES PREFIX "" OUTPUT_NAME "test_mesh_fault")
    agent_module(test_mesh_fault)

    # A scene provider that moves a widget inside the cube's paint, for the
    # scene's record of such changes (tests/test_scene_provider_changes.py).
    add_library(test_scene_provider_probe MODULE tests/scene_provider_probe.cpp)
    target_include_directories(test_scene_provider_probe PRIVATE include src)
    target_link_libraries(test_scene_provider_probe PRIVATE
        Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
    # The scene reads the cube's timer and projection (include/demo/scene.h).
    target_compile_options(test_scene_provider_probe PRIVATE -fno-access-control)
    set_target_properties(test_scene_provider_probe PROPERTIES PREFIX "" OUTPUT_NAME "test_scene_provider_probe")
    agent_module(test_scene_provider_probe)

    # A host whose functions were certainly inlined, for patching an inlined
    # function as a set (tests/test_inline_patch.py). Its fixture is compiled
    # like every host translation unit, and after the link it is recorded and
    # analysed the way the cube's host is, so it has an interface record, a
    # coverage manifest and an inline graph of its own.
    qt_add_executable(inline_fixture_host
        tests/inline_fixture_host.cpp
        tests/host_twin.cpp
        tests/inline_fixture.cpp
        tests/inline_fixture.h
        src/agent/runtime_agent.cpp
        src/agent/module_registry.cpp
        src/agent/module_interface.cpp
        src/agent/elf_object.cpp
        src/agent/object_registry.cpp
        src/agent/coverage_manifest.cpp
        src/agent/build_id.cpp
        src/agent/patch_service.cpp
        src/agent/selection_publication.cpp
        src/agent/trap_gateway.cpp
        src/agent/got_registry.cpp
        src/agent/got_site.cpp
        src/agent/spin_drain.cpp
        src/agent/patch_manager.cpp
        src/agent/patch_registry.cpp
        src/agent/prologue_relocation.cpp
        src/agent/patch_site.cpp
        src/agent/entry_hotpatch.cpp
        src/agent/write_admission.cpp
        src/agent/quiescence_providers.cpp
    )
    target_include_directories(inline_fixture_host
        PRIVATE include src ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(inline_fixture_host
        PRIVATE Qt6::Core Qt6::Network Qt6::Gui Qt6::Widgets ${CMAKE_DL_LIBS})
    target_compile_options(inline_fixture_host PRIVATE -Wall -Wextra -Wpedantic
        $<$<CONFIG:Release>:-O3>)
    target_link_options(inline_fixture_host PRIVATE -Wl,--export-dynamic)
    record_module_interface(inline_fixture_host)
    if(PATCH_READY AND RUNTIME_AGENT_CAN_RECORD)
        set_property(TARGET inline_fixture_host APPEND PROPERTY LINK_DEPENDS
                     ${CMAKE_SOURCE_DIR}/tools/analyze_coverage.py)
        add_custom_command(TARGET inline_fixture_host POST_BUILD
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/analyze_coverage.py
                    --binary $<TARGET_FILE:inline_fixture_host>
                    --build-dir ${CMAKE_BINARY_DIR}
                    --all
                    --output-dir $<TARGET_FILE_DIR:inline_fixture_host>/${RUNTIME_AGENT_COVERAGE_FOLDER}
            COMMENT "Recording what the compiler inlined in the inline fixture host"
            VERBATIM)
    endif()

    # Calls a host function that holds an inlined copy, for the same test.
    add_library(test_inline_patch_caller MODULE tests/inline_patch_caller_module.cpp)
    target_include_directories(test_inline_patch_caller PRIVATE include src)
    target_link_libraries(test_inline_patch_caller PRIVATE Qt6::Core)
    set_target_properties(test_inline_patch_caller PROPERTIES
        PREFIX "" OUTPUT_NAME "test_inline_patch_caller")
    agent_module(test_inline_patch_caller)

    # The admission rule reads a manifest and decides from it, so its test needs
    # only Qt's JSON, and it runs without a window, a display or a build
    # artifact. The test writes its manifests into a temporary directory.
    add_executable(coverage_admission_selftest
        tests/coverage_admission_selftest.cpp
        src/agent/coverage_manifest.cpp
    )
    target_include_directories(coverage_admission_selftest PRIVATE include src)
    target_link_libraries(coverage_admission_selftest PRIVATE Qt6::Core)
    target_compile_options(coverage_admission_selftest PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME coverage-admission-order COMMAND coverage_admission_selftest)
endif()

if(BUILD_TESTING)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME python-tool-tests
                 COMMAND ${Python3_EXECUTABLE} -m unittest discover
                         -s ${CMAKE_SOURCE_DIR}/tests -p "test_*.py" -v)
        # The environment passes the build directory as well as the tools, so
        # the live socket test runs this configuration's own binary. Without it,
        # every configuration would run that test against whatever build/release
        # held. The timeout is set because 288 tests took 654 seconds with their
        # hosts running as background work (tools/private_display.py), close
        # enough to ctest's default limit of 1500 seconds that a loaded machine
        # would stop them.
        set_tests_properties(python-tool-tests PROPERTIES TIMEOUT 3600
            ENVIRONMENT "PYTHONPATH=${CMAKE_SOURCE_DIR}/tools;RUNTIME_AGENT_TEST_BUILD_DIR=${CMAKE_BINARY_DIR}")
    endif()
endif()

# The DJ booth is an application that runs inside the cube's host.
add_subdirectory(booth)
