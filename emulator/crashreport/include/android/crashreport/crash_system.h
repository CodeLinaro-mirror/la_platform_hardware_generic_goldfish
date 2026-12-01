// Copyright (C) 2025 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <cstddef>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace crashpad {
class CrashReportDatabase;
class CrashpadClient;
}  // namespace crashpad

namespace android::crashreport {

inline constexpr std::string_view kCrashpadHandlerEnvVar = "AEMU_CRASHPAD_HANDLER";
inline constexpr std::string_view kCrashDatabaseEnvVar = "ANDROID_EMU_CRASH_REPORTING_DATABASE";
inline constexpr std::string_view kEnableCrashReportingEnvVar =
        "ANDROID_EMU_ENABLE_CRASH_REPORTING";
inline constexpr std::string_view kMetricsSessionIdEnvVar = "AEMU_METRICS_SESSION_ID";
inline constexpr std::string_view kUploadConsentEnvVar = "AEMU_UPLOAD_CONSENT";

inline constexpr std::string_view kAnnotationProcessType = "process_type";
inline constexpr std::string_view kAnnotationSessionId = "session_id";

inline constexpr int kMaxCrashReportAgeDays = 7;
inline constexpr size_t kMaxCrashDatabaseSizeMiB = 64;

enum class Consent {
    // Defer upload and retain unuploaded local reports until expiration (unused
    // by the launcher until undecided Studio metrics consent maps to ASK).
    ASK,
    // Upload eligible local reports and remove uploaded entries.
    ALWAYS,
    // Retain local reports for debugging without uploading (pruned on expiration).
    NEVER,
};

std::string_view ConsentToString(Consent consent);
std::optional<Consent> ParseConsent(std::string_view value);

enum class ProcessType {
    kUnknown,
    kLauncher,
    kQemu,
};

struct CrashReportInfo {
    std::string uuid;
    time_t creation_time = 0;
    ProcessType process_type = ProcessType::kUnknown;
    std::filesystem::path minidump_path;
};

struct CrashHandlerConfig {
    // Existing local Crashpad database directory. Empty when crash reporting is
    // disabled and `ANDROID_EMU_CRASH_REPORTING_DATABASE` is unset.
    std::filesystem::path database_directory;
    // Path to the `crashpad_handler` executable. Required when crash reporting
    // is enabled.
    std::filesystem::path handler_path;
    // Optional process role recorded as the `process_type` Crashpad annotation
    // (`"launcher"` or `"qemu"`).
    ProcessType process_type = ProcessType::kUnknown;
    // Optional metrics session UUID recorded as the `session_id` Crashpad
    // annotation.
    std::string session_id;
    // Upload consent recorded as both the process's `upload_consent` Crashpad
    // annotation and `AEMU_UPLOAD_CONSENT` env var for child processes (clears
    // any stale value when `std::nullopt`, failing closed so dumps are not
    // uploaded).
    std::optional<Consent> upload_consent;

    // Builds a `CrashHandlerConfig` for child processes (such as QEMU or
    // `:crash-me`) whose `database_directory`, `handler_path`, `session_id`,
    // and `upload_consent` are passed via environment variables. Fails with
    // `FailedPreconditionError` when crash reporting is enabled and
    // `ANDROID_EMU_CRASH_REPORTING_DATABASE` is unset or empty.
    static absl::StatusOr<CrashHandlerConfig> FromEnv(
            ProcessType process_type = ProcessType::kUnknown);
};

// Starts out-of-process Crashpad crash handling for the current process
// (one-shot; retains `CrashpadClient` internally for the lifetime of the
// process so the Windows heap-corruption VEH stays registered without LIFO
// teardown).
//
// Returns OK as a no-op if crash reporting is disabled via
// `ANDROID_EMU_ENABLE_CRASH_REPORTING`. Otherwise validates
// `config.database_directory` without creating it, verifies
// `config.handler_path` is an existing regular file, disables Crashpad's
// built-in automatic uploads, records `config.upload_consent` (or clears stale
// values when `std::nullopt`) as both the `upload_consent` annotation and
// `AEMU_UPLOAD_CONSENT`, and launches `crashpad_handler`. Once Crashpad startup
// is attempted, subsequent calls fail with `FailedPreconditionError` because
// retrying mutates process-global Crashpad handlers unsafely on Windows.
// Returns an error on failure for the caller to log (Crashpad's own logging is
// not shown on Windows).
absl::Status StartCrashHandler(const CrashHandlerConfig& config);

// Resolves `CrashHandlerConfig::FromEnv(process_type)` and calls
// `StartCrashHandler()`.
absl::Status StartCrashHandlerFromEnv(ProcessType process_type);

// Uploads eligible pending reports (when `upload_consent == Consent::ALWAYS`),
// settles ineligible/unreadable pending reports, deletes already-uploaded
// entries, and prunes expired reports while protecting `retain_session_ids`.
// Returns OK as a no-op when crash reporting is disabled via
// `ANDROID_EMU_ENABLE_CRASH_REPORTING`, and returns an error status if opening
// the database or querying reports fails. Opens `database_directory` without
// creating it and keeps Crashpad's built-in automatic uploads disabled.
//
// Under `Consent::ALWAYS`, pending report uploads run on detached background
// threads that retain a shared handle to the database.
absl::Status UploadCrashReports(const std::filesystem::path& database_directory,
                                Consent upload_consent,
                                const absl::flat_hash_set<std::string>& retain_session_ids = {});

// Opens an existing local Crashpad database directory in read-only mode (never
// creates the outermost directory or writes `settings.dat`) and returns local
// pending and completed minidump metadata keyed by `session_id` (preferring
// `kQemu` over `kLauncher`, breaking ties by newest `creation_time`).
//
// Call this before `UploadCrashReports()`, which deletes already-uploaded
// reports and prunes expired local reports.
//
// Note: Crashpad's underlying `CrashReportDatabase` still requires write access
// to the database directory for inner subdirectories, lock files, macOS xattr
// initialization, and Windows metadata locking.
absl::StatusOr<absl::flat_hash_map<std::string, CrashReportInfo>> GetCrashReportsBySession(
        const std::filesystem::path& database_directory);

// Resolves the local Crashpad database directory from
// `ANDROID_EMU_CRASH_REPORTING_DATABASE`, `<temp_directory>/emu-dev-crash-<ver>.db`
// when unset, or an empty path if both are empty.
std::filesystem::path ResolveDatabaseDirectory(const std::filesystem::path& temp_directory);

// Verifies that `database_path` is a non-empty, existing non-symlink directory
// without creating it, returning its absolute path.
absl::StatusOr<std::filesystem::path> CheckDatabaseDirectory(
        const std::filesystem::path& database_path);

// Reads key-value Crashpad annotations from a local minidump file.
absl::StatusOr<absl::flat_hash_map<std::string, std::string>> ReadMinidumpAnnotations(
        const std::filesystem::path& minidump_path);

namespace internal {

class CrashHandler {
  public:
    // Defined out-of-line so crashpad::CrashpadClient stays forward-declared.
    CrashHandler();
    virtual ~CrashHandler();

    CrashHandler(const CrashHandler&) = delete;
    CrashHandler& operator=(const CrashHandler&) = delete;

    bool Active() const;
    absl::Status Start(const CrashHandlerConfig& config);

  protected:
    virtual bool LaunchCrashpadHandler(crashpad::CrashpadClient& client,
                                       const std::filesystem::path& handler_path,
                                       const std::filesystem::path& database_path,
                                       const std::map<std::string, std::string>& annotations,
                                       std::vector<std::string> args);

  private:
    std::unique_ptr<crashpad::CrashpadClient> client_;
    bool handler_start_attempted_ = false;
};

absl::Status UploadCrashReportsFromDatabase(
        std::shared_ptr<crashpad::CrashReportDatabase> database,
        const std::filesystem::path& database_path, Consent upload_consent,
        const absl::flat_hash_set<std::string>& retain_session_ids = {});

}  // namespace internal

}  // namespace android::crashreport
