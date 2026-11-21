#pragma once

// The host functions a module for a host built before the general patch_bind
// reaches by name, with dlsym(RTLD_DEFAULT, ...): their mangled names, in one
// place for the modules that need them (patch_bind_bridge.cpp and
// modules/admission_report.cpp). A module reaches a host function by name, and
// not by its declaration, when the host may lack it: dlsym answers null, which
// the module reports, where an undefined symbol would refuse the whole load.
// Each name is that of the declaration in the header named beside it, in the
// host built from 7141818 (build 1b010c0c). This tree's own declarations may
// differ: its ModuleRegistry::open takes more parameters, and it has no
// ModuleManager.
//
// The tests read these names from here with tools/module_interface.py's
// core_constant, which reads the form `inline constexpr const char* name =
// "...";`; tests/test_host_symbols.py checks that the older host exports each.

namespace runtime_agent::host_symbols {

// src/agent/module_registry.h
inline constexpr const char* registryInstance = "_ZN13runtime_agent14ModuleRegistry8instanceEv";
inline constexpr const char* registryList = "_ZNK13runtime_agent14ModuleRegistry4listEv";
inline constexpr const char* registryOpen = "_ZN13runtime_agent14ModuleRegistry4openERK7QStringRS1_RbS4_";
inline constexpr const char* registryDescribe =
    "_ZN13runtime_agent14ModuleRegistry8describeERKNS0_12LoadedModuleE";

// src/agent/module_manager.h
inline constexpr const char* managerBindReplacement =
    "_ZN13ModuleManager15bindReplacementEPvS0_ybRN13runtime_agent12PatchBindingER7QString";
inline constexpr const char* managerReleaseBinding = "_ZN13ModuleManager14releaseBindingEmyR7QString";

// src/agent/patch_registry.h
inline constexpr const char* patchRegistryInstance = "_ZN13runtime_agent13PatchRegistry8instanceEv";
inline constexpr const char* patchRegistryKnows = "_ZNK13runtime_agent13PatchRegistry5knowsEPv";

} // namespace runtime_agent::host_symbols
