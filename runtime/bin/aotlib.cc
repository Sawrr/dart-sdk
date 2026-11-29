// Copyright (c) 2012, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "bin/main_impl.h"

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

static bool vm_run_app_snapshot = false;
static const uint8_t* app_snapshot_data = nullptr;
static const uint8_t* app_snapshot_text = nullptr;
static Dart_Isolate main_isolate = nullptr;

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
          .disable_exit = Options::exit_disabled(),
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

#define CHECK_RESULT(result)                                                   \
  if (Dart_IsError(result)) {                                                  \
    const int exit_code = Dart_IsCompilationError(result)                      \
                              ? kCompilationErrorExitCode                      \
                              : kErrorExitCode;                                \
    ErrorExit(exit_code, "%s\n", Dart_GetError(result));                       \
  }

void RunMainIsolate(const char* script_name,
                    const char* asset_resolution_base,
                    const char* package_config_override,
                    CommandLineOptions* dart_options) {
  if (script_name != nullptr) {
    const char* base_name = strrchr(script_name, '/');
    if (base_name == nullptr) {
      base_name = script_name;
    } else {
      base_name++;  // Skip '/'.
    }
    const intptr_t kMaxNameLength = 64;
    char name[kMaxNameLength];
    Utils::SNPrint(name, kMaxNameLength, "dart:%s", base_name);
    Platform::SetProcessName(name);
  }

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
      Options::packages_file() == nullptr ? package_config_override
                                          : Options::packages_file(),
      &flags, &error, &exit_code);

  if (isolate == nullptr) {
    Syslog::PrintErr("%s\n", error);
    free(error);
    error = nullptr;
    Process::TerminateExitCodeHandler();
    error = Dart_Cleanup();
    if (error != nullptr) {
      Syslog::PrintErr("VM cleanup failed: %s\n", error);
      free(error);
    }
    dart::embedder::Cleanup();
    Platform::Exit((exit_code != 0) ? exit_code : kErrorExitCode);
  }
  main_isolate = isolate;
  Dart_EnterIsolate(isolate);
  ASSERT(isolate == Dart_CurrentIsolate());
  ASSERT(isolate != nullptr);
  Dart_Handle result;

  Dart_EnterScope();

  // Lookup the library of the root script.
  Dart_Handle root_lib = Dart_RootLibrary();

  if (Dart_IsNull(root_lib)) {
    ErrorExit(kErrorExitCode, "Unable to find root library for '%s'\n",
              script_name);
  }

  // Create a closure for the main entry point which is in the exported
  // namespace of the root library or invoke a getter of the same name
  // in the exported namespace and return the resulting closure.
  Dart_Handle main_closure =
      Dart_GetField(root_lib, Dart_NewStringFromCString("main"));
  CHECK_RESULT(main_closure);
  if (!Dart_IsClosure(main_closure)) {
    ErrorExit(kErrorExitCode, "Unable to find 'main' in root library '%s'\n",
              script_name);
  }

  // Call _startIsolate in the isolate library to enable dispatching the
  // initial startup message.
  const intptr_t kNumIsolateArgs = 2;
  Dart_Handle isolate_args[kNumIsolateArgs];
  isolate_args[0] = main_closure;                          // entryPoint
  isolate_args[1] = dart_options->CreateRuntimeOptions();  // args

  Dart_Handle isolate_lib =
      Dart_LookupLibrary(Dart_NewStringFromCString("dart:isolate"));
  result =
      Dart_Invoke(isolate_lib, Dart_NewStringFromCString("_startMainIsolate"),
                  kNumIsolateArgs, isolate_args);
  CHECK_RESULT(result);

  // Keep handling messages until the last active receive port is closed.
  result = Dart_RunLoop();
  CHECK_RESULT(result);

  Dart_ExitScope();

  // Shutdown the isolate.
  Dart_ShutdownIsolate();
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

void RunCommandLine(int argc, char** argv) {
  char* script_name = nullptr;
  CStringUniquePtr asset_resolution_base = CStringUniquePtr();
  char* package_config_override = nullptr;
  const int EXTRA_VM_ARGUMENTS = 10;
  CommandLineOptions vm_options(argc + EXTRA_VM_ARGUMENTS);
  CommandLineOptions dart_options(argc + EXTRA_VM_ARGUMENTS);
  bool print_flags_seen = false;

  // On Windows, the argv strings are code page encoded and not
  // utf8. We need to convert them to utf8.
  bool argv_converted = ShellUtils::GetUtf8Argv(argc, argv);

  // When running from the command line we assume that we are optimizing for
  // throughput, and therefore use a larger new gen semi space size and a faster
  // new gen growth factor unless others have been specified.
  if (kWordSize <= 4) {
    vm_options.AddArgument("--new_gen_semi_max_size=16");
  } else {
    vm_options.AddArgument("--new_gen_semi_max_size=32");
  }
  vm_options.AddArgument("--new_gen_growth_factor=4");

  auto parse_arguments =
      [&](int argc, char** argv, CommandLineOptions* vm_options,
          CommandLineOptions* dart_options, bool parsing_dart_vm_options) {
        bool success = Options::ParseArguments(
            argc, argv, vm_run_app_snapshot, parsing_dart_vm_options,
            vm_options, &script_name, dart_options, &print_flags_seen);
        if (!success) {
          if (Options::help_option()) {
            Options::PrintUsage();
            Platform::Exit(0);
          } else if (Options::version_option()) {
            Options::PrintVersion();
            Platform::Exit(0);
          } else if (print_flags_seen) {
            // Will set the VM flags, print them out and then we exit as no
            // script was specified on the command line.
            char* error =
                Dart_SetVMFlags(vm_options->count(), vm_options->arguments());
            if (error != nullptr) {
              Syslog::PrintErr("Setting VM flags failed: %s\n", error);
              free(error);
              Platform::Exit(kErrorExitCode);
            }
            Platform::Exit(0);
          } else {
            Options::PrintUsage();
            Platform::Exit(kErrorExitCode);
          }
        }
      };

  AppSnapshot* app_snapshot = nullptr;
  // If the executable binary contains the runtime together with an appended
  // snapshot, load and run that.
  // Any arguments passed to such an executable are meant for the actual
  // application so skip all Dart VM flag parsing.

  const size_t kPathBufSize = PATH_MAX + 1;
  char executable_path[kPathBufSize];
  if (Platform::ResolveExecutablePathInto(executable_path, kPathBufSize) > 0) {
    auto prepare_app_snapshot = [&]() {
      char* error = nullptr;
      asset_resolution_base = ResolveSymlinks(executable_path, &error);
      if (error != nullptr) {
        Syslog::PrintErr("%s", error);
        free(error);
        delete app_snapshot;
        Platform::Exit(kErrorExitCode);
      }
      for (int i = 1; i < argc; i++) {
        dart_options.AddArgument(argv[i]);
      }

      int env_argc = 0;
      char** env_argv = Options::GetEnvArguments(argv[0], &env_argc);
      if (env_argv != nullptr) {
        // Discard Dart options produced while parsing DART_VM_OPTIONS.
        CommandLineOptions tmp_options(env_argc + EXTRA_VM_ARGUMENTS);
        vm_options.EnsureCapacity(env_argc + EXTRA_VM_ARGUMENTS);
        parse_arguments(env_argc, env_argv, &vm_options, &tmp_options,
                        /*parsing_dart_vm_options=*/true);
      }
    };

    app_snapshot = Snapshot::TryReadAppendedAppSnapshot(executable_path);
    if (app_snapshot != nullptr) {
      script_name = argv[0];
      prepare_app_snapshot();
    }

  }

  // Parse command line arguments.
  if (app_snapshot == nullptr && script_name == nullptr) {
    parse_arguments(argc, argv, &vm_options, &dart_options,
                    /*parsing_dart_vm_options=*/false);
  }

  Loader::InitOnce();

  auto try_load_snapshots_lambda = [&](void) -> void {
    if (app_snapshot == nullptr) {
      // For testing purposes we add a flag to debug-mode to use the
      // in-memory ELF loader.
      const bool force_load_from_memory =
          false DEBUG_ONLY(|| Options::force_load_from_memory());
      app_snapshot =
          Snapshot::TryReadAppSnapshot(script_name, force_load_from_memory);
    }
    if (app_snapshot != nullptr && app_snapshot->IsJITorAOT()) {
      if (app_snapshot->IsAOT() && !Dart_IsPrecompiledRuntime()) {
        Syslog::PrintErr(
            "%s is an AOT snapshot and should be run with 'dartaotruntime'\n",
            script_name);
        Platform::Exit(kErrorExitCode);
      }
      if (app_snapshot->IsJIT() && Dart_IsPrecompiledRuntime()) {
        Syslog::PrintErr(
            "%s is a JIT snapshot, it cannot be run with 'dartaotruntime'\n",
            script_name);
        Platform::Exit(kErrorExitCode);
      }
      vm_run_app_snapshot = true;
      app_snapshot->SetBuffers(&app_snapshot_data, &app_snapshot_text);
    } else if (app_snapshot == nullptr && Dart_IsPrecompiledRuntime()) {
      Syslog::PrintErr(
          "%s is not an AOT snapshot,"
          " it cannot be run with 'dartaotruntime'\n",
          script_name);
      Platform::Exit(kErrorExitCode);
    }
  };

  // At this point, script_name now points to a script or a valid file path
  // was provided as the first non-flag argument.
  if (script_name != nullptr) {
    if (!CheckForInvalidPath(script_name)) {
      Platform::Exit(0);
    }
    try_load_snapshots_lambda();
  }

  vm_options.AddArgument("--precompilation");
  char* error = nullptr;
  if (!dart::embedder::InitOnce(&error)) {
    Syslog::PrintErr("Standalone embedder initialization failed: %s\n", error);
    free(error);
    Platform::Exit(kErrorExitCode);
  }

  error = Dart_SetVMFlags(vm_options.count(), vm_options.arguments());
  if (error != nullptr) {
    Syslog::PrintErr("Setting VM flags failed: %s\n", error);
    free(error);
    Platform::Exit(kErrorExitCode);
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
    Platform::Exit(kErrorExitCode);
  }

  bool should_run_user_program = true;

  if (should_run_user_program) {
    if (asset_resolution_base.get() == nullptr) {
      asset_resolution_base = ResolveSymlinks(script_name, &error);
      if (error != nullptr) {
        Syslog::PrintErr("%s", error);
        free(error);
        delete app_snapshot;
        Platform::Exit(kErrorExitCode);
      }
    }
    // Run the main isolate until we aren't told to restart.
    RunMainIsolate(script_name, asset_resolution_base.get(),
                   package_config_override, &dart_options);
  }

  error = Dart_Cleanup();
  if (error != nullptr) {
    Syslog::PrintErr("VM cleanup failed: %s\n", error);
    free(error);
  }

  // Terminate process exit-code handler.
  Process::TerminateExitCodeHandler();

  const intptr_t global_exit_code = Process::GlobalExitCode();
  dart::embedder::Cleanup();

  delete app_snapshot;
  asset_resolution_base.reset();

  // Free copied argument strings if converted.
  if (argv_converted) {
    for (int i = 0; i < argc; i++) {
      free(argv[i]);
    }
  }

  // Free environment if any.
  Options::Cleanup();

  Platform::Exit(global_exit_code);
}

}  // namespace bin
}  // namespace dart

DART_EXPORT int DartAotRuntimeRun(const char* snapshot_path) {
  if (snapshot_path == nullptr || snapshot_path[0] == '\0') {
    dart::Syslog::PrintErr("A non-empty AOT snapshot path is required\n");
    return dart::bin::kErrorExitCode;
  }
  char runtime_name[] = "dartaotruntimelib";
  char* argv[] = {runtime_name, dart::Utils::StrDup(snapshot_path)};
  dart::bin::RunCommandLine(2, argv);
  return 0;
}
