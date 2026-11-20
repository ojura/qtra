// The party dance with the next party registry layout number
// (include/demo/party_registry.h), so that tests/test_party_dance.py can run
// modules of two registry layouts in one host. This file has its own path so
// that snippets/party_dance.cpp keeps a single entry in compile_commands.json,
// which tools/compile_snippet.py --context needs.
#define PARTY_REGISTRY_ABI_SHIFT 1
#include "../snippets/party_dance.cpp"
