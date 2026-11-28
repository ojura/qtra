#pragma once

class MainWindow;
class CubePatches;
class RuntimeAgent;

// Adds this application's part of the protocol to the agent: the cube.* and
// patch.* commands, the events published for the window's and the widget's
// signals, the render executor and the application's fields in the hello
// message.
//
// The agent's own code does not refer to any of them. The agent keeps the
// socket, the command table, the refusals of unknown commands and unknown
// parameters, the events' sequence numbers, their history and the
// subscriptions, and this code reaches it only through registerCommand,
// registerExecutor, registerHelloField and publishEvent. The core's
// PatchService binds replacements, and the cube's patch commands bind through
// it.
//
// Returns false if any registration was refused. The agent refuses a
// registration whose name is already taken, and the registrations that
// succeeded before it are not undone. The demo treats a false return as fatal
// at startup (main.cpp), so it does not run with a half-registered agent.
//
// The window and the cube's patches must both outlive the agent, because the
// command handlers and hello fields registered here hold references to them.
// The connections made here have the agent as their receiver, so Qt drops
// them when the agent is destroyed. main.cpp declares the window and the
// patches before the agent, so the agent is destroyed first.
bool registerCubeProtocol(RuntimeAgent& agent, MainWindow& window, CubePatches& modules);
