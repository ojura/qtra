#pragma once

// The functions of tests/inline_fixture.cpp the host and the test reach.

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
