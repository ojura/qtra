// The party dance at a second identity of the party's shared objects
// (include/agent/shared_object.h, QTRA_SHARED_IDENTITY_VARIANT, which the build
// target test_party_dance_layout_shift in booth/CMakeLists.txt defines), so that
// booth/tests/test_dance.py can run two builds of the registries in one host.
// This file has its own path so that booth/stage/dance.cpp keeps a single entry
// in compile_commands.json, which agentctl.py compile --context needs.
#include "../stage/dance.cpp"
