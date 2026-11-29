// Copyright (c) 2012, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include <atomic>
#include <mutex>
#include <stdlib.h>
#include <string.h>

#include "bin/builtin.h"
#include "bin/aotlib.h"
#include "bin/dartutils.h"
#include "bin/error_exit.h"
#include "bin/file.h"
#include "bin/isolate_data.h"
#include "bin/loader.h"
#include "bin/main_options.h"
#include "bin/platform.h"
#include "bin/process.h"
#include "bin/snapshot_utils.h"
#include "bin/uri.h"
#include "bin/utils.h"
#include "include/bin/dart_io_api.h"
#include "include/bin/native_assets_api.h"
#include "include/dart_api.h"
#include "include/dart_embedder_api.h"
#include "include/dart_tools_api.h"
#include "platform/assert.h"
#include "platform/globals.h"
#include "platform/syslog.h"
#include "platform/utils.h"

extern "C" {
extern const uint8_t kDartCoreSnapshotData[];
extern void kDartCoreSnapshotText();
}

namespace dart {
namespace bin {

// Snapshot pieces we link in a snapshot.
const uint8_t* core_snapshot_data = kDartCoreSnapshotData;
const uint8_t* core_snapshot_text =
    reinterpret_cast<const uint8_t*>(kDartCoreSnapshotText);

static const uint8_t* app_snapshot_data = nullptr;
static const uint8_t* app_snapshot_text = nullptr;
static Dart_Isolate main_isolate = nullptr;
static Dart_PersistentHandle isolate_library = nullptr;
static Dart_PersistentHandle drain_microtasks_function = nullptr;
static std::atomic<intptr_t> pending_messages{0};
static std::mutex runtime_api_mutex;
static AppSnapshot* active_app_snapshot = nullptr;
static CStringUniquePtr active_asset_resolution_base;
static uint8_t* update_result_data = nullptr;
static bool vm_initialized = false;
static bool run_attempted = false;
static bool runtime_shutdown = false;
static char runtime_name[] = "dartaotruntimelib";
static char* runtime_argv[] = {runtime_name};

static void OnMessageNotify(Dart_Isolate /*isolate*/) {
  pending_messages.fetch_add(1, std::memory_order_relaxed);
}

DART_EXPORT void THISISATEST() {
  return;
}

#define SAVE_ERROR_AND_EXIT(result)                                            \
  *error = Utils::StrDup(Dart_GetError(result));                               \
  if (Dart_IsCompilationError(result)) {                                       \
    *exit_code = kCompilationErrorExitCode;                                    \
  } else if (Dart_IsApiError(result)) {                                        \
    *exit_code = kApiErrorExitCode;                                            \
  } else {                                                                     \
    *exit_code = kErrorExitCode;                                               \
  }                                                                            \
  Dart_ExitScope();                                                            \
  Dart_ShutdownIsolate();                                                      \
  return nullptr;

#define CHECK_RESULT(result)                                                   \
  if (Dart_IsError(result)) {                                                  \
    SAVE_ERROR_AND_EXIT(result);                                               \
  }

static Dart_Handle SetupCoreLibraries(Dart_Isolate isolate,
                                      IsolateData* isolate_data) {
  auto isolate_group_data = isolate_data->isolate_group_data();
  const auto packages_file = isolate_data->packages_file();
  const auto script_uri = isolate_group_data->script_url;

  Dart_Handle result;

  // Prepare builtin and other core libraries for use to resolve URIs.
  // Set up various closures, e.g: printing, timers etc.
  // Set up package configuration for URI resolution.
#if defined(PRODUCT)
  bool flag_profile_microtasks = false;
#else
  bool flag_profile_microtasks = Options::profile_microtasks();
#endif  // defined(PRODUCT)
  result = DartUtils::SetupCoreLibraries(
      /*is_service_isolate=*/false, Options::trace_loading(),
      flag_profile_microtasks,
      DartIoSettings{
          .namespace_root = Options::namespc() == nullptr
                                ? nullptr
                                : DartUtils::NewString(Options::namespc()),
          .script_uri = script_uri,
          .disable_exit = true,
      });
  if (Dart_IsError(result)) return result;

  // Setup packages config if specified.
  result = DartUtils::SetupPackageConfig(packages_file);
  if (Dart_IsError(result)) return result;

  return Dart_Null();
}

static bool OnIsolateInitialize(void** child_callback_data, char** error) {
  Dart_Isolate isolate = Dart_CurrentIsolate();
  ASSERT(isolate != nullptr);

  auto isolate_group_data =
      reinterpret_cast<IsolateGroupData*>(Dart_CurrentIsolateGroupData());

  auto isolate_data = new IsolateData(isolate_group_data);
  *child_callback_data = isolate_data;

  Dart_EnterScope();
  const auto script_uri = isolate_group_data->script_url;
  Dart_Handle result = SetupCoreLibraries(isolate, isolate_data);
  if (Dart_IsError(result)) goto failed;

  result = Loader::InitForSnapshot(script_uri, isolate_data);
  if (Dart_IsError(result)) goto failed;

  Dart_ExitScope();
  return true;

failed:
  *error = Utils::StrDup(Dart_GetError(result));
  Dart_ExitScope();
  return false;
}

static void* NativeAssetsDlopenRelative(const char* path, char** error) {
  auto isolate_group_data =
      reinterpret_cast<IsolateGroupData*>(Dart_CurrentIsolateGroupData());
  return NativeAssets::DlopenRelative(
      path, isolate_group_data->asset_resolution_base, error);
}

static Dart_Isolate IsolateSetupHelper(Dart_Isolate isolate,
                                       const char* script_uri,
                                       const char* packages_config,
                                       char** error,
                                       int* exit_code) {
  Dart_EnterScope();

  // Set up the library tag handler for the isolate group shared by all
  // isolates in the group.
  Dart_Handle result = Dart_SetLibraryTagHandler(Loader::LibraryTagHandler);
  CHECK_RESULT(result);
  result = Dart_SetDeferredLoadHandler(Loader::DeferredLoadHandler);
  CHECK_RESULT(result);

  auto isolate_data = reinterpret_cast<IsolateData*>(Dart_IsolateData(isolate));

  result = SetupCoreLibraries(isolate, isolate_data);
  CHECK_RESULT(result);

  result = Loader::InitForSnapshot(script_uri, isolate_data);
  CHECK_RESULT(result);

#if !defined(DART_PRECOMPILER)
  NativeAssetsApi native_assets;
  memset(&native_assets, 0, sizeof(native_assets));
  native_assets.dlopen_absolute = &NativeAssets::DlopenAbsolute;
  native_assets.dlopen_relative = &NativeAssetsDlopenRelative;
  native_assets.dlopen_system = &NativeAssets::DlopenSystem;
  native_assets.dlopen_executable = &NativeAssets::DlopenExecutable;
  native_assets.dlopen_process = &NativeAssets::DlopenProcess;
  native_assets.dlsym = &NativeAssets::Dlsym;
  native_assets.dlclose = &NativeAssets::Dlclose;
  Dart_InitializeNativeAssetsResolver(&native_assets);
#endif  // !defined(DART_PRECOMPILER)

  // Make the isolate runnable so that it is ready to handle messages.
  Dart_ExitScope();
  Dart_ExitIsolate();
  *error = Dart_IsolateMakeRunnable(isolate);
  if (*error != nullptr) {
    Dart_EnterIsolate(isolate);
    Dart_ShutdownIsolate();
    return nullptr;
  }

  return isolate;
}

// Returns newly created Isolate on success, nullptr on failure.
static Dart_Isolate CreateIsolateGroupAndSetupHelper(
    bool is_main_isolate,
    const char* script_uri,
    const char* asset_resolution_base,
    const char* name,
    const char* packages_config,
    Dart_IsolateFlags* flags,
    char** error,
    int* exit_code) {
  int64_t start = Dart_TimelineGetMicros();
  ASSERT(script_uri != nullptr);
  AppSnapshot* app_snapshot = nullptr;

  const uint8_t* snapshot_data = nullptr;
  const uint8_t* snapshot_text = nullptr;
  if (is_main_isolate) {
    snapshot_data = app_snapshot_data;
    snapshot_text = app_snapshot_text;
  } else {
    // AOT: All isolates need to be run from AOT compiled snapshots.
    const bool kForceLoadFromMemory = false;
    app_snapshot =
        Snapshot::TryReadAppSnapshot(script_uri, kForceLoadFromMemory);
    if (app_snapshot == nullptr || !app_snapshot->IsAOT()) {
      *error = Utils::SCreate(
          "The uri(%s) provided to `Isolate.spawnUri()` does not "
          "contain a valid AOT snapshot.",
          script_uri);
      return nullptr;
    }

    app_snapshot->SetBuffers(&snapshot_data, &snapshot_text);
  }

  auto isolate_group_data = new IsolateGroupData(
      is_main_isolate && Options::script_uri_override() != nullptr
          ? Options::script_uri_override()
          : script_uri,
      asset_resolution_base, packages_config, app_snapshot,
      /*isolate_run_app_snapshot=*/true);

  Dart_Isolate isolate = nullptr;

  IsolateData* isolate_data = nullptr;
  isolate_data = new IsolateData(isolate_group_data);
  isolate =
      Dart_CreateIsolateGroup(script_uri, name, snapshot_data, snapshot_text,
                              flags, isolate_group_data, isolate_data, error);

  Dart_Isolate created_isolate = nullptr;
  if (isolate == nullptr) {
    delete isolate_data;
    delete isolate_group_data;
  } else {
    created_isolate = IsolateSetupHelper(
        isolate, script_uri, packages_config, error, exit_code);
  }
  int64_t end = Dart_TimelineGetMicros();
  Dart_RecordTimelineEvent("CreateIsolateGroupAndSetupHelper", start, end,
                           /*flow_id_count=*/0, nullptr,
                           Dart_Timeline_Event_Duration,
                           /*argument_count=*/0, nullptr, nullptr);
  return created_isolate;
}

#undef CHECK_RESULT

static CStringUniquePtr ResolveSymlinks(const char* path, char** error) {
  auto file_type = File::GetType(nullptr, path, /*follow_links=*/true);
  switch (file_type) {
    case File::kIsLink:
      UNREACHABLE();
    case File::kIsSock:
    case File::kIsPipe:
      // Don't use pipes or sockets as base paths for assets resolution.
      return CStringUniquePtr();
    case File::kDoesNotExist:
      // Don't try to resolve symlinks if the file doesn't exist.
      // `dartdev` and `Isolate.spawnUri` will already issue an error.
      return CStringUniquePtr();
    case File::kIsFile:
    case File::kIsDirectory:
      break;
  }

  const size_t kPathBufSize = PATH_MAX + 1;
  char canon_path[kPathBufSize];
  auto result = File::GetCanonicalPath(nullptr, path, canon_path, kPathBufSize);
  if (result == nullptr) {
    OSError os_error;
    *error = Utils::SCreate(
        "Failed to canonicalize path '%s'. OS error: '%s' (%i).\n", path,
        os_error.message(), os_error.code());
    return CStringUniquePtr();
  }
  return CStringUniquePtr(Utils::StrDup(canon_path));
}

// Get a file path from the script uri if it is a file uri and resolve symlinks.
static CStringUniquePtr FindAssetResolutionBase(const char* script_uri,
                                                char** error) {
  static const char* data_schema = "data:";
  static const int data_schema_length = 5;
  static const char* package_scheme = "package:";
  static const int package_scheme_length = 8;
  static const char* https_scheme = "https://";
  static const int https_scheme_length = 8;
  static const char* http_scheme = "http://";
  static const int http_scheme_length = 7;
  static const char* file_schema = "file://";
  static const int file_schema_length = 7;

  if ((strlen(script_uri) > data_schema_length &&
       strncmp(script_uri, data_schema, data_schema_length) == 0) ||
      (strlen(script_uri) > data_schema_length &&
       strncmp(script_uri, package_scheme, package_scheme_length) == 0) ||
      (strlen(script_uri) > package_scheme_length &&
       strncmp(script_uri, https_scheme, https_scheme_length) == 0) ||
      (strlen(script_uri) > http_scheme_length &&
       strncmp(script_uri, http_scheme, http_scheme_length) == 0)) {
    // No base path for assets.
    return CStringUniquePtr();
  }

  if (strlen(script_uri) > file_schema_length &&
      strncmp(script_uri, file_schema, file_schema_length) == 0) {
    // Isolate.spawnUri sets a `source` including the file schema,
    // e.g. Isolate.spawnUri may make the embedder pass a file:// uri.
    return ResolveSymlinks(File::UriToPath(script_uri).get(), error);
  }

  // It's possible to spawn uri without a scheme, assume file path.
  return ResolveSymlinks(script_uri, error);
}

static Dart_Isolate CreateIsolateGroupAndSetup(const char* script_uri,
                                               const char* main,
                                               const char* package_root,
                                               const char* package_config,
                                               Dart_IsolateFlags* flags,
                                               void* callback_data,
                                               char** error) {
  // The VM should never call the isolate helper with a nullptr flags.
  ASSERT(flags != nullptr);
  ASSERT(flags->version == DART_FLAGS_CURRENT_VERSION);
  ASSERT(package_root == nullptr);

  if (error != nullptr) {
    *error = nullptr;
  }

  bool dontneed_safe = true;
#if defined(DART_HOST_OS_LINUX)
  // This would also be true in Linux, except that Google3 overrides the default
  // ELF interpreter to one that apparently doesn't create proper mappings.
  dontneed_safe = false;
#elif defined(DEBUG)
  // If the snapshot isn't file-backed, madvise(DONT_NEED) is destructive.
  if (Options::force_load_from_memory()) {
    dontneed_safe = false;
  }
#endif
  flags->snapshot_is_dontneed_safe = dontneed_safe;

  int exit_code = 0;

  bool is_main_isolate = false;
  auto asset_resolution_base = FindAssetResolutionBase(script_uri, error);
  if (*error != nullptr) {
    return nullptr;
  }
  return CreateIsolateGroupAndSetupHelper(
      is_main_isolate, script_uri, asset_resolution_base.get(), main,
      package_config, flags, error, &exit_code);
}

static void OnIsolateShutdown(void* isolate_group_data, void* isolate_data) {
  Dart_EnterScope();
  Dart_Handle sticky_error = Dart_GetStickyError();
  if (!Dart_IsNull(sticky_error) && !Dart_IsFatalError(sticky_error)) {
    Syslog::PrintErr("%s\n", Dart_GetError(sticky_error));
  }
  Dart_ExitScope();
}

static void DeleteIsolateData(void* isolate_group_data, void* callback_data) {
  auto isolate_data = reinterpret_cast<IsolateData*>(callback_data);
  delete isolate_data;
}

static void DeleteIsolateGroupData(void* callback_data) {
  auto isolate_group_data = reinterpret_cast<IsolateGroupData*>(callback_data);
  delete isolate_group_data;
}

int StartMainIsolate(const char* script_name,
                     const char* asset_resolution_base,
                     CommandLineOptions* dart_options) {
  // Call CreateIsolateGroupAndSetup which creates an isolate and loads up
  // the specified application script.
  char* error = nullptr;
  int exit_code = 0;
  Dart_IsolateFlags flags;
  Dart_IsolateFlagsInitialize(&flags);
  flags.is_system_isolate = Options::mark_main_isolate_as_system_isolate();
  bool dontneed_safe = true;
#if defined(DART_HOST_OS_LINUX)
  // This would also be true in Linux, except that Google3 overrides the default
  // ELF interpreter to one that apparently doesn't create proper mappings.
  dontneed_safe = false;
#elif defined(DEBUG)
  // If the snapshot isn't file-backed, madvise(DONT_NEED) is destructive.
  if (Options::force_load_from_memory()) {
    dontneed_safe = false;
  }
#endif
  flags.snapshot_is_dontneed_safe = dontneed_safe;

  Dart_Isolate isolate = CreateIsolateGroupAndSetupHelper(
      /* is_main_isolate */ true, script_name, asset_resolution_base, "main",
      nullptr, &flags, &error, &exit_code);

  if (isolate == nullptr) {
    Syslog::PrintErr("%s\n", error == nullptr ? "Isolate creation failed"
                                              : error);
    free(error);
    return (exit_code != 0) ? exit_code : kErrorExitCode;
  }
  main_isolate = isolate;
  Dart_EnterIsolate(isolate);
  ASSERT(isolate == Dart_CurrentIsolate());
  ASSERT(isolate != nullptr);
  Dart_EnterScope();

  auto run_isolate = [&]() -> int {
    Dart_Handle root_lib = Dart_RootLibrary();
    if (Dart_IsNull(root_lib)) {
      Syslog::PrintErr("Unable to find root library for '%s'\n", script_name);
      return kErrorExitCode;
    }

    Dart_Handle main_closure =
        Dart_GetField(root_lib, Dart_NewStringFromCString("main"));
    if (Dart_IsError(main_closure)) {
      Syslog::PrintErr("%s\n", Dart_GetError(main_closure));
      return Dart_IsCompilationError(main_closure)
                 ? kCompilationErrorExitCode
                 : kErrorExitCode;
    }
    if (!Dart_IsClosure(main_closure)) {
      Syslog::PrintErr("Unable to find 'main' in root library '%s'\n",
                       script_name);
      return kErrorExitCode;
    }

    Dart_SetMessageNotifyCallback(OnMessageNotify);
    Dart_Handle isolate_lib =
        Dart_LookupLibrary(Dart_NewStringFromCString("dart:isolate"));
    if (Dart_IsError(isolate_lib)) {
      Syslog::PrintErr("%s\n", Dart_GetError(isolate_lib));
      return kErrorExitCode;
    }

    Dart_PersistentHandle persistent_isolate_lib =
        Dart_NewPersistentHandle(isolate_lib);
    Dart_Handle drain_function_name =
        Dart_NewStringFromCString("_runPendingImmediateCallback");
    if (Dart_IsError(drain_function_name)) {
      Syslog::PrintErr("%s\n", Dart_GetError(drain_function_name));
      Dart_DeletePersistentHandle(persistent_isolate_lib);
      return kErrorExitCode;
    }
    Dart_PersistentHandle persistent_drain_function =
        Dart_NewPersistentHandle(drain_function_name);

    const intptr_t kNumIsolateArgs = 2;
    Dart_Handle isolate_args[kNumIsolateArgs];
    isolate_args[0] = main_closure;
    isolate_args[1] = dart_options->CreateRuntimeOptions();

    Dart_Handle result =
        Dart_Invoke(isolate_lib,
                    Dart_NewStringFromCString("_startMainIsolate"),
                    kNumIsolateArgs, isolate_args);
    if (Dart_IsError(result)) {
      Syslog::PrintErr("%s\n", Dart_GetError(result));
      Dart_DeletePersistentHandle(persistent_isolate_lib);
      Dart_DeletePersistentHandle(persistent_drain_function);
      return Dart_IsCompilationError(result) ? kCompilationErrorExitCode
                                              : kErrorExitCode;
    }

    isolate_library = persistent_isolate_lib;
    drain_microtasks_function = persistent_drain_function;
    return 0;
  };
  exit_code = run_isolate();

  Dart_ExitScope();

  if (exit_code == 0) {
    Dart_ExitIsolate();
  } else {
    Dart_SetMessageNotifyCallback(nullptr);
    Dart_ShutdownIsolate();
    main_isolate = nullptr;
    pending_messages.store(0, std::memory_order_relaxed);
  }
  return exit_code;
}

#undef CHECK_RESULT

static bool CheckForInvalidPath(const char* path) {
  // TODO(zichangguo): "\\?\" is a prefix for paths on Windows.
  // Arguments passed are parsed as an URI. "\\?\" causes problems as a part
  // of URIs. This is a temporary workaround to prevent VM from crashing.
  // Issue: https://github.com/dart-lang/sdk/issues/42779
  if (strncmp(path, "\\\\?\\", 4) == 0) {
    Syslog::PrintErr("\\\\?\\ prefix is not supported");
    return false;
  }
  return true;
}

static void ClearSnapshotState() {
  delete active_app_snapshot;
  active_app_snapshot = nullptr;
  active_asset_resolution_base.reset();
  app_snapshot_data = nullptr;
  app_snapshot_text = nullptr;
}

static void ClearUpdateResult() {
  free(update_result_data);
  update_result_data = nullptr;
}

static int ShutdownRuntime() {
  if (main_isolate != nullptr) {
    Dart_EnterIsolate(main_isolate);
    Dart_EnterScope();
    Dart_SetMessageNotifyCallback(nullptr);
    Dart_DeletePersistentHandle(isolate_library);
    Dart_DeletePersistentHandle(drain_microtasks_function);
    isolate_library = nullptr;
    drain_microtasks_function = nullptr;
    Dart_ExitScope();
    Dart_ShutdownIsolate();
    main_isolate = nullptr;
  }
  pending_messages.store(0, std::memory_order_relaxed);

  int exit_code = 0;
  if (vm_initialized) {
    char* error = Dart_Cleanup();
    vm_initialized = false;
    if (error != nullptr) {
      Syslog::PrintErr("VM cleanup failed: %s\n", error);
      free(error);
      exit_code = kErrorExitCode;
    }
    Process::TerminateExitCodeHandler();
    if (exit_code == 0) {
      exit_code = Process::GlobalExitCode();
    }
  }

  dart::embedder::Cleanup();
  Options::Cleanup();
  ClearSnapshotState();
  ClearUpdateResult();
  runtime_shutdown = true;
  return exit_code;
}

static int RunSnapshot(const char* snapshot_path) {
  if (run_attempted || vm_initialized || runtime_shutdown) {
    Syslog::PrintErr("The AOT runtime is already running or shut down\n");
    return kErrorExitCode;
  }
  if (snapshot_path == nullptr || snapshot_path[0] == '\0') {
    Syslog::PrintErr("A non-empty AOT snapshot path is required\n");
    return kErrorExitCode;
  }
  if (!CheckForInvalidPath(snapshot_path)) {
    return kErrorExitCode;
  }

  const char* script_name = snapshot_path;
  Loader::InitOnce();
  active_app_snapshot = Snapshot::TryReadAppSnapshot(
      snapshot_path, /*force_load_from_memory=*/false);
  if (active_app_snapshot == nullptr || !active_app_snapshot->IsAOT()) {
    Syslog::PrintErr("'%s' is not a valid AOT snapshot\n", snapshot_path);
    ClearSnapshotState();
    return kErrorExitCode;
  }
  run_attempted = true;
  active_app_snapshot->SetBuffers(&app_snapshot_data, &app_snapshot_text);

  char* error = nullptr;
  active_asset_resolution_base =
      FindAssetResolutionBase(snapshot_path, &error);
  if (error != nullptr) {
    Syslog::PrintErr("%s", error);
    free(error);
    ClearSnapshotState();
    return kErrorExitCode;
  }

  CommandLineOptions vm_options(3);
  if (kWordSize <= 4) {
    vm_options.AddArgument("--new_gen_semi_max_size=16");
  } else {
    vm_options.AddArgument("--new_gen_semi_max_size=32");
  }
  vm_options.AddArgument("--new_gen_growth_factor=4");
  vm_options.AddArgument("--precompilation");
  if (!dart::embedder::InitOnce(&error)) {
    Syslog::PrintErr("Standalone embedder initialization failed: %s\n", error);
    free(error);
    ClearSnapshotState();
    return kErrorExitCode;
  }

  Process::SetGlobalExitCode(0);
  error = Dart_SetVMFlags(vm_options.count(), vm_options.arguments());
  if (error != nullptr) {
    Syslog::PrintErr("Setting VM flags failed: %s\n", error);
    free(error);
    dart::embedder::Cleanup();
    Options::Cleanup();
    ClearSnapshotState();
    return kErrorExitCode;
  }

  // Initialize the Dart VM.
  Dart_InitializeParams init_params;
  memset(&init_params, 0, sizeof(init_params));
  init_params.version = DART_INITIALIZE_PARAMS_CURRENT_VERSION;
  init_params.create_group = CreateIsolateGroupAndSetup;
  init_params.initialize_isolate = OnIsolateInitialize;
  init_params.shutdown_isolate = OnIsolateShutdown;
  init_params.cleanup_isolate = DeleteIsolateData;
  init_params.cleanup_group = DeleteIsolateGroupData;
  init_params.file_open = DartUtils::OpenFile;
  init_params.file_read = DartUtils::ReadFile;
  init_params.file_write = DartUtils::WriteFile;
  init_params.file_close = DartUtils::CloseFile;
  init_params.entropy_source = DartUtils::EntropySource;
  init_params.start_kernel_isolate = false;

  error = Dart_Initialize(&init_params);
  if (error != nullptr) {
    dart::embedder::Cleanup();
    Syslog::PrintErr("VM initialization failed: %s\n", error);
    free(error);
    Options::Cleanup();
    ClearSnapshotState();
    return kErrorExitCode;
  }
  vm_initialized = true;

  Platform::SetExecutableArguments(1, runtime_argv);
  CommandLineOptions dart_options(1);
  const int exit_code = StartMainIsolate(
      script_name, active_asset_resolution_base.get(), &dart_options);
  if (exit_code != 0) {
    ShutdownRuntime();
    return exit_code;
  }
  return 0;
}

static int PumpMessages() {
  if (main_isolate == nullptr) {
    Syslog::PrintErr("The AOT runtime has not started\n");
    return kErrorExitCode;
  }

  const intptr_t messages_to_process =
      pending_messages.exchange(0, std::memory_order_acq_rel);
  Dart_EnterIsolate(main_isolate);
  Dart_EnterScope();

  int exit_code = 0;
  Dart_Handle result = Dart_Invoke(
      Dart_HandleFromPersistent(isolate_library),
      Dart_HandleFromPersistent(drain_microtasks_function), 0, nullptr);
  if (Dart_IsError(result)) {
    Syslog::PrintErr("Failed to run pending microtasks: %s\n",
                     Dart_GetError(result));
    exit_code = kErrorExitCode;
  }

  for (intptr_t i = 0; i < messages_to_process; i++) {
    result = Dart_HandleMessage();
    if (Dart_IsError(result)) {
      Syslog::PrintErr("Failed to handle isolate message: %s\n",
                       Dart_GetError(result));
      exit_code = kErrorExitCode;
    }
  }

  Dart_ExitScope();
  Dart_ExitIsolate();
  return exit_code;
}

static int InvokeUpdate(const uint8_t* bytes,
                        intptr_t length,
                        const uint8_t** output_bytes,
                        intptr_t* output_length) {
  ClearUpdateResult();

  if (output_bytes != nullptr) {
    *output_bytes = nullptr;
  }
  if (output_length != nullptr) {
    *output_length = 0;
  }
  if (output_bytes == nullptr || output_length == nullptr) {
    Syslog::PrintErr("An output pointer passed to 'update' is null\n");
    return kErrorExitCode;
  }

  if (!vm_initialized || main_isolate == nullptr) {
    Syslog::PrintErr("The AOT runtime has not started\n");
    return kErrorExitCode;
  }
  if (length < 0 || (bytes == nullptr && length > 0)) {
    Syslog::PrintErr("Invalid byte array passed to 'update'\n");
    return kErrorExitCode;
  }

  Dart_EnterIsolate(main_isolate);
  Dart_EnterScope();

  Dart_Handle root_library = Dart_RootLibrary();
  int exit_code = 0;
  if (Dart_IsError(root_library)) {
    Syslog::PrintErr("Unable to find the snapshot root library: %s\n",
                     Dart_GetError(root_library));
    exit_code =
        Dart_IsApiError(root_library) ? kApiErrorExitCode : kErrorExitCode;
  } else if (Dart_IsNull(root_library)) {
    Syslog::PrintErr("Unable to find the snapshot root library\n");
    exit_code = kErrorExitCode;
  } else {
    const uint8_t empty_bytes = 0;
    const void* input_bytes = bytes == nullptr ? &empty_bytes : bytes;
    Dart_Handle dart_bytes = DartUtils::MakeUint8Array(input_bytes, length);
    if (Dart_IsError(dart_bytes)) {
      Syslog::PrintErr("Failed to create Uint8List for 'update': %s\n",
                       Dart_GetError(dart_bytes));
      exit_code =
          Dart_IsApiError(dart_bytes) ? kApiErrorExitCode : kErrorExitCode;
    } else {
      Dart_Handle arguments[] = {dart_bytes};
      Dart_Handle result =
          Dart_Invoke(root_library, Dart_NewStringFromCString("update"), 1,
                      arguments);
      if (Dart_IsError(result)) {
        Syslog::PrintErr("Failed to invoke 'update': %s\n",
                         Dart_GetError(result));
        exit_code =
            Dart_IsApiError(result) ? kApiErrorExitCode : kErrorExitCode;
      } else if (Dart_GetTypeOfTypedData(result) != Dart_TypedData_kUint8) {
        Syslog::PrintErr("Dart function 'update' must return a Uint8List\n");
        exit_code = kErrorExitCode;
      } else {
        Dart_TypedData_Type result_type;
        void* result_bytes = nullptr;
        intptr_t result_length = 0;
        Dart_Handle acquire_result = Dart_TypedDataAcquireData(
            result, &result_type, &result_bytes, &result_length);
        if (Dart_IsError(acquire_result)) {
          Syslog::PrintErr(
              "Failed to access the Uint8List returned by "
              "'update': %s\n",
              Dart_GetError(acquire_result));
          exit_code = Dart_IsApiError(acquire_result) ? kApiErrorExitCode
                                                      : kErrorExitCode;
        } else {
          uint8_t* copied_bytes = nullptr;
          if (result_type == Dart_TypedData_kUint8 && result_length > 0) {
            copied_bytes = static_cast<uint8_t*>(malloc(result_length));
            if (copied_bytes == nullptr) {
              Syslog::PrintErr("Failed to allocate output buffer for "
                               "'update'\n");
              exit_code = kErrorExitCode;
            } else {
              memcpy(copied_bytes, result_bytes, result_length);
            }
          }
          if (result_type != Dart_TypedData_kUint8) {
            Syslog::PrintErr(
                "Dart function 'update' must return a Uint8List\n");
            exit_code = kErrorExitCode;
          }
          Dart_Handle release_result = Dart_TypedDataReleaseData(result);
          if (Dart_IsError(release_result)) {
            free(copied_bytes);
            Syslog::PrintErr("Failed to release the Uint8List returned by "
                             "'update': %s\n",
                             Dart_GetError(release_result));
            exit_code = Dart_IsApiError(release_result) ? kApiErrorExitCode
                                                        : kErrorExitCode;
          } else if (exit_code == 0) {
            update_result_data = copied_bytes;
            *output_bytes = update_result_data;
            *output_length = result_length;
          } else {
            free(copied_bytes);
          }
        }
      }
    }
  }

  Dart_ExitScope();
  Dart_ExitIsolate();
  return exit_code;
}

}  // namespace bin
}  // namespace dart

DART_EXPORT int DartAotRuntimeRun(const char* snapshot_path) {
  std::lock_guard<std::mutex> lock(dart::bin::runtime_api_mutex);
  return dart::bin::RunSnapshot(snapshot_path);
}

DART_EXPORT int DartAotRuntimePumpMessages(void) {
  std::lock_guard<std::mutex> lock(dart::bin::runtime_api_mutex);
  return dart::bin::PumpMessages();
}

DART_EXPORT int DartAotRuntimeUpdate(const uint8_t* bytes,
                                     intptr_t length,
                                     const uint8_t** output_bytes,
                                     intptr_t* output_length) {
  std::lock_guard<std::mutex> lock(dart::bin::runtime_api_mutex);
  return dart::bin::InvokeUpdate(bytes, length, output_bytes, output_length);
}

DART_EXPORT int DartAotRuntimeShutdown(void) {
  std::lock_guard<std::mutex> lock(dart::bin::runtime_api_mutex);
  if (dart::bin::runtime_shutdown) {
    return 0;
  }
  if (!dart::bin::vm_initialized) {
    dart::Syslog::PrintErr("The AOT runtime is not initialized\n");
    return dart::bin::kErrorExitCode;
  }
  return dart::bin::ShutdownRuntime();
}
