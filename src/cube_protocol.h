#pragma once

class MainWindow;
class CubePatches;
class RuntimeAgent;

// This application's part of the protocol: cube.* and patch.* commands, the
// events the window and widget produce, the render executor, and the
// application fields in hello.
//
// The agent knows none of it. It keeps the socket, the command table, the two
// refusals, event sequence numbers, history and subscription, and everything
// here reaches it through registerCommand, registerExecutor,
// registerHelloField and publishEvent. Binding a replacement is the core's
// (PatchService); the cube's patch commands bind through it.
//
// Returns false if any registration was refused, which happens when a name is
// already taken. Nothing is undone: a caller that treats it as fatal at
// startup, which the demo does, never reaches a half-registered agent.
//
// The window and the cube's patches must both outlive the agent. The connections
// made here have the agent as their receiver, so Qt drops them when it is
// destroyed, and the demo's teardown order is what keeps that from happening
// the other way round.
bool registerCubeProtocol(RuntimeAgent& agent, MainWindow& window, CubePatches& modules);
