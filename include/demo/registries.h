#pragma once

// Modules loaded into the cube share three registries, each a named direct
// child of the host cube: the scene compositor (scene.h), which the cube
// demo's modules and the booth's share, and the booth's Magic box commands
// (booth/stage/commands.h) and its acts' marks (booth/stage/formation.h). Each
// is a shared object (include/agent/shared_object.h): its header states it
// with QTRA_SHARED_OBJECT, its acquire joins it through qtra::join with the
// joining module's keeper, and every module uses the object made from the same
// code as its own, by the identity the record step writes into the module. A
// change to a registry's header therefore changes the identity of every module
// that joins it, and agentctl's reload and up bring those modules in together.
//
// Each registry deletes itself when its last owner leaves: the scene's owners
// draw in it, the commands' register commands, settings or the console, and
// the marks' are the act that provides them and the stage that publishes its
// panels (booth/stage/formation.h). So an object of an older identity goes
// with the last module of that identity.
//
// Modules this project builds export only the agent's entry points
// (limit_module_exports in CMakeLists.txt), which keeps every function-local
// static of these headers the module's own; the join record is hidden besides.
//
// The build target test_party_dance_layout_shift (booth/CMakeLists.txt) builds
// the dance with -DQTRA_SHARED_IDENTITY_VARIANT=shift, which gives it a second
// identity for all three objects from the same source, so the booth's tests can
// run two builds of the registries side by side.
#include "agent/shared_object.h"

#include <QObject>
#include <QString>
#include <QVariant>
