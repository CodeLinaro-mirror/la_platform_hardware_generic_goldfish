// Copyright (C) 2026 The Android Open Source Project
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

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "android/crashreport/crash_uploader.h"
#include "base/files/file_path.h"
#include "client/crash_report_database.h"
#include "client/settings.h"
#include "emulator/crashreport/minidump_test_helpers.h"
#include "util/file/file_writer.h"
#include "util/misc/uuid.h"

// clang-format off
#include "emulator/crashreport/undef_crashpad_logging_macros.h"
// clang-format on

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/crashreport/crash_reporter.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/file/file.h"
#include "goldfish/file/private_dir.h"

namespace android::crashreport {
namespace {

namespace file = android::base::file;
namespace fs = std::filesystem;
using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::android::base::TestSystem;
using ::android::base::TestTempDir;
using ::testing::_;
using ::testing::AllOf;
using ::testing::HasSubstr;

class DisabledCrashReportingSystem : public TestSystem {
  public:
    DisabledCrashReportingSystem() : TestSystem("") {}
    bool GetEnableCrashReporting() const override { return false; }
};

class FakeCrashHandler final : public internal::CrashHandler {
  public:
    using LaunchFn = std::function<bool(crashpad::CrashpadClient& client,
                                        const fs::path& handler_path, const fs::path& database_path,
                                        const std::map<std::string, std::string>& annotations,
                                        std::vector<std::string> args)>;

    // Defaults to returning false so tests never invoke real CrashpadClient::StartHandler().
    explicit FakeCrashHandler(LaunchFn launch_fn = {}) : launch_fn_(std::move(launch_fn)) {}

  protected:
    bool LaunchCrashpadHandler(crashpad::CrashpadClient& client, const fs::path& handler_path,
                               const fs::path& database_path,
                               const std::map<std::string, std::string>& annotations,
                               std::vector<std::string> args) override {
        if (!launch_fn_) {
            return false;
        }
        return launch_fn_(client, handler_path, database_path, annotations, std::move(args));
    }

  private:
    LaunchFn launch_fn_;
};

fs::path TestDbDir(const TestTempDir& temp_dir) {
    if (android::base::System::IsUtf8CodePage()) {
        return temp_dir.Path() / fs::path(std::u8string_view(u8"测试_🚀_é")) / "crash.db";
    }
    return temp_dir.Path() / "db" / "crash.db";
}

TEST(CrashSystemTest, CheckDatabaseDirectoryAcceptsExistingNonAsciiDirectory) {
    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    TestTempDir temp_dir("crash_system_test");
    const fs::path database_path = temp_dir.Path() / "täst_中文_🚀" / "crash-report.db";
    ASSERT_OK(file::EnsurePrivateDir(database_path));

    ASSERT_OK_AND_ASSIGN(fs::path checked, CheckDatabaseDirectory(database_path));
    EXPECT_TRUE(checked.is_absolute());
    EXPECT_TRUE(file::is_dir(checked));
}

TEST(CrashSystemTest, CheckDatabaseDirectoryRejectsEmptyOrMissingPathWithoutCreating) {
    TestTempDir temp_dir("crash_system_test");
    EXPECT_THAT(CheckDatabaseDirectory(fs::path{}),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(kCrashDatabaseEnvVar)));

    const fs::path missing_path = temp_dir.Path() / "missing_parent" / "crash-report.db";
    EXPECT_THAT(CheckDatabaseDirectory(missing_path),
                StatusIs(absl::StatusCode::kNotFound,
                         AllOf(HasSubstr(missing_path.string()), HasSubstr("does not exist"))));
    EXPECT_FALSE(file::exists(missing_path));
    EXPECT_FALSE(file::exists(missing_path.parent_path()));
}

TEST(CrashSystemTest, CheckDatabaseDirectoryRejectsRegularFile) {
    TestTempDir temp_dir("crash_system_test");
    const fs::path database_path = temp_dir.Path() / "crash-report.db";
    ASSERT_TRUE(temp_dir.MakeSubFile("crash-report.db"));

    EXPECT_THAT(CheckDatabaseDirectory(database_path),
                StatusIs(absl::StatusCode::kFailedPrecondition,
                         AllOf(HasSubstr(database_path.string()),
                               HasSubstr("exists but is not a directory"))));
    EXPECT_TRUE(file::is_file(database_path));
}

TEST(CrashSystemTest, CheckDatabaseDirectoryRejectsSymlink) {
    TestTempDir temp_dir("crash_system_symlink");
    const fs::path real_dir = temp_dir.Path() / "real_db";
    const fs::path link_dir = temp_dir.Path() / "link_db";
    ASSERT_OK(file::EnsurePrivateDir(real_dir));
    std::error_code ec;
    fs::create_directory_symlink(real_dir, link_dir, ec);
    if (ec) {
        GTEST_SKIP() << "Cannot create directory symlink: " << ec.message();
    }

    EXPECT_THAT(CheckDatabaseDirectory(link_dir),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
    EXPECT_THAT(CheckDatabaseDirectory(link_dir / ""),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
    EXPECT_THAT(CheckDatabaseDirectory(link_dir / "."),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
}

TEST(CrashSystemTest, ResolveDatabaseDirectoryHonorsEnvAndEmptyTempDir) {
    TestSystem sys("");
    EXPECT_TRUE(ResolveDatabaseDirectory(fs::path{}).empty());

    const fs::path ascii_temp = fs::path("/tmp/custom_tmp");
    const fs::path ascii_resolved = ResolveDatabaseDirectory(ascii_temp);
    EXPECT_EQ(ascii_resolved.parent_path(), ascii_temp);
    EXPECT_THAT(ascii_resolved.filename().string(), ::testing::StartsWith("emu-dev-crash-"));

    sys.EnvSet(std::string(kCrashDatabaseEnvVar), "/explicit/crash.db");
    EXPECT_EQ(ResolveDatabaseDirectory(ascii_temp), fs::path("/explicit/crash.db"));
    sys.EnvSet(std::string(kCrashDatabaseEnvVar), "");

    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    const fs::path utf8_temp = fs::path("/tmp") / "täst_中文_🚀";
    const fs::path utf8_resolved = ResolveDatabaseDirectory(utf8_temp);
    EXPECT_EQ(utf8_resolved.parent_path(), utf8_temp);
    EXPECT_THAT(utf8_resolved.filename().string(), ::testing::StartsWith("emu-dev-crash-"));
}

TEST(CrashSystemTest, CrashHandlerConfigFromEnvAllowsUnsetDatabaseWhenCrashReportingDisabled) {
    DisabledCrashReportingSystem sys;
    ASSERT_OK_AND_ASSIGN(const CrashHandlerConfig config,
                         CrashHandlerConfig::FromEnv(ProcessType::kQemu));
    EXPECT_TRUE(config.database_directory.empty());
    EXPECT_EQ(config.process_type, ProcessType::kQemu);
}

TEST(CrashSystemTest, CrashHandlerConfigFromEnvRequiresDatabaseEnvVarAndWarnsOnInvalidConsent) {
    TestSystem sys("");
    const fs::path ascii_or_latin_handler = fs::path("/sdk/Télévision/crashpad_handler");
    const fs::path ascii_or_latin_db = fs::path("/tmp/Télévision/crash.db");
    sys.EnvSet(std::string(kCrashpadHandlerEnvVar), ascii_or_latin_handler.string());
    EXPECT_THAT(CrashHandlerConfig::FromEnv(ProcessType::kQemu),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr(kCrashDatabaseEnvVar)));

    sys.EnvSet(std::string(kCrashDatabaseEnvVar), ascii_or_latin_db.string());
    sys.EnvSet(std::string(kMetricsSessionIdEnvVar), "11111111-2222-3333-4444-555555555555");

    {
        absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(mock_log, Log(absl::LogSeverity::kWarning, _, _)).Times(0);
        mock_log.StartCapturingLogs();

        ASSERT_OK_AND_ASSIGN(const CrashHandlerConfig config,
                             CrashHandlerConfig::FromEnv(ProcessType::kQemu));
        EXPECT_EQ(config.handler_path, ascii_or_latin_handler);
        EXPECT_EQ(config.database_directory, ascii_or_latin_db);
        EXPECT_EQ(config.process_type, ProcessType::kQemu);
        EXPECT_EQ(config.session_id, "11111111-2222-3333-4444-555555555555");
        EXPECT_EQ(config.upload_consent, std::nullopt);
    }

    sys.EnvSet(std::string(kUploadConsentEnvVar), "NEVER");
    ASSERT_OK_AND_ASSIGN(CrashHandlerConfig never_cfg,
                         CrashHandlerConfig::FromEnv(ProcessType::kQemu));
    EXPECT_EQ(never_cfg.upload_consent, Consent::NEVER);
    sys.EnvSet(std::string(kUploadConsentEnvVar), "always");
    ASSERT_OK_AND_ASSIGN(CrashHandlerConfig always_cfg,
                         CrashHandlerConfig::FromEnv(ProcessType::kQemu));
    EXPECT_EQ(always_cfg.upload_consent, Consent::ALWAYS);
    sys.EnvSet(std::string(kUploadConsentEnvVar), "Ask");
    ASSERT_OK_AND_ASSIGN(CrashHandlerConfig ask_cfg,
                         CrashHandlerConfig::FromEnv(ProcessType::kQemu));
    EXPECT_EQ(ask_cfg.upload_consent, Consent::ASK);

    // Garbled AEMU_UPLOAD_CONSENT logs a warning and returns std::nullopt (failing closed).
    sys.EnvSet(std::string(kUploadConsentEnvVar), "bogus_consent");
    {
        absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(mock_log, Log(absl::LogSeverity::kWarning, _,
                                  AllOf(HasSubstr(kUploadConsentEnvVar), HasSubstr("bogus_consent"),
                                        HasSubstr("'always', 'ask', or 'never'"))))
                .Times(1);
        mock_log.StartCapturingLogs();
        ASSERT_OK_AND_ASSIGN(CrashHandlerConfig bogus_cfg,
                             CrashHandlerConfig::FromEnv(ProcessType::kQemu));
        EXPECT_EQ(bogus_cfg.upload_consent, std::nullopt);
    }

    // Some Windows CI bots still run Windows Server 2019 (build 10.0.17763),
    // which ignores <activeCodePage>UTF-8</activeCodePage> and falls back to
    // CP1252 where wide CJK/emoji paths cannot convert via path::string().
    if (android::base::System::IsUtf8CodePage()) {
        const fs::path utf8_handler =
                fs::path("/sdk") / fs::path(std::u8string_view(u8"测试_🚀_é")) / "crashpad_handler";
        const fs::path utf8_db =
                fs::path("/tmp") / fs::path(std::u8string_view(u8"测试_🚀_é")) / "crash.db";
        sys.EnvSet(std::string(kCrashpadHandlerEnvVar), utf8_handler.string());
        sys.EnvSet(std::string(kCrashDatabaseEnvVar), utf8_db.string());
        sys.EnvSet(std::string(kUploadConsentEnvVar), "always");

        ASSERT_OK_AND_ASSIGN(const CrashHandlerConfig config,
                             CrashHandlerConfig::FromEnv(ProcessType::kQemu));
        EXPECT_EQ(config.handler_path, utf8_handler);
        EXPECT_EQ(config.database_directory, utf8_db);
        EXPECT_EQ(config.upload_consent, Consent::ALWAYS);
    }
}

TEST(CrashSystemTest, OperationsRejectMissingDatabaseWithoutCreating) {
    TestSystem sys("");
    TestTempDir temp_dir("crash_system_create_missing");
    const fs::path missing_db = temp_dir.Path() / "missing_dir" / "crash.db";
    ASSERT_TRUE(temp_dir.MakeSubFile("fake_handler"));
    const fs::path fake_handler = temp_dir.Path() / "fake_handler";

    EXPECT_THAT(GetCrashReportsBySession(missing_db),
                StatusIs(absl::StatusCode::kNotFound, HasSubstr(missing_db.string())));
    EXPECT_THAT(UploadCrashReports(missing_db, Consent::ALWAYS),
                StatusIs(absl::StatusCode::kNotFound, HasSubstr(missing_db.string())));

    FakeCrashHandler handler;
    EXPECT_THAT(handler.Start({
                    .database_directory = missing_db,
                    .handler_path = fake_handler,
                    .process_type = ProcessType::kLauncher,
                    .upload_consent = Consent::ALWAYS,
                }),
                StatusIs(absl::StatusCode::kNotFound, HasSubstr(missing_db.string())));
    EXPECT_FALSE(handler.Active());
    EXPECT_FALSE(file::exists(missing_db));
    EXPECT_FALSE(file::exists(missing_db.parent_path()));
    EXPECT_TRUE(sys.EnvGet(kUploadConsentEnvVar).empty());
}

TEST(CrashSystemTest, GetCrashReportsBySessionPreservesSettingsWhileWriteOpsDisableAutoUploads) {
    TestTempDir temp_dir("crash_system_ro");
    const fs::path db_dir = TestDbDir(temp_dir);
    ASSERT_OK(file::EnsurePrivateDir(db_dir));

    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        testing::AddReportBytesToDatabase(
                db.get(),
                testing::BuildTestMinidumpBytes({{std::string(kAnnotationSessionId), "ro-session"},
                                                 {std::string(kAnnotationProcessType), "qemu"}},
                                                {}));
    }

    ASSERT_OK_AND_ASSIGN(const auto reports, GetCrashReportsBySession(db_dir));
    EXPECT_FALSE(file::exists(db_dir / "settings.dat"));
    ASSERT_TRUE(reports.contains("ro-session"));
    EXPECT_EQ(reports.at("ro-session").process_type, ProcessType::kQemu);

    // Pre-existing settings.dat (uploads_enabled=true) is left untouched by
    // GetCrashReportsBySession(), whereas StartCrashHandler() and UploadCrashReports()
    // disable built-in automatic uploads.
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        ASSERT_NE(db->GetSettings(), nullptr);
        ASSERT_TRUE(db->GetSettings()->SetUploadsEnabled(true));
    }

    ASSERT_OK_AND_ASSIGN(const auto reports_again, GetCrashReportsBySession(db_dir));
    EXPECT_TRUE(reports_again.contains("ro-session"));
    {
        auto reader = crashpad::CrashReportDatabase::GetSettingsReaderForDatabasePath(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(reader, nullptr);
        bool uploads_enabled = false;
        ASSERT_TRUE(reader->GetUploadsEnabled(&uploads_enabled));
        EXPECT_TRUE(uploads_enabled);
    }

    TestSystem sys("");
    ASSERT_TRUE(temp_dir.MakeSubFile("fake_handler"));
    const fs::path fake_handler = temp_dir.Path() / "fake_handler";
    FakeCrashHandler handler([](crashpad::CrashpadClient&, const fs::path&, const fs::path&,
                                const std::map<std::string, std::string>&,
                                std::vector<std::string>) { return true; });
    ASSERT_OK(handler.Start({
        .database_directory = db_dir,
        .handler_path = fake_handler,
        .process_type = ProcessType::kLauncher,
        .upload_consent = Consent::NEVER,
    }));
    {
        auto reader = crashpad::CrashReportDatabase::GetSettingsReaderForDatabasePath(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(reader, nullptr);
        bool uploads_enabled = true;
        ASSERT_TRUE(reader->GetUploadsEnabled(&uploads_enabled));
        EXPECT_FALSE(uploads_enabled);
    }

    // Re-enable built-in uploads and confirm UploadCrashReports() also disables them.
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        ASSERT_NE(db->GetSettings(), nullptr);
        ASSERT_TRUE(db->GetSettings()->SetUploadsEnabled(true));
    }
    ASSERT_OK(UploadCrashReports(db_dir, Consent::NEVER));
    {
        auto reader = crashpad::CrashReportDatabase::GetSettingsReaderForDatabasePath(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(reader, nullptr);
        bool uploads_enabled = true;
        ASSERT_TRUE(reader->GetUploadsEnabled(&uploads_enabled));
        EXPECT_FALSE(uploads_enabled);
    }
}

TEST(CrashSystemTest, StartHandlerReturnsNotFoundWhenHandlerPathIsEmptyOrMissing) {
    TestSystem sys("");
    TestTempDir temp_dir("crash_system_empty_handler");
    const fs::path db_dir = temp_dir.Path() / "crash.db";
    ASSERT_OK(file::EnsurePrivateDir(db_dir));

    FakeCrashHandler handler;
    EXPECT_FALSE(handler.Active());

    EXPECT_THAT(handler.Start({
                    .database_directory = db_dir,
                    .process_type = ProcessType::kLauncher,
                    .upload_consent = Consent::NEVER,
                }),
                StatusIs(absl::StatusCode::kNotFound, HasSubstr(kCrashpadHandlerEnvVar)));
    EXPECT_FALSE(handler.Active());

    const fs::path missing_handler = temp_dir.Path() / "nonexistent_crashpad_handler";
    EXPECT_THAT(handler.Start({
                    .database_directory = db_dir,
                    .handler_path = missing_handler,
                    .process_type = ProcessType::kLauncher,
                    .upload_consent = Consent::NEVER,
                }),
                StatusIs(absl::StatusCode::kNotFound, HasSubstr(missing_handler.string())));
    EXPECT_FALSE(handler.Active());

    // Passing a directory covers the non-regular-file half of file::is_file().
    EXPECT_THAT(handler.Start({
                    .database_directory = db_dir,
                    .handler_path = db_dir,
                    .process_type = ProcessType::kLauncher,
                    .upload_consent = Consent::NEVER,
                }),
                StatusIs(absl::StatusCode::kNotFound, HasSubstr(db_dir.string())));
    EXPECT_FALSE(handler.Active());
    EXPECT_FALSE(file::exists(db_dir / "settings.dat"));
    EXPECT_TRUE(sys.EnvGet(kUploadConsentEnvVar).empty());
}

TEST(CrashSystemTest, ReadMinidumpAnnotationsReturnsErrorOnMissingOrInvalidFile) {
    TestTempDir temp_dir("crash_system_minidump_test");
    const fs::path missing_file = temp_dir.Path() / "missing.dmp";
    EXPECT_THAT(ReadMinidumpAnnotations(missing_file),
                StatusIs(absl::StatusCode::kNotFound, HasSubstr(missing_file.string())));

    ASSERT_TRUE(temp_dir.MakeSubFile("corrupt.dmp"));
    const fs::path corrupt_file = temp_dir.Path() / "corrupt.dmp";
    EXPECT_THAT(ReadMinidumpAnnotations(corrupt_file),
                StatusIs(absl::StatusCode::kDataLoss, HasSubstr(corrupt_file.string())));
}

TEST(CrashSystemTest, StartHandlerAndUploadNoOpWhenCrashReportingDisabled) {
    DisabledCrashReportingSystem sys;
    TestTempDir temp_dir("crash_system_disabled");
    const fs::path db_dir = temp_dir.Path() / "crash.db";
    ASSERT_OK(file::EnsurePrivateDir(db_dir));

    crashpad::UUID pending_uuid;
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        pending_uuid = testing::AddReportBytesToDatabase(
                db.get(), testing::BuildTestMinidumpBytes(
                                  {{std::string(kAnnotationSessionId), "disabled-session"}},
                                  {{std::string(kUploadConsentAnnotation), "always"}}));
    }

    FakeCrashHandler handler;
    EXPECT_THAT(handler.Start({
                    .database_directory = db_dir,
                    .process_type = ProcessType::kLauncher,
                    .session_id = "disabled-session",
                    .upload_consent = Consent::ALWAYS,
                }),
                IsOk());
    EXPECT_FALSE(handler.Active());
    EXPECT_THAT(StartCrashHandlerFromEnv(ProcessType::kQemu), IsOk());
    ASSERT_OK(UploadCrashReports(db_dir, Consent::ALWAYS));

    // Report remains pending untouched because crash reporting is disabled.
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        std::vector<crashpad::CrashReportDatabase::Report> pending;
        ASSERT_EQ(db->GetPendingReports(&pending), crashpad::CrashReportDatabase::kNoError);
        ASSERT_EQ(pending.size(), 1U);
        EXPECT_EQ(pending[0].uuid, pending_uuid);
    }
}

TEST(CrashSystemTest, StartHandlerRecordsAndClearsUploadConsent) {
    TestSystem sys("");
    TestTempDir temp_dir("crash_system_consent");
    const fs::path db_dir = temp_dir.Path() / "crash.db";
    ASSERT_OK(file::EnsurePrivateDir(db_dir));
    ASSERT_TRUE(temp_dir.MakeSubFile("fake_handler"));
    const fs::path fake_handler = temp_dir.Path() / "fake_handler";

    const auto succeed = [](crashpad::CrashpadClient&, const fs::path&, const fs::path&,
                            const std::map<std::string, std::string>&,
                            std::vector<std::string>) { return true; };

    FakeCrashHandler always_handler(succeed);
    ASSERT_OK(always_handler.Start({
        .database_directory = db_dir,
        .handler_path = fake_handler,
        .process_type = ProcessType::kLauncher,
        .upload_consent = Consent::ALWAYS,
    }));
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kUploadConsentAnnotation), "always");
    EXPECT_EQ(sys.EnvGet(kUploadConsentEnvVar), "always");

    FakeCrashHandler never_handler(succeed);
    ASSERT_OK(never_handler.Start({
        .database_directory = db_dir,
        .handler_path = fake_handler,
        .process_type = ProcessType::kLauncher,
        .upload_consent = Consent::NEVER,
    }));
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kUploadConsentAnnotation), "never");
    EXPECT_EQ(sys.EnvGet(kUploadConsentEnvVar), "never");

    // UploadCrashReports() does not mutate upload_consent annotation or env var.
    ASSERT_OK(UploadCrashReports(db_dir, Consent::NEVER));
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kUploadConsentAnnotation), "never");
    EXPECT_EQ(sys.EnvGet(kUploadConsentEnvVar), "never");

    // std::nullopt explicitly clears stale consent annotation and env var (failing closed).
    FakeCrashHandler unset_handler(succeed);
    ASSERT_OK(unset_handler.Start({
        .database_directory = db_dir,
        .handler_path = fake_handler,
        .process_type = ProcessType::kQemu,
        .upload_consent = std::nullopt,
    }));
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kUploadConsentAnnotation), "");
    EXPECT_TRUE(sys.EnvGet(kUploadConsentEnvVar).empty());
}

TEST(CrashSystemTest, UploadCrashReportsRetainsEligibleReportsWithoutAlwaysConsent) {
    TestSystem sys("");
    for (const Consent consent : {Consent::NEVER, Consent::ASK}) {
        TestTempDir temp_dir("crash_system_fail_closed");
        const fs::path db_dir = TestDbDir(temp_dir);
        ASSERT_OK(file::EnsurePrivateDir(db_dir));

        crashpad::UUID eligible_uuid;
        {
            auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                    ::base::FilePath(db_dir.native()));
            ASSERT_NE(db, nullptr);
            eligible_uuid = testing::AddReportBytesToDatabase(
                    db.get(), testing::BuildTestMinidumpBytes(
                                      {{std::string(kAnnotationSessionId), "eligible-session"}},
                                      {{std::string(kUploadConsentAnnotation), "always"}}));
        }

        ASSERT_OK(UploadCrashReports(db_dir, consent));

        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        std::vector<crashpad::CrashReportDatabase::Report> pending;
        ASSERT_EQ(db->GetPendingReports(&pending), crashpad::CrashReportDatabase::kNoError);
        ASSERT_EQ(pending.size(), 1U);
        EXPECT_EQ(pending[0].uuid, eligible_uuid);
        EXPECT_FALSE(pending[0].uploaded);
    }
}

TEST(CrashSystemTest, UploadCrashReportsSettlesIneligibleDumpsProtectsActiveSessionsAndPrunes) {
    TestSystem sys("");
    TestTempDir temp_dir("crash_system_upload_entries");
    const fs::path db_dir = TestDbDir(temp_dir);
    ASSERT_OK(file::EnsurePrivateDir(db_dir));

    constexpr size_t kSparseReportBytes =
            size_t{34} * 1024 * 1024;  // 34 MiB (> half of 64 MiB cap).
    crashpad::UUID retained_1;
    crashpad::UUID retained_2;
    crashpad::UUID older_never;
    crashpad::UUID newer_untagged;
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        // Two 34 MiB active-session reports = 68 MiB (> 64 MiB cap): protected_uuids must not
        // consume the 64 MiB retention budget.
        retained_1 = testing::AddSizedReportBytesToDatabase(
                db.get(),
                testing::BuildTestMinidumpBytes(
                        {{std::string(kAnnotationSessionId), "active-session-a"}}, {}),
                kSparseReportBytes);
        retained_2 = testing::AddSizedReportBytesToDatabase(
                db.get(),
                testing::BuildTestMinidumpBytes(
                        {{std::string(kAnnotationSessionId), "active-session-a"}}, {}),
                kSparseReportBytes);
        older_never = testing::AddSizedReportBytesToDatabase(
                db.get(),
                testing::BuildTestMinidumpBytes({},
                                                {{std::string(kUploadConsentAnnotation), "never"}}),
                kSparseReportBytes);
        // Ensure creation_time (whole seconds) strictly advances so PruneCrashReportDatabase
        // ranks newer_untagged ahead of older_never.
        absl::SleepFor(absl::Milliseconds(1100));
        newer_untagged = testing::AddSizedReportBytesToDatabase(
                db.get(), testing::BuildTestMinidumpBytes({{"prod", "AndroidEmulator"}}, {}),
                kSparseReportBytes);
    }

    // Even under Consent::ALWAYS, neither older_never nor newer_untagged (missing upload_consent)
    // is uploaded: both are settled into completed/ via SkipReportUpload, and size pruning evicts
    // older_never (34 + 34 = 68 MiB > 64 MiB) while sparing retained_1, retained_2, and
    // newer_untagged.
    ASSERT_OK(UploadCrashReports(db_dir, Consent::ALWAYS, {"active-session-a"}));
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        std::vector<crashpad::CrashReportDatabase::Report> pending;
        std::vector<crashpad::CrashReportDatabase::Report> completed;
        ASSERT_EQ(db->GetPendingReports(&pending), crashpad::CrashReportDatabase::kNoError);
        ASSERT_EQ(db->GetCompletedReports(&completed), crashpad::CrashReportDatabase::kNoError);
        EXPECT_EQ(pending.size(), 2U);
        ASSERT_EQ(completed.size(), 1U);
        EXPECT_EQ(completed[0].uuid, newer_untagged);
        EXPECT_FALSE(completed[0].uploaded);

        crashpad::CrashReportDatabase::Report r;
        EXPECT_EQ(db->LookUpCrashReport(retained_1, &r), crashpad::CrashReportDatabase::kNoError);
        EXPECT_EQ(db->LookUpCrashReport(retained_2, &r), crashpad::CrashReportDatabase::kNoError);
        EXPECT_EQ(db->LookUpCrashReport(older_never, &r),
                  crashpad::CrashReportDatabase::kReportNotFound);
    }

    // Unreadable/corrupt pending reports are also settled into completed/ without uploading.
    crashpad::UUID corrupt_report;
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        corrupt_report = testing::AddReportBytesToDatabase(db.get(), "corrupt-not-a-minidump");
    }

    ASSERT_OK(UploadCrashReports(db_dir, Consent::ALWAYS, {"active-session-a"}));
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        std::vector<crashpad::CrashReportDatabase::Report> pending;
        ASSERT_EQ(db->GetPendingReports(&pending), crashpad::CrashReportDatabase::kNoError);
        EXPECT_EQ(pending.size(), 2U);

        crashpad::CrashReportDatabase::Report r;
        ASSERT_EQ(db->LookUpCrashReport(corrupt_report, &r),
                  crashpad::CrashReportDatabase::kNoError);
        EXPECT_FALSE(r.uploaded);
        ASSERT_EQ(db->LookUpCrashReport(newer_untagged, &r),
                  crashpad::CrashReportDatabase::kNoError);
        EXPECT_FALSE(r.uploaded);
    }
}

class StubCrashReportDatabase final : public crashpad::CrashReportDatabase {
  public:
    explicit StubCrashReportDatabase(fs::path db_path) : db_path_(db_path.native()) {}

    crashpad::Settings* GetSettings() override { return nullptr; }
    OperationStatus PrepareNewCrashReport(std::unique_ptr<NewReport>* /*report*/) override {
        return kDatabaseError;
    }
    OperationStatus FinishedWritingCrashReport(std::unique_ptr<NewReport> /*report*/,
                                               crashpad::UUID* /*uuid*/) override {
        return kDatabaseError;
    }
    OperationStatus LookUpCrashReport(const crashpad::UUID& /*uuid*/, Report* /*report*/) override {
        return kReportNotFound;
    }
    OperationStatus GetPendingReports(std::vector<Report>* /*reports*/) override {
        return pending_status;
    }
    OperationStatus GetCompletedReports(std::vector<Report>* /*reports*/) override {
        return completed_status;
    }
    OperationStatus GetReportForUploading(const crashpad::UUID& /*uuid*/,
                                          std::unique_ptr<const UploadReport>* /*report*/,
                                          bool /*report_metrics*/) override {
        return kReportNotFound;
    }
    OperationStatus SkipReportUpload(const crashpad::UUID& /*uuid*/,
                                     crashpad::Metrics::CrashSkippedReason /*reason*/) override {
        return kDatabaseError;
    }
    OperationStatus DeleteReport(const crashpad::UUID& /*uuid*/) override { return kDatabaseError; }
    OperationStatus RequestUpload(const crashpad::UUID& /*uuid*/) override {
        return kDatabaseError;
    }

    OperationStatus completed_status = kNoError;
    OperationStatus pending_status = kNoError;

  protected:
    ::base::FilePath DatabasePath() override { return db_path_; }

  private:
    OperationStatus RecordUploadAttempt(UploadReport* /*report*/, bool /*successful*/,
                                        const std::string& /*id*/) override {
        return kDatabaseError;
    }

    ::base::FilePath db_path_;
};

TEST(CrashSystemTest, StartHandlerRejectsSecondInvocationOnceActive) {
    TestSystem sys("");
    TestTempDir temp_dir("crash_system_start_once");
    const fs::path db_dir = temp_dir.Path() / "crash.db";
    ASSERT_OK(file::EnsurePrivateDir(db_dir));
    ASSERT_TRUE(temp_dir.MakeSubFile("fake_handler"));
    const fs::path fake_handler = temp_dir.Path() / "fake_handler";

    int launch_calls = 0;
    FakeCrashHandler handler([&](crashpad::CrashpadClient&, const fs::path& handler_path,
                                 const fs::path& database_path,
                                 const std::map<std::string, std::string>& annotations,
                                 std::vector<std::string> args) {
        ++launch_calls;
        EXPECT_EQ(handler_path, fake_handler);
        EXPECT_EQ(database_path, db_dir);
        EXPECT_EQ(annotations.at(std::string(kAnnotationProcessType)), "launcher");
        EXPECT_EQ(annotations.at(std::string(kAnnotationSessionId)), "start-once-session");
        EXPECT_THAT(args, ::testing::IsSupersetOf({"--no-rate-limit", "--no-periodic-tasks"}));
        return true;
    });

    ASSERT_OK(handler.Start({
        .database_directory = db_dir,
        .handler_path = fake_handler,
        .process_type = ProcessType::kLauncher,
        .session_id = "start-once-session",
        .upload_consent = Consent::NEVER,
    }));
    EXPECT_EQ(launch_calls, 1);
    EXPECT_TRUE(handler.Active());
    EXPECT_THAT(handler.Start({
                    .database_directory = db_dir,
                    .handler_path = fake_handler,
                    .process_type = ProcessType::kLauncher,
                    .upload_consent = Consent::NEVER,
                }),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("already started")));
    EXPECT_EQ(launch_calls, 1);
    EXPECT_TRUE(handler.Active());
}

TEST(CrashSystemTest, StartHandlerFailureLatchesAndRejectsRetry) {
    TestSystem sys("");
    TestTempDir temp_dir("crash_system_start_fail");
    const fs::path db_dir = temp_dir.Path() / "crash.db";
    ASSERT_OK(file::EnsurePrivateDir(db_dir));
    ASSERT_TRUE(temp_dir.MakeSubFile("fake_handler"));
    const fs::path fake_handler = temp_dir.Path() / "fake_handler";

    int launch_calls = 0;
    FakeCrashHandler handler([&](crashpad::CrashpadClient&, const fs::path& handler_path,
                                 const fs::path& database_path,
                                 const std::map<std::string, std::string>& annotations,
                                 std::vector<std::string> args) {
        ++launch_calls;
        EXPECT_EQ(handler_path, fake_handler);
        EXPECT_EQ(database_path, db_dir);
        EXPECT_EQ(annotations.at(std::string(kAnnotationProcessType)), "launcher");
        EXPECT_EQ(annotations.at(std::string(kAnnotationSessionId)), "fail-session");
        EXPECT_THAT(args, ::testing::IsSupersetOf({"--no-rate-limit", "--no-periodic-tasks"}));
        return false;
    });

    EXPECT_THAT(handler.Start({
                    .database_directory = db_dir,
                    .handler_path = fake_handler,
                    .process_type = ProcessType::kLauncher,
                    .session_id = "fail-session",
                    .upload_consent = Consent::NEVER,
                }),
                StatusIs(absl::StatusCode::kUnknown, HasSubstr(fake_handler.string())));
    EXPECT_EQ(launch_calls, 1);
    EXPECT_FALSE(handler.Active());

    // Retrying after a failed launch must be rejected by the handler_start_attempted_ latch
    // without invoking Crashpad a second time.
    EXPECT_THAT(handler.Start({
                    .database_directory = db_dir,
                    .handler_path = fake_handler,
                    .process_type = ProcessType::kLauncher,
                    .session_id = "fail-session",
                    .upload_consent = Consent::NEVER,
                }),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("already failed")));
    EXPECT_EQ(launch_calls, 1);
    EXPECT_FALSE(handler.Active());
}

TEST(CrashSystemTest, UploadCrashReportsPropagatesDatabaseQueryErrors) {
    TestSystem sys("");
    TestTempDir temp_dir("crash_system_upload_err");
    const fs::path db_dir = temp_dir.Path() / "crash.db";
    auto db = std::make_shared<StubCrashReportDatabase>(db_dir);

    db->completed_status = crashpad::CrashReportDatabase::kFileSystemError;
    EXPECT_THAT(internal::UploadCrashReportsFromDatabase(db, db_dir, Consent::NEVER),
                StatusIs(absl::StatusCode::kInternal,
                         AllOf(HasSubstr("GetCompletedReports"), HasSubstr(db_dir.string()))));

    db->completed_status = crashpad::CrashReportDatabase::kNoError;
    db->pending_status = crashpad::CrashReportDatabase::kDatabaseError;
    EXPECT_THAT(internal::UploadCrashReportsFromDatabase(db, db_dir, Consent::NEVER),
                StatusIs(absl::StatusCode::kDataLoss,
                         AllOf(HasSubstr("GetPendingReports"), HasSubstr(db_dir.string()))));

    db->pending_status = crashpad::CrashReportDatabase::kBusyError;
    EXPECT_THAT(internal::UploadCrashReportsFromDatabase(db, db_dir, Consent::NEVER),
                StatusIs(absl::StatusCode::kUnavailable,
                         AllOf(HasSubstr("GetPendingReports"), HasSubstr(db_dir.string()))));
}

}  // namespace
}  // namespace android::crashreport
