// This file builds the party dance at a second identity of the party's shared
// objects (include/agent/shared_object.h; the build target
// test_party_dance_layout_shift in booth/CMakeLists.txt defines
// QTRA_SHARED_IDENTITY_VARIANT), so that booth/tests/test_dance.py can run two
// builds of the registries in one host. The file has its own path so that
// booth/stage/dance.cpp keeps a single entry in compile_commands.json, because
// agentctl.py compile --context needs a single entry.
#include "../stage/dance.cpp"
