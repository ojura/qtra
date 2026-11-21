#pragma once

// The party modules share three registries, each a named direct child of the
// host cube: the scene compositor (party_scene.h), the Magic box commands
// (booth/stage/commands.h) and the acts' marks
// (booth/stage/formation.h). Every module
// compiles the registry classes in from these headers, so an object has the
// layout of the module that created it. Each class has a layout number, `abi`,
// that its objects carry in a property. The number changes whenever the layout
// of the class, or of a type it holds, changes.
//
// A module uses the object of its own layout. Its acquire returns the cube's
// child with the registry's name and the module's layout number, and creates
// one when there is none. The acquiring code has no adapter for an object of
// another layout, so it leaves that object alone: the modules of that layout
// keep using it. The scene and the command registry delete themselves when
// their last owner leaves. The marks registry stays when its provider leaves,
// because the stage reads it through a pointer it acquires once, so an empty
// marks object of an older layout stays under the cube (booth/stage/formation.h
// says what would remove it). During a
// rolling reload, from the first reloaded module until the last module of the
// older layout is released, objects of both layouts therefore live side by
// side, and a module sees only the registrations made in the objects of its
// own layout. Taking over an object of an older layout needs that layout's
// header, kept in a namespace named after its layout number, and an adapter
// that reads the old object's owners and registers them in the new one.
//
// Modules built before this rule find the first direct child with the
// registry's name (QObject::findChild) and use it only when its layout number
// equals theirs. The object of their layout was created before any object of
// a newer layout, so they find it for as long as it exists. The removal that
// deletes an emptied command registry runs in the module that registered or
// removes the owner, so a command registry whose owners all came from such
// modules stays, without owners, after they leave.
//
// The layout numbers are enumerators, which have no storage, so a module reads
// its own number however it is built. A static constexpr data member is an
// inline variable: in a module exported with default visibility, code that
// binds it to a reference (passing it to std::pair's constructor is enough)
// makes GCC emit it as an STB_GNU_UNIQUE symbol, which the dynamic linker
// resolves to one address in the whole process, the first loaded module's.
// Modules this project builds export only the agent's entry points
// (limit_module_exports in CMakeLists.txt), which keeps that data, and every
// function-local static of these headers, the module's own.
//
// A test build adds PARTY_REGISTRY_ABI_SHIFT to the three layout numbers, to
// build a module of a second layout from the same source.
#include <QObject>
#include <QString>
#include <QVariant>

#ifndef PARTY_REGISTRY_ABI_SHIFT
#define PARTY_REGISTRY_ABI_SHIFT 0
#endif

namespace party_scene {

// The host's direct child named `name` whose `layoutProperty` equals `layout`,
// or null.
template <typename Registry>
Registry* findRegistry(QObject* host, const QString& name, const char* layoutProperty, int layout)
{
    for (QObject* child : host->children())
        if (child->objectName() == name && child->property(layoutProperty).toInt() == layout)
            return static_cast<Registry*>(child);
    return nullptr;
}

} // namespace party_scene
