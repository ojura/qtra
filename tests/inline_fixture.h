#pragma once

// Declarations for tests/inline_fixture.cpp. inline_fixture_host calls these
// functions, and tests/test_inline_patch.py refers to them by their symbols.

namespace inline_fixture {

struct Shape {
    virtual ~Shape();
    virtual int area() const = 0;
};

struct State {
    int calls;
    int fileCalls;
    int otherCalls;
    const void* squareVtable;
};

extern int g_calls;
extern int g_seed;

int alpha(int x);
int beta(int x, const void** vtable);
int gamma(int x);
int delta(int x);
int oneByte(int x);
int callWordOnly(int x);
int threadLocal(int x);
State state();

} // namespace inline_fixture
