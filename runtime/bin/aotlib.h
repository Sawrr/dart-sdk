#ifndef RUNTIME_BIN_AOTLIB_H_
#define RUNTIME_BIN_AOTLIB_H_

#include "include/dart_api.h"

// Loads the AOT snapshot and starts its main isolate without blocking on the
// isolate message loop.
DART_EXPORT int DartAotRuntimeRun(const char* snapshot_path);

// Runs pending microtasks and handles messages queued for the main isolate.
DART_EXPORT int DartAotRuntimePumpMessages(void);

// Invokes the snapshot's root-library `update` function with a copied Uint8List.
// It must return a Uint8List. output_bytes points to a native copy of its data,
// valid until the next call to DartAotRuntimeUpdate or
// DartAotRuntimeShutdown. The host must consume the data before making one of
// those calls.
DART_EXPORT int DartAotRuntimeUpdate(const uint8_t* bytes,
                                     intptr_t length,
                                     const uint8_t** output_bytes,
                                     intptr_t* output_length);

// Shuts down the isolate and VM. Returns the Dart program's exit code on
// success.
DART_EXPORT int DartAotRuntimeShutdown(void);

#endif  // RUNTIME_BIN_AOTLIB_H_
