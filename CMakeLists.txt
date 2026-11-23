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

# Keeping the evidence that says whether replacing a function is safe.
#
# Deciding that needs to know whether callers could see the body, whether the
# entry has one name, and whether the compiler made copies. All three are known
# at build time and unrecoverable from an optimized binary afterwards, so they
# are kept beside the artifacts and the compile database, where nothing has to
# rediscover them from memory later.
#
# Split DWARF keeps the debug information out of the running binary, which stays
# optimized. The clone dumps record inlining and specialization directly, in a
# form that needs no DWARF reader.
option(PATCH_READY "Keep the build evidence a coverage decision needs" OFF)
if(PATCH_READY)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
        # GCC 13.3 may hash a compiler pointer when a DW_OP_entry_value enters
        # a split unit's ID. Its build ID can then differ even in the same
        # directory. Keep variable tracking for debugging optimized code.
        add_compile_options(-g -gsplit-dwarf -fdump-ipa-clones)
    else()
        message(FATAL_ERROR "PATCH_READY currently requires GCC")
    endif()
endif()

# The manifests a coverage decision is read from, written after the link
# because each names the build id of the binary it describes: one file per
# build id in a folder beside the executable, so a rebuild leaves the manifest
# of a host that is still running in place. The folder's name is stated here
# once: the runtime reads it as a compile definition of coverage_manifest.cpp
# (coverageManifestPath), and the build writes each executable's manifests into
# that folder beside the executable ($<TARGET_FILE_DIR:...>), where the runtime
# looks. last-build-id in it records which build was analysed last, for the
# build to depend on.
set(RUNTIME_AGENT_COVERAGE_FOLDER "patch-coverage" CACHE STRING
    "Folder beside an executable that holds its coverage manifests")
set_property(SOURCE src/agent/coverage_manifest.cpp APPEND PROPERTY COMPILE_DEFINITIONS
             "RUNTIME_AGENT_COVERAGE_FOLDER=\"${RUNTIME_AGENT_COVERAGE_FOLDER}\"")

# Branch protection, stated in both directions.
#
# Distributions ship GCC configured with -fcf-protection=full already, so a
# build that says nothing about it emits landing pads and carries the IBT
# property note. A preset meant as the control for the CET one has to ask for
# none explicitly, or the two produce the same binary and comparing them proves
# nothing: measured here, both carried 2612 endbr64 instructions and the same
# note until this asked.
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

# Preparing a function for entry replacement.
#
# Three separate properties are needed and none of them belongs in the target's
# source, because the tooling has to work on applications that were not written
# for it.
#
#   -fpatchable-function-entry  reserves the NOP area the redirect is written
#                               into, without which the patcher has nowhere to
#                               go that does not require relocating real
#                               instructions.
#   -fno-lto                    keeps this an ordinary object, so callers in
#                               other translation units see only the
#                               declaration. That opacity is what stops a
#                               caller assuming this body leaves a register
#                               untouched, which a replacement is free to
#                               clobber. The LTO presets would otherwise
#                               dissolve the boundary this rests on.
#   -fno-ipa-icf                stops the body being folded together with an
#                               identical one, which would leave two names for
#                               one entry and make "what did I patch" ambiguous.
#
# This is weaker than GCC's noipa attribute, which is per function and covers
# IPA that does not exist yet. It holds here because cube_step.cpp has no
# callers of its own, so the object boundary is the whole story. A target whose
# callers share a translation unit needs a compiler plugin or a much broader
# build profile.
# Stated once. The flag reserves the area and the generated header tells the
# code that resolves the site how much to expect, so the two cannot drift.
# Not a cache entry. A cached value survives a change here, so an existing build
# directory would keep reserving the old amount while the code that resolves the
# site expects the new one, which is the drift stating it once was meant to
# prevent. It is a property of the encoding, not a knob: a gateway is 13 bytes
# and its continuation is 4.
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

# Loaded at run time, so its code sits where the loader puts it, which is far
# enough from the executable that a jump naming a thirty-two bit distance cannot
# reach it. That distance is the whole point of the file.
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
    # Relocating a prologue needs the function's extent, which comes from the
    # dynamic symbol table. Without exported symbols the loader cannot name
    # anything in this binary and every plan refuses for a reason that is about
    # the link and not about the function.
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

    # Its own process: it installs a gateway, and gateways are permanent, so it
    # cannot share the one prepared entry with tests that need it untouched.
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
# Make application-owned C++ symbols available to project-native snippets.
# The stable Host API remains the preferred route; this is the sharp-edged one.
if(UNIX AND NOT APPLE)
    target_link_options(qt_runtime_cube PRIVATE -Wl,--export-dynamic)
endif()

target_compile_definitions(qt_runtime_cube PRIVATE
    DEMO_BUILD_TYPE="$<CONFIG>"
)

# Recording the host interface each binary was compiled against.
#
# tools/module_interface.py writes it into the binary after it links, from the
# headers its translation units read (asked of the compiler again with -M) and
# the options that decide type layout: into the host, so a running host reads
# its own from /proc/self/exe, and into each module, so the host compares the
# two from the module's file before loading it (src/agent/module_interface.h).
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
        # After the link, as part of it, so a host is never built without the
        # manifest of its own build id.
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
    # Without the post-link record, hello's build locations are compiled in.
    target_compile_definitions(qt_runtime_cube PRIVATE
        DEMO_SOURCE_DIR="${CMAKE_SOURCE_DIR}" DEMO_BUILD_DIR="${CMAKE_BINARY_DIR}")
    set(RUNTIME_AGENT_CAN_RECORD FALSE)
endif()

# A module the agent loads exports the agent's entry point and nothing
# else, and binds everything else to its own definitions. Without this, every
# inline function, template instance and the data C++ gives vague linkage
# (function-local statics of inline functions, static data members of class
# templates, inline variables) is a dynamic symbol of the module. GCC marks
# that data STB_GNU_UNIQUE, and the dynamic linker gives every module that
# defines it the copy of the first module loaded, RTLD_LOCAL or not, so a newer
# generation of a module would go on using an older generation's statics; the
# module's other dynamic symbols resolve to the host's copy first whenever the
# host exports the same one. Hidden visibility makes the module's own code and
# data local; the version script also makes local what system and Qt headers
# declare with default visibility. References to the host and to Qt stay
# ordinary imports. tests/test_module_statics.py checks both properties.
set(AGENT_MODULE_MAP "${CMAKE_SOURCE_DIR}/include/agent/agent_module.map")
function(limit_module_exports target)
    if(UNIX AND NOT APPLE)
        target_compile_options(${target} PRIVATE -fvisibility=hidden -fvisibility-inlines-hidden)
        target_link_options(${target} PRIVATE "-Wl,--version-script=${AGENT_MODULE_MAP}")
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${AGENT_MODULE_MAP}")
    endif()
endfunction()

# What the build oracle (tools/compile_snippet.py, agentctl compile) needs to
# build a module target outside the build: the target's output, its sources,
# its link libraries and the host binary, which a configure the oracle runs
# must leave unchanged. compile_commands.json records compile options only, so
# the build writes the rest here, one file per module target.
function(write_module_link_record target)
    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/module-links/${target}.json" CONTENT
"{\"target\": \"${target}\", \"output\": \"$<TARGET_FILE:${target}>\",
 \"sourceDir\": \"$<TARGET_PROPERTY:${target},SOURCE_DIR>\",
 \"sources\": [\"$<JOIN:$<TARGET_PROPERTY:${target},SOURCES>,\", \">\"],
 \"linkLibraries\": [\"$<JOIN:$<TARGET_PROPERTY:${target},LINK_LIBRARIES>,\", \">\"],
 \"hostBinary\": \"$<TARGET_FILE:qt_runtime_cube>\"}
")
endfunction()

# The interface record a module is admitted by (see above).
function(record_module_interface target)
    if(RUNTIME_AGENT_CAN_RECORD)
        # Relinked when the tool changes, so every record is made the same way.
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS
                     ${CMAKE_SOURCE_DIR}/tools/module_interface.py)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/module_interface.py target
                    --build-dir ${CMAKE_BINARY_DIR} --target ${target}
                    --binary $<TARGET_FILE:${target}>
            VERBATIM)
    endif()
endfunction()

# A module the agent loads: its exports limited to the agent's entry points,
# its interface recorded, and a link record for the build oracle.
function(agent_module target)
    limit_module_exports(${target})
    write_module_link_record(${target})
    record_module_interface(${target})
endfunction()

# The step-function patches read CubeStepInput and CubeStepOutput, so they are
# admitted by their interface too. Their entry point is cube_step_patch_init,
# which limit_module_exports would hide.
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

# Scene modifications. Each one installs a persistent draw hook on
# CubeWidget::frameRendered and accepts {"restore": true} to take itself
# back off. They read private CubeWidget state for the frame's angle,
# scale, tint, elapsed time and projection, hence -fno-access-control.
# The discrete-event controller's endpoint (include/agent/discrete_events.h):
# a program on the agent socket gets every verb a module has, and hears its
# jobs and outputs as events.
add_library(agent_snippet_des MODULE src/agent/modules/des_endpoint.cpp)
target_include_directories(agent_snippet_des PRIVATE include)
target_link_libraries(agent_snippet_des PRIVATE Qt6::Core)
set_target_properties(agent_snippet_des PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_des")
agent_module(agent_snippet_des)

# Closes registry writer commands through the host's command layers.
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

# Reads the system output mix through PulseAudio, so it is built only where
# that library is present. Everything else here needs no audio stack, and a
# missing one should cost this one target and not the configure step.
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

# Binds through the host ABI and needs nothing beyond it, so the mixed-stack
# behaviour can be tested on a machine without an audio stack.
# Reports what the host handed it, so a test can hold the protocol's answers
# rather than read them.
add_library(agent_snippet_protocol_probe MODULE snippets/protocol_probe.cpp)
target_include_directories(agent_snippet_protocol_probe PRIVATE include src)
target_link_libraries(agent_snippet_protocol_probe PRIVATE Qt6::Core)
set_target_properties(agent_snippet_protocol_probe PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_protocol_probe")
agent_module(agent_snippet_protocol_probe)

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

# Captions over the cube: soliloquies, intermissions and an epilogue with a
# curtain. Widgets only; it reads the cube's private frame count and clock for
# the numbers it shows, hence -fno-access-control.
add_library(agent_snippet_soliloquy_intermission MODULE snippets/soliloquy_intermission.cpp)
target_include_directories(agent_snippet_soliloquy_intermission PRIVATE include src)
target_link_libraries(agent_snippet_soliloquy_intermission PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_soliloquy_intermission PRIVATE -fno-access-control)
set_target_properties(agent_snippet_soliloquy_intermission PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_soliloquy_intermission")
agent_module(agent_snippet_soliloquy_intermission)

# The shared text-fitting rule (include/demo/text_fit.h), on its own.
add_executable(text_fit_selftest tests/text_fit_selftest.cpp)
target_include_directories(text_fit_selftest PRIVATE include)
target_link_libraries(text_fit_selftest PRIVATE Qt6::Gui)
target_compile_options(text_fit_selftest PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME text-fit COMMAND text_fit_selftest)
set_tests_properties(text-fit PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# How things change over time on the scene (scene::Fade and scene::motion in
# include/demo/scene.h), on their own. The header reads the cube widget's
# private members, as the scene's modules do, so it compiles as they do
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

# The cube as a planet with a mob of kangaroos on it. It displaces the
# widget's mesh, draws from frameRendered, and binds the step function so the
# mob's pushes turn the planet. The physics headers beside it need only the
# standard library, which is what lets the self-test below check them.
add_library(agent_snippet_kangaroo_planet MODULE snippets/kangaroo_planet.cpp)
target_include_directories(agent_snippet_kangaroo_planet PRIVATE include src)
target_link_libraries(agent_snippet_kangaroo_planet PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_kangaroo_planet PRIVATE -fno-access-control)
set_target_properties(agent_snippet_kangaroo_planet PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_kangaroo_planet")
agent_module(agent_snippet_kangaroo_planet)

# The cube as a tesseract turning through the fourth dimension, shown in
# perspective, stereographically or sliced. It displaces the widget's mesh like
# the planet, and its maths is in a header the selftest below checks without
# Qt.
add_library(agent_snippet_tesseract MODULE snippets/tesseract.cpp)
target_include_directories(agent_snippet_tesseract PRIVATE include src)
target_link_libraries(agent_snippet_tesseract PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
target_compile_options(agent_snippet_tesseract PRIVATE -fno-access-control)
set_target_properties(agent_snippet_tesseract PROPERTIES
    PREFIX "" OUTPUT_NAME "agent_snippet_tesseract")
agent_module(agent_snippet_tesseract)

if(BUILD_TESTING)
    # The admission rule reads a manifest and answers a question about it, so it
    # needs Qt's JSON and nothing else: no window, no display, no build artifact.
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

    # Links the adapter and both registries, so destroying an adapter is a real
    # destruction and not a stand-in for one. The widget is never constructed:
    # nothing these ask about involves it.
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
    # The probe module calls cube_step_builtin, which lives here, so this has to
    # offer its own symbols the way the application does.
    target_link_options(module_teardown_selftest PRIVATE -Wl,--export-dynamic)
    add_dependencies(module_teardown_selftest recorded_module)
    target_compile_definitions(module_teardown_selftest PRIVATE
        RECORDED_MODULE_PATH="$<TARGET_FILE:recorded_module>")
    add_test(NAME module-teardown
             COMMAND module_teardown_selftest $<TARGET_FILE:teardown_module>)

    # Destroying an agent while module code runs, in its own process because a
    # process that has destroyed one is not what other tests assume.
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
        # Both host and deliveries use the same record declarations. Use the
        # implementation from the delivery source pin for this fixture.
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

        # The original host allocated the GOT registry. Compile that owner's
        # code separately from the delivery that later called it.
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

    # A caller whose calls go straight through a slot with no stub in between,
    # so the relocations that fill them are in the object's ordinary data
    # relocations and not in the table kept for stubs. Reading only one of those
    # tables makes this object's calls invisible, which is what the test checks.
    add_library(no_plt_caller SHARED tests/no_plt_caller.cpp)
    target_include_directories(no_plt_caller PRIVATE tests)
    target_compile_options(no_plt_caller PRIVATE -fno-plt -Wall -Wextra -Wpedantic)

    # A second one, named so that both end in the same characters. Asking for a
    # caller by suffix then matches two loaded objects, which is the case where
    # taking the first would be a choice nobody made.
    add_library(second_no_plt_caller SHARED tests/no_plt_caller.cpp)
    target_include_directories(second_no_plt_caller PRIVATE tests)
    target_compile_options(second_no_plt_caller PRIVATE -fno-plt -Wall -Wextra -Wpedantic)
    set_target_properties(second_no_plt_caller PROPERTIES
        OUTPUT_NAME "second_no_plt_caller")

    # Links Qt so the redirect can be pointed at Qt's own calls, which is the
    # case the unprepared backends exist for. No display and no window.
    # A library whose relative relocations are packed (DT_RELR), for the words
    # that hold a function's address there.
    add_library(relr_words SHARED tests/relr_words.cpp)
    target_link_options(relr_words PRIVATE -Wl,-z,pack-relative-relocs)

    add_executable(got_reach_selftest
        tests/got_reach_selftest.cpp
        src/agent/got_site.cpp
        src/agent/got_registry.cpp
        src/agent/elf_object.cpp
    )
    target_include_directories(got_reach_selftest PRIVATE include src tests)
    target_link_libraries(got_reach_selftest PRIVATE
        Qt6::Core no_plt_caller second_no_plt_caller relr_words)
    # Built so its own functions carry the marker an indirect branch may land
    # on, because a slot's destination is always reached by one. The test needs
    # replacements that satisfy the default rule and one that deliberately does
    # not, which is what the nocf_check attribute is for.
    target_compile_options(got_reach_selftest PRIVATE
        -Wall -Wextra -Wpedantic -fcf-protection=branch)
    # And at link time, so the choice survives LTO. With link-time code
    # generation the options given to the link decide what is emitted, and the
    # non-CET presets ask for none there, which would strip the markers this
    # target compiles itself to have and refuse every replacement it offers.
    target_link_options(got_reach_selftest PRIVATE -fcf-protection=branch)
    # A caller whose slot for malloc is still unresolved, which is one half of
    # the mix a redirect has to refuse. The bound half is the other caller.so
    # objects, whose slots the loader fills before anything runs, so the mix
    # lives across objects: one symbol in one object gets one slot. Linked lazy
    # because hardened toolchains bind at load time by default, which would
    # resolve this slot and delete the condition under test.
    add_library(mixed_slot_caller SHARED tests/mixed_slot_caller.cpp)
    target_compile_options(mixed_slot_caller PRIVATE -fplt)
    target_link_options(mixed_slot_caller PRIVATE -Wl,-z,lazy)
    target_link_libraries(got_reach_selftest PRIVATE mixed_slot_caller)
    # Both no-stub objects stay loaded even though the test calls into only one.
    # The linker drops a library nothing references, and the second one exists
    # to be a second match for a suffix, which is a reason the linker cannot
    # see.
    target_link_options(got_reach_selftest PRIVATE -Wl,--no-as-needed)
    add_test(NAME got-reach COMMAND got_reach_selftest)

    # The kangaroo planet's physics against independent computations of the
    # same quantities, and the mob run for simulated minutes at fixed seeds.
    add_executable(kangaroo_physics_selftest tests/kangaroo_physics_selftest.cpp)
    target_include_directories(kangaroo_physics_selftest PRIVATE snippets)
    target_compile_options(kangaroo_physics_selftest PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME kangaroo-physics COMMAND kangaroo_physics_selftest)

    # The tesseract's rotations, projections and slices: every slice checked
    # to be a closed convex solid with one face per cell it cuts.
    add_executable(tesseract_selftest tests/tesseract_selftest.cpp)
    target_include_directories(tesseract_selftest PRIVATE snippets)
    target_compile_options(tesseract_selftest PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME tesseract-maths COMMAND tesseract_selftest)

    # The discrete-event controller: the or/and algebra, rule firing against
    # the marking equation, conflicts, circular waits, problems, guards and
    # module lifetime, without a display. It compares the verbs with the table
    # in docs/discrete-events.md when that file is in the checkout.
    add_executable(discrete_events_selftest tests/discrete_events_selftest.cpp)
    target_include_directories(discrete_events_selftest PRIVATE include)
    target_link_libraries(discrete_events_selftest PRIVATE Qt6::Core)
    target_compile_options(discrete_events_selftest PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_definitions(discrete_events_selftest PRIVATE QTRA_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME discrete-events COMMAND discrete_events_selftest)
    add_executable(presented_input_selftest tests/presented_input_selftest.cpp)
    target_include_directories(presented_input_selftest PRIVATE include)
    add_test(NAME presented-input COMMAND presented_input_selftest)

    # The index of shared objects stays right whatever a teardown disconnects
    # (include/agent/shared_object.h).
    add_executable(shared_object_selftest tests/shared_object_selftest.cpp)
    target_include_directories(shared_object_selftest PRIVATE include)
    target_link_libraries(shared_object_selftest PRIVATE Qt6::Core ${CMAKE_DL_LIBS})
    target_compile_options(shared_object_selftest PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME shared-object-index COMMAND shared_object_selftest)

    # Binding replacements for functions other threads are calling, through the
    # service a module's patch_bind reaches. Exports its symbols, because the
    # relocation backend finds a function's extent in the dynamic symbol table.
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

    # A module that puts a printf and a counter into host functions the cube
    # does not own, and counts the calls of any function, local ones included,
    # which it resolves with elf_object.cpp, for tests/test_patch_any_function.py.
    add_library(test_patch_tracer MODULE tests/patch_tracer_module.cpp src/agent/elf_object.cpp)
    target_include_directories(test_patch_tracer PRIVATE include src)
    target_link_libraries(test_patch_tracer PRIVATE Qt6::Core)
    set_target_properties(test_patch_tracer PROPERTIES PREFIX "" OUTPUT_NAME "test_patch_tracer")
    agent_module(test_patch_tracer)

    # A module of two translation units whose functions have local binding,
    # one name in both, for binding functions known only to a .symtab.
    add_library(test_local_target MODULE tests/local_target_module.cpp tests/local_target_twin.cpp)
    target_include_directories(test_local_target PRIVATE include)
    target_link_libraries(test_local_target PRIVATE Qt6::Core)
    set_target_properties(test_local_target PROPERTIES PREFIX "" OUTPUT_NAME "test_local_target")
    agent_module(test_local_target)

    # Reads what qtra::drawingWidget() answers with the GL state beside it, and
    # releases a context left current outside a drawing, for
    # tests/test_drawing_widget.py and for an application's host: see the file.
    add_library(test_drawing_probe MODULE tests/drawing_probe_module.cpp)
    target_include_directories(test_drawing_probe PRIVATE include src)
    target_link_libraries(test_drawing_probe PRIVATE
        Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets)
    set_target_properties(test_drawing_probe PROPERTIES PREFIX "" OUTPUT_NAME "test_drawing_probe")
    agent_module(test_drawing_probe)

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
        # The build directory as well as the tools, so the live socket test
        # drives this configuration's own binary. Without it every
        # configuration would run that test against whatever build/release
        # happened to hold.
        # 288 tests took 654 seconds with their hosts below the live ones
        # (tools/private_display.py), close enough to ctest's default limit of
        # 1500 that a loaded machine would stop them, so the limit is stated.
        set_tests_properties(python-tool-tests PROPERTIES TIMEOUT 3600
            ENVIRONMENT "PYTHONPATH=${CMAKE_SOURCE_DIR}/tools;RUNTIME_AGENT_TEST_BUILD_DIR=${CMAKE_BINARY_DIR}")
    endif()
endif()

# The DJ booth, an application that runs inside the cube's host.
add_subdirectory(booth)
