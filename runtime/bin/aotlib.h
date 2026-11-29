#ifndef RUNTIME_BIN_AOTLIB_H_
#define RUNTIME_BIN_AOTLIB_H_

#include "include/dart_api.h"

// Loads the AOT snapshot and starts its main isolate without blocking on the
// isolate message loop.
DART_EXPORT int DartAotRuntimeRun(const char* snapshot_path);

// Runs pending microtasks and handles messages queued for the main isolate.
DART_EXPORT int DartAotRuntimePumpMessages(void);

// Shuts down the isolate and VM. Returns the Dart program's exit code on
// success.
DART_EXPORT int DartAotRuntimeShutdown(void);

#endif  // RUNTIME_BIN_AOTLIB_H_
