// Copyright 2026 The Android Open Source Project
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

#include "goldfish/legacy/legacy_modem.h"

#include <atomic>
#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/synchronization/notification.h"
#include "absl/time/civil_time.h"
#include "absl/time/clock_interface.h"
#include "absl/time/simulated_clock.h"
#include "absl/time/time.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#include "android/base/system.h"

namespace goldfish::legacy {
namespace {

using ::testing::_;
using ::testing::HasSubstr;

absl::Time FixedTimeUtc(const int year, const int month, const int day, const int hour,
                        const int minute, const int second) {
    return absl::FromCivil(absl::CivilSecond(year, month, day, hour, minute, second),
                           absl::UTCTimeZone());
}

LegacyModemConfig MakeDeterministicConfig(absl::Clock& clock, const std::string_view timezone,
                                          const absl::TimeZone tz_override) {
    return LegacyModemConfig{
        .clock = clock,
        .timezone = std::string(timezone),
        .time_zone_override = tz_override,
    };
}

// A zone name that no zoneinfo database has. It stands for any zone name on a
// host without a database, such as Windows.
constexpr std::string_view kZoneWithoutZoneinfo = "Nowhere/Missing_Zone";

// Sets the time zone of the C runtime (`TZ`) for the lifetime of the object.
class ScopedHostTimeZone {
  public:
    explicit ScopedHostTimeZone(const std::string_view tz)
            : previous_(android::base::System::GetEnvironmentVariable("TZ")) {
        Apply(tz);
    }
    ~ScopedHostTimeZone() { Apply(previous_); }

    ScopedHostTimeZone(const ScopedHostTimeZone&) = delete;
    ScopedHostTimeZone& operator=(const ScopedHostTimeZone&) = delete;

  private:
    static void Apply(const std::string_view tz) {
        android::base::System::SetEnvironmentVariable("TZ", tz);
#ifdef _WIN32
        _tzset();
#else
        tzset();
#endif
    }

    const std::string previous_;
};

TEST(LegacyModemTest, IgnoresNonAtAndBareAtLines) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "", absl::UTCTimeZone()));

    EXPECT_EQ(modem.ProcessCommand(""), std::nullopt);
    EXPECT_EQ(modem.ProcessCommand("hello"), std::nullopt);
    EXPECT_EQ(modem.ProcessCommand("AT"), std::nullopt);
    EXPECT_EQ(modem.ProcessCommand("at"), std::nullopt);
}

TEST(LegacyModemTest, HandlesInitAndBasicCommandsMatchingQemuNowProbe) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "America/Los_Angeles", absl::UTCTimeZone()));

    constexpr std::string_view kOkCommands[] = {
        "ATE0Q0V1",
        "ATS0=0",
        "AT+CMEE=1",
        "AT+CMOD=0",
        "AT+CMUT=0",
        "AT+CSSN=0,1",
        "AT+COLP=0",
        "AT+CSCS=\"HEX\"",
        "AT+CUSD=1",
        "AT+CUSD=2",
        "AT+CCWA=1",
        "AT+CGEREP=1,0",
        "AT+CNMI=1,2,2,1,1",
        "AT+CLCC",
        "AT%CPHS=1",
        "AT%CTZV=1",
        "AT%CPI=3",
        "AT%CSTAT=1",
        "AT%CPRIM=\"GMM\",\"CONFIG MULTISLOT_CLASS=<10>\"",
        "AT%DATA=2,\"UART\",1,,\"SER\",\"UART\",0",
    };
    for (const std::string_view cmd : kOkCommands) {
        EXPECT_EQ(modem.ProcessCommand(cmd), std::optional<std::string>("OK")) << "cmd=" << cmd;
    }

    EXPECT_EQ(modem.ProcessCommand("AT+CMGF=0"),
              std::optional<std::string>("%CTZV: 26/12/01:16:16:26+0:0:America!Los_Angeles\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGSN"), std::optional<std::string>("358240051111110\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CSMS=1"), std::optional<std::string>("+CSMS: 1, 1, 1\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CNMI?"), std::optional<std::string>("+CNMI: 1,2,2,1,1\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+MAI"),
              std::optional<std::string>(
                      "+MAI: sleep=1000 idle=100 rx=19 tx0=5 tx1=8 tx2=2 tx3=3 tx4=3\rOK"));
}

TEST(LegacyModemTest, TracksRadioPowerState) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "", absl::UTCTimeZone()));

    EXPECT_EQ(modem.GetRadioState(), RadioState::kOff);
    EXPECT_EQ(modem.ProcessCommand("AT+CFUN?"), std::optional<std::string>("+CFUN: 0\rOK"));

    EXPECT_EQ(modem.ProcessCommand("AT+CFUN=1"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.GetRadioState(), RadioState::kOn);
    EXPECT_EQ(modem.ProcessCommand("AT+CFUN?"), std::optional<std::string>("+CFUN: 1\rOK"));

    EXPECT_EQ(modem.ProcessCommand("AT+CFUN=0"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.GetRadioState(), RadioState::kOff);
    EXPECT_EQ(modem.ProcessCommand("AT+CFUN?"), std::optional<std::string>("+CFUN: 0\rOK"));

    EXPECT_EQ(modem.ProcessCommand("AT+CFUN="), std::optional<std::string>("ERROR: BAD COMMAND"));
    EXPECT_EQ(modem.ProcessCommand("AT+CFUN=2"), std::optional<std::string>("ERROR: BAD COMMAND"));
    EXPECT_EQ(modem.ProcessCommand("AT+CFUN=abc"),
              std::optional<std::string>("ERROR: BAD COMMAND"));
    EXPECT_EQ(modem.GetRadioState(), RadioState::kOff);
}

TEST(LegacyModemTest, TracksPhysicalChannelConfigFlag) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "", absl::UTCTimeZone()));

    EXPECT_FALSE(modem.IsPhysicalChannelConfigEnabled());
    EXPECT_EQ(modem.ProcessCommand("AT%CGFPCCFG=1"), std::optional<std::string>("OK"));
    EXPECT_TRUE(modem.IsPhysicalChannelConfigEnabled());
    EXPECT_EQ(modem.ProcessCommand("AT%CGFPCCFG=0"), std::optional<std::string>("OK"));
    EXPECT_FALSE(modem.IsPhysicalChannelConfigEnabled());
}

TEST(LegacyModemTest, RejectsUnknownAndMalformedCommandsWithoutAborting) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "", absl::UTCTimeZone()));

    constexpr std::string_view kUnsupported[] = {
        "ATZ", "AT+NOSUCH", "AT+WNAM", "AT+CHLD=", "AT+CMGS=*123",
    };
    for (const std::string_view cmd : kUnsupported) {
        EXPECT_EQ(modem.ProcessCommand(cmd), std::optional<std::string>("ERROR: UNSUPPORTED"))
                << "cmd=" << cmd;
    }
    EXPECT_EQ(modem.ProcessCommand("AT+CRSM=176"),
              std::optional<std::string>("ERROR: BAD COMMAND"));

    const std::string with_nul = std::string("AT+FOO") + '\0' + "BAR";
    EXPECT_EQ(modem.ProcessCommand(with_nul), std::optional<std::string>("ERROR: UNSUPPORTED"));
    EXPECT_EQ(modem.ProcessSmsPdu("00010203"), "ERROR: UNSUPPORTED");
}

TEST(LegacyModemTest, FormatsNitzAcrossOffsetsAndTimezones) {
    const absl::Time instant = FixedTimeUtc(2026, 7, 15, 3, 4, 5);
    absl::SimulatedClock clock(instant);

    {
        LegacyModem modem(MakeDeterministicConfig(clock, "America/Argentina/Buenos_Aires",
                                                  absl::FixedTimeZone(-3 * 3600)));
        EXPECT_EQ(modem.FormatNitzLine(instant),
                  "%CTZV: 26/07/15:03:04:05-12:0:America!Argentina!Buenos_Aires");
    }
    {
        LegacyModem modem(MakeDeterministicConfig(clock, "Asia/Kolkata",
                                                  absl::FixedTimeZone(5 * 3600 + 30 * 60)));
        EXPECT_EQ(modem.FormatNitzLine(instant), "%CTZV: 26/07/15:03:04:05+22:0:Asia!Kolkata");
    }
    {
        LegacyModem modem(MakeDeterministicConfig(clock, "", absl::UTCTimeZone()));
        EXPECT_EQ(modem.FormatNitzLine(instant), "%CTZV: 26/07/15:03:04:05+0:0");
    }
}

TEST(LegacyModemTest, DeliversUnsolicitedTimeUpdateOutsideLockAndReplacesSink) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "UTC", absl::UTCTimeZone()));

    std::vector<std::string> sink1_events;
    std::vector<std::string> sink2_events;

    const uint64_t id1 = modem.RegisterUnsolicitedSink([&](const std::string_view msg) {
        sink1_events.emplace_back(msg);
        // Re-entering LegacyModem from the sink verifies mu_ is not held during delivery.
        EXPECT_EQ(modem.GetRadioState(), RadioState::kOff);
    });
    modem.SendUnsolicitedTimeUpdate();
    ASSERT_EQ(sink1_events.size(), 1U);
    EXPECT_EQ(sink1_events[0], "%CTZV: 26/12/01:16:16:26+0:0:UTC\r");

    // Replacing the sink routes future unsolicited events to the new sink only.
    const uint64_t id2 = modem.RegisterUnsolicitedSink(
            [&](const std::string_view msg) { sink2_events.emplace_back(msg); });
    modem.UnregisterUnsolicitedSink(id1);  // Stale ID must not unregister id2.
    modem.SendUnsolicitedTimeUpdate();
    EXPECT_EQ(sink1_events.size(), 1U);
    ASSERT_EQ(sink2_events.size(), 1U);
    EXPECT_EQ(sink2_events[0], "%CTZV: 26/12/01:16:16:26+0:0:UTC\r");

    modem.UnregisterUnsolicitedSink(id2);
    modem.SendUnsolicitedTimeUpdate();
    EXPECT_EQ(sink2_events.size(), 1U);
}

TEST(LegacyModemTest, DestroysUnregisteredAndReplacedSinksOutsideLock) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "UTC", absl::UTCTimeZone()));

    struct ReenteringGuard {
        LegacyModem* modem;
        bool* destroyed;
        ~ReenteringGuard() {
            EXPECT_EQ(modem->GetRadioState(), RadioState::kOff);
            *destroyed = true;
        }
    };

    bool destroyed_on_replace = false;
    auto guard1 = std::make_shared<ReenteringGuard>(ReenteringGuard{&modem, &destroyed_on_replace});
    modem.RegisterUnsolicitedSink([guard = std::move(guard1)](const std::string_view /*msg*/) {});

    bool destroyed_on_unregister = false;
    auto guard2 =
            std::make_shared<ReenteringGuard>(ReenteringGuard{&modem, &destroyed_on_unregister});
    const uint64_t id2 = modem.RegisterUnsolicitedSink(
            [guard = std::move(guard2)](const std::string_view /*msg*/) {});
    EXPECT_TRUE(destroyed_on_replace);

    modem.UnregisterUnsolicitedSink(id2);
    EXPECT_TRUE(destroyed_on_unregister);
}

TEST(LegacyModemTest, LogsMilestonesOncePerConnectionAndResetsOnReconnect) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "", absl::UTCTimeZone()));

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, _, HasSubstr("first AT line received")))
            .Times(2);
    EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, _, HasSubstr("radio powered on"))).Times(2);
    EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, _, HasSubstr("IMSI read"))).Times(2);
    EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, _, HasSubstr("registration answered"))).Times(2);
    EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, _, HasSubstr("data call active"))).Times(2);
    log.StartCapturingLogs();

    modem.ProcessCommand("ATE0Q0V1");
    modem.ProcessCommand("ATS0=0");
    modem.ProcessCommand("AT+CFUN=1");
    modem.ProcessCommand("AT+CFUN=1");
    EXPECT_EQ(modem.ProcessCommand("AT+CIMI"), std::optional<std::string>("310260000000000\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CIMI"), std::optional<std::string>("310260000000000\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CREG?"),
              std::optional<std::string>("+CREG: 2,1, \"0003\", \"005b\"\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGREG?"),
              std::optional<std::string>("+CGREG: 2,1,\"0003\",\"005b\",\"000e\"\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGDCONT=1,\"IP\",\"internet\",,0,0"),
              std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("ATD*99***1#"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("ATD*99***1#"), std::optional<std::string>("OK"));

    // Registering a new sink (guest reconnect) resets per-connection milestones.
    const uint64_t sink_id = modem.RegisterUnsolicitedSink([](const std::string_view /*msg*/) {});
    modem.ProcessCommand("ATE0Q0V1");
    modem.ProcessCommand("AT+CFUN=1");
    EXPECT_EQ(modem.ProcessCommand("AT+CIMI"), std::optional<std::string>("310260000000000\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGREG?"),
              std::optional<std::string>("+CGREG: 2,1,\"0003\",\"005b\",\"000e\"\rOK"));
    EXPECT_EQ(modem.ProcessCommand("ATD*99***1#"), std::optional<std::string>("OK"));
    modem.UnregisterUnsolicitedSink(sink_id);
}

TEST(LegacyModemTest, DataCallMilestoneNeedsAnActiveContext) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "", absl::UTCTimeZone()));

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, _, HasSubstr("data call active"))).Times(0);
    log.StartCapturingLogs();

    // The RIL dials even when its AT+CGDCONT= was refused. The dial is accepted, but no
    // context is active, so the log must not claim a data call.
    EXPECT_EQ(modem.ProcessCommand("AT+CGDCONT=1,\"IP\",\"bad\"apn\",,0,0"),
              std::optional<std::string>("ERROR: BAD COMMAND"));
    EXPECT_EQ(modem.ProcessCommand("ATD*99***1#"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGACT?"), std::optional<std::string>("OK"));
}

TEST(LegacyModemTest, DispatchesSimAndLogicalChannelCommands) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModemConfig config = MakeDeterministicConfig(clock, "", absl::UTCTimeZone());
    config.base_port = 5554;
    LegacyModem modem(std::move(config));

    EXPECT_EQ(modem.ProcessCommand("AT+CPIN?"), std::optional<std::string>("+CPIN: READY\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CRSM=192,12258,0,0,15"),
              std::optional<std::string>("+CRSM: 144,0,0000000a2fe204000fa0aa01020000\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CCHO=A00000015141434C00"),
              std::optional<std::string>("1\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CCHC=1"), std::optional<std::string>("+CCHC\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CRRSTR=0,0"), std::optional<std::string>("+CRRSTR: OK\rOK"));
}

TEST(LegacyModemTest, DispatchesNetworkCommandsAndPiggybacksNitzOnSignalQuery) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "America/Los_Angeles", absl::UTCTimeZone()));

    // First +CSQ before +CMGF=0 piggybacks %CTZV:.
    EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
              std::optional<std::string>("%CTZV: 26/12/01:16:16:26+0:0:America!Los_Angeles\r"
                                         "+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));

    // Immediate second +CSQ omits %CTZV:.
    EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
              std::optional<std::string>("+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));

    // Regular polling every 60s while awake must NOT re-emit %CTZV: every 120s.
    for (int i = 0; i < 3; ++i) {
        clock.AdvanceTime(absl::Seconds(60));
        EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
                  std::optional<std::string>("+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));
    }

    // Advancing past the 120s wake threshold piggybacks %CTZV: again.
    clock.AdvanceTime(absl::Seconds(125));
    EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
              std::optional<std::string>("%CTZV: 26/12/01:16:21:31+0:0:America!Los_Angeles\r"
                                         "+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));

    // Network probe, registration, and operator queries.
    EXPECT_EQ(modem.ProcessCommand("AT+CTEC?"), std::optional<std::string>("+CTEC: 0,f\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CTEC=?"), std::optional<std::string>("+CTEC: 0,1,2,3\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CTEC=0,\"201\""),
              std::optional<std::string>("+CTEC: DONE\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CREG?"),
              std::optional<std::string>("+CREG: 2,1, \"0003\", \"005b\"\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGREG?"),
              std::optional<std::string>("+CGREG: 2,1,\"0003\",\"005b\",\"000e\"\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+COPS?"), std::optional<std::string>("+COPS: 0,0,0\rOK"));

    EXPECT_EQ(modem.ProcessCommand("AT+CFUN=1"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("AT+COPS=3,0;+COPS?;+COPS=3,1;+COPS?;+COPS=3,2;+COPS?"),
              std::optional<std::string>(
                      "+COPS: 0,0,\"Android\"\r+COPS: 0,1,\"Android\"\r+COPS: 0,2,\"310260\"\rOK"));
}

TEST(LegacyModemTest, SendUnsolicitedTimeUpdateWithoutSinkPreservesPendingNitz) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "America/Los_Angeles", absl::UTCTimeZone()));

    // No sink registered yet: unsolicited send drops output and must not suppress initial +CSQ
    // NITZ.
    modem.SendUnsolicitedTimeUpdate();
    EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
              std::optional<std::string>("%CTZV: 26/12/01:16:16:26+0:0:America!Los_Angeles\r"
                                         "+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));
}

// A snapshot load closes the AT channel, and the RIL then initializes the modem again, which
// it ends with AT+CMGF=0. The tests below follow that order.
TEST(LegacyModemTest, InitAfterSnapshotLoadCarriesTimeUpdate) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "America/Los_Angeles", absl::UTCTimeZone()));

    modem.OnSnapshotLoaded();
    EXPECT_EQ(modem.ProcessCommand("AT+CMGF=0"),
              std::optional<std::string>("%CTZV: 26/12/01:16:16:26+0:0:America!Los_Angeles\rOK"));
}

TEST(LegacyModemTest, InitWithoutSnapshotLoadCarriesTimeUpdateWhenSnapshotUpdateTimeIsOff) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModemConfig config =
            MakeDeterministicConfig(clock, "America/Los_Angeles", absl::UTCTimeZone());
    config.snapshot_update_time = false;
    LegacyModem modem(std::move(config));

    EXPECT_EQ(modem.ProcessCommand("AT+CMGF=0"),
              std::optional<std::string>("%CTZV: 26/12/01:16:16:26+0:0:America!Los_Angeles\rOK"));
}

TEST(LegacyModemTest, InitAfterSnapshotLoadInNewProcessSkipsTimeUpdateWhenSnapshotUpdateTimeIsOff) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModemConfig config =
            MakeDeterministicConfig(clock, "America/Los_Angeles", absl::UTCTimeZone());
    config.snapshot_update_time = false;
    LegacyModem modem(std::move(config));

    // This modem has not sent the time yet. Neither the initialization nor the signal query
    // that follows it makes up for that.
    modem.OnSnapshotLoaded();
    EXPECT_EQ(modem.ProcessCommand("AT+CMGF=0"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
              std::optional<std::string>("+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));
}

TEST(LegacyModemTest, InitAfterSnapshotLoadSkipsTimeUpdateOnceWhenSnapshotUpdateTimeIsOff) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModemConfig config =
            MakeDeterministicConfig(clock, "America/Los_Angeles", absl::UTCTimeZone());
    config.snapshot_update_time = false;
    LegacyModem modem(std::move(config));

    // The guest last asked for the signal long before the load. The signal query after the
    // initialization must not take that for a wake-up.
    EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
              std::optional<std::string>("%CTZV: 26/12/01:16:16:26+0:0:America!Los_Angeles\r"
                                         "+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));
    clock.AdvanceTime(absl::Minutes(10));
    modem.OnSnapshotLoaded();
    EXPECT_EQ(modem.ProcessCommand("AT+CMGF=0"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
              std::optional<std::string>("+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));

    // Only the initialization that follows the load is affected: the next one, as after a
    // restart of rild, gets the time, and so does a signal query after a wake-up.
    clock.AdvanceTime(absl::Seconds(10));
    EXPECT_EQ(modem.ProcessCommand("AT+CMGF=0"),
              std::optional<std::string>("%CTZV: 26/12/01:16:26:36+0:0:America!Los_Angeles\rOK"));
    clock.AdvanceTime(absl::Seconds(125));
    EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
              std::optional<std::string>("%CTZV: 26/12/01:16:28:41+0:0:America!Los_Angeles\r"
                                         "+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));
}

TEST(LegacyModemTest, DispatchesDataCommandsAndPiggybacksPhysicalChannelConfigs) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModemConfig config = MakeDeterministicConfig(clock, "UTC", absl::UTCTimeZone());
    config.legacy_wifi = false;
    LegacyModem modem(std::move(config));

    // Consume initial NITZ via +CMGF=0 so +CSQ output reflects %CGFPCCFG cleanly.
    EXPECT_EQ(modem.ProcessCommand("AT+CMGF=0"),
              std::optional<std::string>("%CTZV: 26/12/01:16:16:26+0:0:UTC\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT%CGFPCCFG=1"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGDCONT=1,\"IP\",\"internet\",,0,0"),
              std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGQREQ=1"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGQMIN=1"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGACT=1,0"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("ATD*99***1#"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CGACT?"), std::optional<std::string>("+CGACT: 1,1\rOK"));
    EXPECT_EQ(
            modem.ProcessCommand("AT+CGDCONT?"),
            std::optional<std::string>("+CGDCONT: 1,\"IP\",\"internet\",\"10.0.2.15/24\",0,0\rOK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
              std::optional<std::string>("%CGFPCCFG: 1,5000,14,0,1\r%CGFPCCFG: 2,5000,14,0,1\r"
                                         "+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));

    // Disabling %CGFPCCFG omits physical channel config lines on subsequent +CSQ queries.
    EXPECT_EQ(modem.ProcessCommand("AT%CGFPCCFG=0"), std::optional<std::string>("OK"));
    EXPECT_EQ(modem.ProcessCommand("AT+CSQ"),
              std::optional<std::string>("+CSQ: 12,4,90,120,80,120,4,90,100,10,30,7,200\rOK"));

    // Legacy WiFi mode returns 192.168.200.2/24 in +CGDCONT?.
    LegacyModemConfig wifi_cfg = MakeDeterministicConfig(clock, "UTC", absl::UTCTimeZone());
    wifi_cfg.legacy_wifi = true;
    LegacyModem wifi_modem(std::move(wifi_cfg));
    EXPECT_EQ(wifi_modem.ProcessCommand("AT+CGDCONT=1,\"IP\",\"internet\",,0,0"),
              std::optional<std::string>("OK"));
    EXPECT_EQ(wifi_modem.ProcessCommand("AT+CGDCONT?"),
              std::optional<std::string>(
                      "+CGDCONT: 1,\"IP\",\"internet\",\"192.168.200.2/24\",0,0\rOK"));
}

TEST(LegacyModemTest, ConcurrentCommandsAndUnsolicitedUpdatesAreThreadSafe) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "UTC", absl::UTCTimeZone()));

    std::atomic<int> received{0};
    std::thread reader([&]() {
        for (int i = 0; i < 200; ++i) {
            const uint64_t id = modem.RegisterUnsolicitedSink(
                    [&](const std::string_view /*msg*/) { received.fetch_add(1); });
            modem.SendUnsolicitedTimeUpdate();
            modem.UnregisterUnsolicitedSink(id);
        }
    });
    std::thread writer([&]() {
        for (int i = 0; i < 200; ++i) {
            EXPECT_EQ(modem.ProcessCommand("AT+CFUN=1"), std::optional<std::string>("OK"));
            EXPECT_EQ(modem.ProcessCommand("AT+CFUN?"), std::optional<std::string>("+CFUN: 1\rOK"));
            EXPECT_EQ(modem.ProcessCommand("AT+CFUN=0"), std::optional<std::string>("OK"));
        }
    });

    reader.join();
    writer.join();
    EXPECT_GE(received.load(), 1);
}

TEST(LegacyModemTest, UnsolicitedUpdateRacingSinkReplacementReachesOnlyLiveSinks) {
    constexpr int kSinkGenerations = 2000;
    absl::SimulatedClock clock(FixedTimeUtc(2026, 12, 1, 16, 16, 26));
    LegacyModem modem(MakeDeterministicConfig(clock, "UTC", absl::UTCTimeZone()));

    absl::Notification start;
    std::atomic<bool> replacing{true};
    std::atomic<int> delivered{0};
    std::thread sender([&]() {
        start.WaitForNotification();
        while (replacing.load()) {
            modem.SendUnsolicitedTimeUpdate();
        }
    });
    std::thread replacer([&]() {
        start.WaitForNotification();
        for (int i = 0; i < kSinkGenerations; ++i) {
            // Each sink owns its counter on the heap, so a delivery through a sink that has
            // been destroyed meanwhile is a use-after-free for ASan and TSan to report.
            const uint64_t id =
                    modem.RegisterUnsolicitedSink([owned = std::make_unique<std::atomic<int>>(0),
                                                   &delivered](const std::string_view /*msg*/) {
                        owned->fetch_add(1);
                        delivered.fetch_add(1);
                    });
            modem.SendUnsolicitedTimeUpdate();
            modem.UnregisterUnsolicitedSink(id);
        }
        replacing.store(false);
    });
    start.Notify();
    replacer.join();
    sender.join();

    // The replacer reaches each of its own sinks once; the sender adds what it catches.
    EXPECT_GE(delivered.load(), kSinkGenerations);
}

TEST(LegacyModemTest, NitzReportsHostOffsetWhenZoneinfoIsMissing) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 1, 15, 12, 0, 0));
    const ScopedHostTimeZone host_zone("IST-5:30");
    LegacyModem modem(
            LegacyModemConfig{.clock = clock, .timezone = std::string(kZoneWithoutZoneinfo)});

    EXPECT_EQ(modem.ProcessCommand("AT+CMGF=0"),
              std::optional<std::string>("%CTZV: 26/01/15:12:00:00+22:0:Nowhere!Missing_Zone\rOK"));
}

TEST(LegacyModemTest, NitzFollowsHostDaylightSavingWhenZoneinfoIsMissing) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 1, 15, 12, 0, 0));
    const ScopedHostTimeZone host_zone("PST8PDT,M3.2.0,M11.1.0");
    LegacyModem modem(
            LegacyModemConfig{.clock = clock, .timezone = std::string(kZoneWithoutZoneinfo)});

    EXPECT_EQ(modem.FormatNitzLine(clock.TimeNow()),
              "%CTZV: 26/01/15:12:00:00-32:0:Nowhere!Missing_Zone");
    clock.SetTime(FixedTimeUtc(2026, 7, 15, 12, 0, 0));
    EXPECT_EQ(modem.FormatNitzLine(clock.TimeNow()),
              "%CTZV: 26/07/15:12:00:00-28:1:Nowhere!Missing_Zone");
}

TEST(LegacyModemTest, NitzWithoutZoneNameReportsHostOffset) {
    absl::SimulatedClock clock(FixedTimeUtc(2026, 1, 15, 12, 0, 0));
    const ScopedHostTimeZone host_zone("IST-5:30");
    LegacyModem modem(LegacyModemConfig{.clock = clock});

    EXPECT_EQ(modem.FormatNitzLine(clock.TimeNow()), "%CTZV: 26/01/15:12:00:00+22:0");
}

TEST(LegacyModemTest, NitzPrefersNamedZoneOverHostZone) {
    absl::TimeZone kolkata;
    if (!absl::LoadTimeZone("Asia/Kolkata", &kolkata)) {
        GTEST_SKIP() << "This host has no zoneinfo database.";
    }
    absl::SimulatedClock clock(FixedTimeUtc(2026, 1, 15, 12, 0, 0));
    const ScopedHostTimeZone host_zone("PST8PDT,M3.2.0,M11.1.0");
    LegacyModem modem(LegacyModemConfig{.clock = clock, .timezone = "Asia/Kolkata"});

    EXPECT_EQ(modem.FormatNitzLine(clock.TimeNow()), "%CTZV: 26/01/15:12:00:00+22:0:Asia!Kolkata");
}

}  // namespace
}  // namespace goldfish::legacy
