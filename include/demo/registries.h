#pragma once

// Modules loaded into the cube share three registries, and each one is a
// direct child of the host cube with its own object name. The scene compositor
// (scene.h) is used by the cube demo's modules and by the booth's. The other
// two belong to the booth: the registry of its Magic box commands
// (booth/stage/commands.h) and the registry of the marks of its acts
// (booth/stage/formation.h). Each registry is a shared object
// (include/agent/shared_object.h): its class declares that with
// QTRA_SHARED_OBJECT, and its acquire function joins the object through
// qtra::join with the joining module's keeper. Every module uses only the
// object that was made from the same code as its own copy of the class, and
// join finds that object by the identity that the record step writes into the
// module. A change to a registry's header therefore changes the identity
// recorded in every module that joins the registry, and agentctl's reload and
// up commands reload those modules together.
//
// Each registry deletes itself when its last owner leaves. The scene's owners
// are the modules that draw in it, the command registry's owners register
// commands, settings or the console, and the owners of the marks are the act
// that provides them and the stage that publishes its panels
// (booth/stage/formation.h). An object of an older identity is therefore
// deleted when the last module of that identity leaves it.
//
// The modules built by this project export only the agent's entry points
// (limit_module_exports in CMakeLists.txt), so each module has its own copy of
// every function-local static in these headers. The join record is not
// exported either.
//
// The build target test_party_dance_layout_shift (booth/CMakeLists.txt) builds
// the dance with -DQTRA_SHARED_IDENTITY_VARIANT=shift. The define gives the
// dance a second identity for all three objects, built from the same source,
// so the booth's tests can run two builds of the registries side by side.
#include "agent/shared_object.h"

#include <QObject>
#include <QString>
#include <QVariant>
