// Copyright 2015 The Android Open Source Project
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

#include "android/crashreport/crash_system.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "base/files/file_path.h"
#include "client/crash_report_database.h"
#include "client/crashpad_client.h"
#include "client/crashpad_info.h"
#include "client/prune_crash_reports.h"
#include "client/settings.h"
#include "handler/minidump_to_upload_parameters.h"
#include "snapshot/minidump/process_snapshot_minidump.h"
#include "util/file/file_reader.h"
#include "util/misc/metrics.h"
#include "util/misc/uuid.h"

// clang-format off
#include "emulator/crashreport/undef_crashpad_logging_macros.h"
// clang-format on

#include "absl/base/no_destructor.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

#include "android/base/system.h"
#include "android/crashreport/crash_reporter.h"
#include "android/crashreport/crash_uploader.h"
#include "android/process/process.h"
#include "android/status/status_macros.h"
#include "goldfish/file/file.h"
#include "goldfish/file/private_dir.h"
#include "goldfish/tools/aemu_version.h"

#ifdef _WIN32
#include <io.h>
#endif

using android::base::System;
using crashpad::CrashReportDatabase;

namespace android::crashreport {

namespace fs = std::filesystem;

#ifndef CRASHURL
#error "You must define CRASHURL to be the URL you want to upload crash reports to."
#endif
constexpr char kCrashUrl[] = CRASHURL;

namespace {

constexpr std::string_view kCrashpadDatabase = "emu-dev-crash-" VERSION ".db";

std::string_view ProcessTypeToString(ProcessType process_type) {
    switch (process_type) {
    case ProcessType::kLauncher:
        return "launcher";
    case ProcessType::kQemu:
        return "qemu";
    case ProcessType::kUnknown:
        return "";
    }
    return "";
}

ProcessType ParseProcessType(std::string_view value) {
    if (value == "launcher") {
        return ProcessType::kLauncher;
    }
    if (value == "qemu") {
        return ProcessType::kQemu;
    }
    return ProcessType::kUnknown;
}

// Wraps Crashpad's size-or-age BinaryPruneCondition while exempting
// `protected_uuids` (active sessions and in-flight uploads) without counting
// protected reports toward the size budget.
//
// Relies on `crashpad::PruneCrashReportDatabase` sorting candidate reports by
// `creation_time` descending (`prune_crash_reports.cc:49`) so stateful
// `DatabaseSizePruneCondition` keeps the newest reports up to `max_size_kb`
// and prunes older ones. `DatabaseSizePruneCondition` sits on the LHS of
// `BinaryPruneCondition::OR` (matching `PruneCondition::GetDefault()`) so its
// running byte total is updated before short-circuiting on age.
class RetainedReportsPruneCondition final : public crashpad::PruneCondition {
  public:
    RetainedReportsPruneCondition(int max_age_days, size_t max_size_kb,
                                  const absl::flat_hash_set<std::string>& protected_uuids)
            : size_or_age_condition_(crashpad::BinaryPruneCondition::OR,
                                     new crashpad::DatabaseSizePruneCondition(max_size_kb),
                                     new crashpad::AgePruneCondition(max_age_days))
            , protected_uuids_(protected_uuids) {}

    bool ShouldPruneReport(const CrashReportDatabase::Report& report) override {
        if (protected_uuids_.contains(report.uuid.ToString())) {
            return false;
        }
        return size_or_age_condition_.ShouldPruneReport(report);
    }

  private:
    crashpad::BinaryPruneCondition size_or_age_condition_;
    const absl::flat_hash_set<std::string>& protected_uuids_;
};

size_t PruneDatabaseWithProtectedUuids(CrashReportDatabase* db, int max_age_days,
                                       size_t max_size_kb,
                                       const absl::flat_hash_set<std::string>& protected_uuids) {
    RetainedReportsPruneCondition condition(max_age_days, max_size_kb, protected_uuids);
    return crashpad::PruneCrashReportDatabase(db, &condition);
}

fs::path LookupReportPath(CrashReportDatabase& db, const CrashReportDatabase::Report& fallback) {
    CrashReportDatabase::Report refreshed;
    if (db.LookUpCrashReport(fallback.uuid, &refreshed) == CrashReportDatabase::kNoError) {
        return fs::path(refreshed.file_path.value());
    }
    return fs::path(fallback.file_path.value());
}

struct OpenedDatabase {
    std::shared_ptr<CrashReportDatabase> database;
    fs::path path;
};

absl::StatusOr<OpenedDatabase> OpenDatabase(const fs::path& database_directory) {
    ASSIGN_OR_RETURN(fs::path database_path, CheckDatabaseDirectory(database_directory));
    auto database =
            std::shared_ptr<CrashReportDatabase>(CrashReportDatabase::InitializeWithoutCreating(
                    ::base::FilePath(database_path.native())));
    if (!database) {
        return absl::UnknownError(absl::StrCat(
                "Cannot open crash report database '", database_path.string(),
                "'. Check directory permissions and remove any stale database lock files."));
    }
    return OpenedDatabase{
        .database = std::move(database),
        .path = std::move(database_path),
    };
}

absl::Status DatabaseErrorToStatus(CrashReportDatabase::OperationStatus status,
                                   std::string_view operation, const fs::path& database_path) {
    switch (status) {
    case CrashReportDatabase::kNoError:
        return absl::OkStatus();
    case CrashReportDatabase::kReportNotFound:
        return absl::NotFoundError(absl::StrCat("Crash report database '", database_path.string(),
                                                "' failed during ", operation,
                                                ": report not found."));
    case CrashReportDatabase::kBusyError:
        return absl::UnavailableError(absl::StrCat("Crash report database '",
                                                   database_path.string(), "' is busy during ",
                                                   operation, "."));
    case CrashReportDatabase::kFileSystemError:
        return absl::InternalError(absl::StrCat("Filesystem error in crash report database '",
                                                database_path.string(), "' during ", operation,
                                                "."));
    case CrashReportDatabase::kDatabaseError:
        return absl::DataLossError(absl::StrCat("Metadata error in crash report database '",
                                                database_path.string(), "' during ", operation,
                                                "."));
    case CrashReportDatabase::kCannotRequestUpload:
        return absl::FailedPreconditionError(
                absl::StrCat("Crash report database '", database_path.string(),
                             "' rejected upload request during ", operation, "."));
    }
    return absl::UnknownError(absl::StrCat("Unexpected error (", static_cast<int>(status),
                                           ") in crash report database '", database_path.string(),
                                           "' during ", operation, "."));
}

// Keep CrashpadClient alive through process exit (including static destructors,
// atexit handlers, and ExitWithStudioFatalMessage()) so the Windows
// heap-corruption VEH stays registered without LIFO teardown.
internal::CrashHandler& ProcessCrashHandler() {
    static absl::NoDestructor<internal::CrashHandler> s_handler;
    return *s_handler;
}

void ProcessReport(std::shared_ptr<CrashReportDatabase> db,
                   const CrashReportDatabase::Report& report) {
    using namespace std::chrono_literals;
    static constexpr std::chrono::seconds kBackoff[] = {0s, 2s, 4s, 8s, 16s, 32s, 64s, 128s, 256s};
    auto status = UploadResult::kSuccess;
    CrashReportDatabase::Report updated_report;

    for (const auto delay : kBackoff) {
        std::this_thread::sleep_for(delay);
        db->LookUpCrashReport(report.uuid, &updated_report);
        LOG(INFO) << "Attempting to send crashreport " << updated_report.uuid.ToString() << " to "
                  << kCrashUrl;
        if (!updated_report.uploaded) {
            db->RequestUpload(report.uuid);
            status = ProcessPendingReport(db.get(), report);
        } else {
            status = UploadResult::kSuccess;
        }
        if (status != UploadResult::kRetry) {
            break;
        }
    }

    if (status == UploadResult::kSuccess) {
        if (db->LookUpCrashReport(report.uuid, &updated_report) ==
            CrashReportDatabase::OperationStatus::kNoError) {
            LOG(INFO) << "Report " << updated_report.uuid.ToString()
                      << " is available remotely as: " << updated_report.id;
        }
    } else if (status == UploadResult::kSkippedOptOut) {
        const fs::path local_path = LookupReportPath(*db, report);
        LOG(INFO) << "Skipped uploading crash report " << report.uuid.ToString() << " at '"
                  << local_path.string() << "': " << UploadResultToString(status)
                  << " (run 'crashreport --erase' to delete all local reports).";
    } else {
        const fs::path local_path = LookupReportPath(*db, report);
        const std::string_view next_step =
                status == UploadResult::kRetry
                        ? "Check network connectivity and retry with 'crashreport --upload', "
                          "or run 'crashreport --erase' to delete all local reports."
                        : "Inspect with 'crashreport --list' or run 'crashreport --erase' to "
                          "delete all local reports.";
        LOG(WARNING) << "Failed to upload crash report " << report.uuid.ToString() << " from '"
                     << local_path.string() << "' to " << kCrashUrl << ": "
                     << UploadResultToString(status) << ". " << next_step;
    }
}

}  // namespace

namespace internal {

CrashHandler::CrashHandler() = default;
CrashHandler::~CrashHandler() = default;

bool CrashHandler::Active() const {
    return client_ != nullptr;
}

bool CrashHandler::LaunchCrashpadHandler(crashpad::CrashpadClient& client,
                                         const fs::path& handler_path,
                                         const fs::path& database_path,
                                         const std::map<std::string, std::string>& annotations,
                                         std::vector<std::string> args) {
    return client.StartHandler(::base::FilePath(handler_path.native()),
                               ::base::FilePath(database_path.native()), ::base::FilePath(),
                               /*url=*/std::string(), annotations, std::move(args), true, false);
}

absl::Status CrashHandler::Start(const CrashHandlerConfig& config) {
    if (client_ != nullptr) {
        return absl::FailedPreconditionError("Crash handler is already started.");
    }
    if (handler_start_attempted_) {
        return absl::FailedPreconditionError(
                "Crash handler startup already failed; retrying is unsafe because Crashpad "
                "mutates process-global handlers.");
    }

    if (!System::Get()->GetEnableCrashReporting()) {
        LOG(INFO) << "Crash reporting is disabled, not reporting crashes.";
        return absl::OkStatus();
    }

    ASSIGN_OR_RETURN(OpenedDatabase opened, OpenDatabase(config.database_directory));
    if (config.handler_path.empty()) {
        return absl::NotFoundError(absl::StrCat(
                "Crash handler not found. Pass CrashHandlerConfig::handler_path or set ",
                kCrashpadHandlerEnvVar, " to the crashpad_handler executable."));
    }
    if (!android::base::file::is_file(config.handler_path)) {
        return absl::NotFoundError(
                absl::StrCat("Crash handler '", config.handler_path.string(),
                             "' does not exist or is not a file. Verify that the crashpad_handler "
                             "executable is installed or set ",
                             kCrashpadHandlerEnvVar, "."));
    }

    if (opened.database->GetSettings()) {
        opened.database->GetSettings()->SetUploadsEnabled(false);
    }
    const std::string_view consent_str = config.upload_consent.has_value()
                                                 ? ConsentToString(*config.upload_consent)
                                                 : std::string_view{};
    CrashReporter::Get().SetAnnotation(kUploadConsentAnnotation, consent_str);
    System::Get()->EnvSet(std::string(kUploadConsentEnvVar), std::string(consent_str));
    VLOG(1) << "Using database: " << opened.path.string();

    auto annotations = std::map<std::string, std::string>{
        {"prod", "AndroidEmulator"},
        {"ver", std::string(goldfish::version::GetEmulatorFullVersion())}};
    if (const std::string_view process_type = ProcessTypeToString(config.process_type);
        !process_type.empty()) {
        annotations.emplace(std::string(kAnnotationProcessType), std::string(process_type));
    }
    if (!config.session_id.empty()) {
        annotations.emplace(std::string(kAnnotationSessionId), config.session_id);
    }

    VLOG(1) << "Starting crashpad-handler: " << config.handler_path.string();
    // Pass --no-periodic-tasks so child handlers do not run Crashpad's
    // 128 MiB / 365-day background PruneCrashReportThread alongside
    // UploadCrashReports()'s 64 MiB / 7-day pruner.
    std::vector<std::string> args = {"--no-rate-limit", "--no-periodic-tasks"};
#ifdef __APPLE__
    args.emplace_back(absl::StrCat("--monitor-pid=", System::Get()->GetCurrentProcessPid()));
#endif
    // Disable indirectly referenced memory capture on Windows to prevent minidump bloat.
    // This avoids scanning thread stacks for pointers and capturing arbitrary memory pages,
    // significantly reducing disk I/O and upload payload sizes.
    crashpad::CrashpadInfo* crashpad_info = crashpad::CrashpadInfo::GetCrashpadInfo();
    if (crashpad_info) {
        crashpad_info->set_gather_indirectly_referenced_memory(crashpad::TriState::kDisabled, 0);
    }
    // No upload URL, so crashpad_handler never uploads on its own: reports only leave
    // through ProcessPendingReport(), which scrubs PII and honors upload_consent.
    handler_start_attempted_ = true;
    auto client = std::make_unique<crashpad::CrashpadClient>();
    const bool active = LaunchCrashpadHandler(*client, config.handler_path, opened.path,
                                              annotations, std::move(args));

    VLOG(1) << "Status of handler: " << (active ? "active" : "inactive");
    // StartHandler() does not say why it failed.
    if (!active) {
        return absl::UnknownError(absl::StrCat(
                "crashpad_handler '", config.handler_path.string(),
                "' did not start for crash report database '", opened.path.string(),
                "'. Verify that the executable exists, has execute permissions, and its "
                "dependencies can be resolved."));
    }

    client_ = std::move(client);
    return absl::OkStatus();
}

absl::Status UploadCrashReportsFromDatabase(
        std::shared_ptr<CrashReportDatabase> database, const fs::path& database_path,
        Consent consent, const absl::flat_hash_set<std::string>& retain_session_ids) {
    CHECK(database != nullptr);
    if (!System::Get()->GetEnableCrashReporting()) {
        LOG(INFO) << "Crash reporting is disabled, not uploading crash reports.";
        return absl::OkStatus();
    }

    LOG(INFO) << "Storing crashdata in: " << database_path.string() << ", detection is "
              << (ProcessCrashHandler().Active() ? "enabled" : "disabled")
              << " for process: " << base::Process::Me()->pid();
    if (consent == Consent::ALWAYS) {
        LOG(INFO) << "Crash reports will be uploaded to: " << kCrashUrl;
    }

    std::vector<crashpad::UUID> to_remove;
    absl::flat_hash_set<std::string> protected_uuids;

    std::vector<CrashReportDatabase::Report> completed_reports;
    if (const CrashReportDatabase::OperationStatus status =
                database->GetCompletedReports(&completed_reports);
        status != CrashReportDatabase::kNoError) {
        return DatabaseErrorToStatus(status, "GetCompletedReports", database_path);
    }
    for (const auto& report : completed_reports) {
        if (report.uploaded) {
            to_remove.push_back(report.uuid);
            continue;
        }
        if (!retain_session_ids.empty()) {
            const auto params = ReadMinidumpAnnotations(fs::path(report.file_path.value()));
            if (params.ok()) {
                if (const auto it = params->find(kAnnotationSessionId);
                    it != params->end() && retain_session_ids.contains(it->second)) {
                    protected_uuids.insert(report.uuid.ToString());
                }
            }
        }
    }

    std::vector<CrashReportDatabase::Report> pending_reports;
    if (const CrashReportDatabase::OperationStatus status =
                database->GetPendingReports(&pending_reports);
        status != CrashReportDatabase::kNoError) {
        return DatabaseErrorToStatus(status, "GetPendingReports", database_path);
    }
    for (const auto& report : pending_reports) {
        const fs::path minidump_path(report.file_path.value());
        const auto params = ReadMinidumpAnnotations(minidump_path);
        if (!params.ok()) {
            database->SkipReportUpload(
                    report.uuid, crashpad::Metrics::CrashSkippedReason::kPrepareForUploadFailed);
            const fs::path local_path = LookupReportPath(*database, report);
            LOG(WARNING) << "Cannot read annotations from crash report " << report.uuid.ToString()
                         << " at '" << local_path.string() << "': " << params.status()
                         << ". Keeping local dump without uploading (run "
                            "'crashreport --erase' to delete all local reports).";
            continue;
        }

        if (!retain_session_ids.empty()) {
            if (const auto it = params->find(kAnnotationSessionId);
                it != params->end() && retain_session_ids.contains(it->second)) {
                protected_uuids.insert(report.uuid.ToString());
                continue;
            }
        }

        if (!IsUploadEligible(*params)) {
            const auto tag_it = params->find(std::string(kUploadConsentAnnotation));
            const std::string_view tag =
                    tag_it == params->end() ? "<missing>" : std::string_view(tag_it->second);
            database->SkipReportUpload(report.uuid,
                                       crashpad::Metrics::CrashSkippedReason::kUploadsDisabled);
            const fs::path local_path = LookupReportPath(*database, report);
            LOG(INFO) << "Retaining crash report " << report.uuid.ToString() << " locally at '"
                      << local_path.string() << "' without uploading (upload_consent='" << tag
                      << "'; retained up to " << kMaxCrashReportAgeDays << " days / "
                      << kMaxCrashDatabaseSizeMiB
                      << " MiB; run 'crashreport --erase' to delete all local reports).";
            continue;
        }

        switch (consent) {
        case Consent::ALWAYS: {
            protected_uuids.insert(report.uuid.ToString());
            std::shared_ptr<CrashReportDatabase> db = database;
            std::thread upload(
                    [db = std::move(db), report]() { ProcessReport(std::move(db), report); });
            upload.detach();
            break;
        }
        case Consent::NEVER:
            LOG(INFO) << "Upload consent is disabled; retaining crash report "
                      << report.uuid.ToString() << " locally at '" << minidump_path.string()
                      << "' without uploading (retained up to " << kMaxCrashReportAgeDays
                      << " days / " << kMaxCrashDatabaseSizeMiB
                      << " MiB; run 'crashreport --erase' to delete all local reports).";
            break;
        case Consent::ASK:
            LOG(INFO) << "Deferring crash report " << report.uuid.ToString() << " at '"
                      << minidump_path.string()
                      << "' until upload consent is configured (retained up to "
                      << kMaxCrashReportAgeDays << " days / " << kMaxCrashDatabaseSizeMiB
                      << " MiB; run 'crashreport --upload' to upload manually or "
                         "'crashreport --erase' to delete all local reports).";
            break;
        }
    }

    for (const auto& report : to_remove) {
        database->DeleteReport(report);
    }

    if (const size_t pruned =
                PruneDatabaseWithProtectedUuids(database.get(), kMaxCrashReportAgeDays,
                                                kMaxCrashDatabaseSizeMiB * 1024U, protected_uuids);
        pruned > 0) {
        LOG(INFO) << "Pruned " << pruned
                  << " local crash report(s) exceeding retention limits (max age: "
                  << kMaxCrashReportAgeDays
                  << " days, max database size: " << kMaxCrashDatabaseSizeMiB << " MiB) from "
                  << database_path.string();
    }
    return absl::OkStatus();
}

}  // namespace internal

std::string_view ConsentToString(Consent consent) {
    switch (consent) {
    case Consent::ALWAYS:
        return "always";
    case Consent::ASK:
        return "ask";
    case Consent::NEVER:
        return "never";
    }
    return "ask";
}

std::optional<Consent> ParseConsent(std::string_view value) {
    if (absl::EqualsIgnoreCase(value, "always")) {
        return Consent::ALWAYS;
    }
    if (absl::EqualsIgnoreCase(value, "ask")) {
        return Consent::ASK;
    }
    if (absl::EqualsIgnoreCase(value, "never")) {
        return Consent::NEVER;
    }
    return std::nullopt;
}

absl::StatusOr<CrashHandlerConfig> CrashHandlerConfig::FromEnv(ProcessType process_type) {
    auto* sys = System::Get();
    const std::string database_directory = sys->EnvGet(kCrashDatabaseEnvVar);
    if (database_directory.empty() && sys->GetEnableCrashReporting()) {
        return absl::FailedPreconditionError(absl::StrCat(
                kCrashDatabaseEnvVar, " is not set; cannot initialize child crash reporting. Set ",
                kCrashDatabaseEnvVar, " to an existing crash report database directory."));
    }
    std::optional<Consent> upload_consent;
    if (const std::string raw_consent = sys->EnvGet(kUploadConsentEnvVar); !raw_consent.empty()) {
        upload_consent = ParseConsent(raw_consent);
        if (!upload_consent.has_value()) {
            LOG(WARNING) << "Invalid " << kUploadConsentEnvVar << " value '" << raw_consent
                         << "' (expected 'always', 'ask', or 'never'); leaving minidump "
                            "upload_consent unset so automatic uploads fail closed.";
        }
    }
    return CrashHandlerConfig{
        .database_directory = database_directory,
        .handler_path = sys->EnvGet(kCrashpadHandlerEnvVar),
        .process_type = process_type,
        .session_id = sys->EnvGet(kMetricsSessionIdEnvVar),
        .upload_consent = upload_consent,
    };
}

absl::Status StartCrashHandler(const CrashHandlerConfig& config) {
    return ProcessCrashHandler().Start(config);
}

absl::Status StartCrashHandlerFromEnv(ProcessType process_type) {
    ASSIGN_OR_RETURN(CrashHandlerConfig config, CrashHandlerConfig::FromEnv(process_type));
    return StartCrashHandler(config);
}

absl::Status UploadCrashReports(const fs::path& database_directory, Consent upload_consent,
                                const absl::flat_hash_set<std::string>& retain_session_ids) {
    if (!System::Get()->GetEnableCrashReporting()) {
        LOG(INFO) << "Crash reporting is disabled, not uploading crash reports.";
        return absl::OkStatus();
    }
    ASSIGN_OR_RETURN(OpenedDatabase opened, OpenDatabase(database_directory));
    if (opened.database->GetSettings()) {
        opened.database->GetSettings()->SetUploadsEnabled(false);
    }
    return internal::UploadCrashReportsFromDatabase(std::move(opened.database), opened.path,
                                                    upload_consent, retain_session_ids);
}

absl::StatusOr<absl::flat_hash_map<std::string, CrashReportInfo>> GetCrashReportsBySession(
        const fs::path& database_directory) {
    ASSIGN_OR_RETURN(OpenedDatabase opened, OpenDatabase(database_directory));
    VLOG(1) << "Reading crash reports (read-only): " << opened.path.string();

    std::vector<CrashReportDatabase::Report> reports;
    if (const CrashReportDatabase::OperationStatus status =
                opened.database->GetCompletedReports(&reports);
        status != CrashReportDatabase::kNoError) {
        return DatabaseErrorToStatus(status, "GetCompletedReports", opened.path);
    }
    std::vector<CrashReportDatabase::Report> pending_reports;
    if (const CrashReportDatabase::OperationStatus status =
                opened.database->GetPendingReports(&pending_reports);
        status != CrashReportDatabase::kNoError) {
        return DatabaseErrorToStatus(status, "GetPendingReports", opened.path);
    }
    reports.insert(reports.end(), std::make_move_iterator(pending_reports.begin()),
                   std::make_move_iterator(pending_reports.end()));

    // Rank reports to prioritize crashes from the "qemu" process.
    // If there is a tie (both are "qemu" or both are not),
    // fall back to keeping the most recently created report.
    const auto rank = [](const CrashReportInfo& r) {
        return std::pair{r.process_type == ProcessType::kQemu, r.creation_time};
    };

    absl::flat_hash_map<std::string, CrashReportInfo> by_session;
    for (const auto& report : reports) {
        const fs::path minidump_path(report.file_path.value());
        auto params = ReadMinidumpAnnotations(minidump_path);
        if (!params.ok()) {
            LOG(WARNING) << "Skipping unreadable minidump: " << params.status();
            continue;
        }
        const auto session_it = params->find(kAnnotationSessionId);
        if (session_it == params->end() || session_it->second.empty()) {
            continue;
        }

        std::string session_id = std::move(session_it->second);
        CrashReportInfo info{
            .uuid = report.uuid.ToString(),
            .creation_time = report.creation_time,
            .minidump_path = minidump_path,
        };
        if (const auto proc_it = params->find(kAnnotationProcessType); proc_it != params->end()) {
            info.process_type = ParseProcessType(proc_it->second);
        }

        const auto [where, inserted] = by_session.insert({std::move(session_id), {}});
        if (inserted || (rank(info) >= rank(where->second))) {
            where->second = std::move(info);
        }
    }
    return by_session;
}

fs::path ResolveDatabaseDirectory(const fs::path& temp_directory) {
    if (std::string database_directory = System::Get()->EnvGet(kCrashDatabaseEnvVar);
        !database_directory.empty()) {
        return fs::path(std::move(database_directory));
    }
    if (temp_directory.empty()) {
        return {};
    }
    return temp_directory / kCrashpadDatabase;
}

absl::StatusOr<fs::path> CheckDatabaseDirectory(const fs::path& database_path) {
    namespace file = android::base::file;
    if (database_path.empty()) {
        return absl::InvalidArgumentError(absl::StrCat(
                "Crash report database directory is empty. Pass a valid database directory or set ",
                kCrashDatabaseEnvVar, "."));
    }
    const fs::path clean_input = file::StripTrailingSeparators(database_path);
    auto absolute_path = file::make_absolute(clean_input);
    if (!absolute_path.ok()) {
        return absl::Status(
                absolute_path.status().code(),
                absl::StrCat("Cannot resolve crash report database path '", database_path.string(),
                             "': ", absolute_path.status().message()));
    }
    const fs::path clean_abs = file::StripTrailingSeparators(*absolute_path);
    if (file::is_link(clean_input) || file::is_link(clean_abs)) {
        return absl::FailedPreconditionError(
                absl::StrCat("Refusing to use symlink '", clean_abs.string(),
                             "' as crash report database directory. Remove the symlink or set ",
                             kCrashDatabaseEnvVar, " to a private directory."));
    }
    if (!file::exists(clean_abs)) {
        return absl::NotFoundError(
                absl::StrCat("Crash report database directory '", clean_abs.string(),
                             "' does not exist. Ensure the host entrypoint created it or set ",
                             kCrashDatabaseEnvVar, " to an existing directory."));
    }
    if (!file::is_dir(clean_abs)) {
        return absl::FailedPreconditionError(
                absl::StrCat("Crash report database path '", clean_abs.string(),
                             "' exists but is not a directory. Remove it or set ",
                             kCrashDatabaseEnvVar, " to a directory."));
    }
    return clean_abs;
}

absl::StatusOr<absl::flat_hash_map<std::string, std::string>> ReadMinidumpAnnotations(
        const fs::path& minidump_path) {
    crashpad::FileReader reader;
    if (!reader.Open(::base::FilePath(minidump_path.native()))) {
        return absl::NotFoundError(
                absl::StrCat("Cannot open minidump file '", minidump_path.string(), "'."));
    }
    crashpad::ProcessSnapshotMinidump snapshot;
    if (!snapshot.Initialize(&reader)) {
        return absl::DataLossError(
                absl::StrCat("Cannot parse minidump file '", minidump_path.string(), "'."));
    }
    auto params = crashpad::BreakpadHTTPFormParametersFromMinidump(&snapshot);
    return absl::flat_hash_map<std::string, std::string>(std::make_move_iterator(params.begin()),
                                                         std::make_move_iterator(params.end()));
}

}  // namespace android::crashreport
