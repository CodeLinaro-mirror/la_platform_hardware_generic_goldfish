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

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/log.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock_interface.h"
#include "absl/time/time.h"

#include "data_contexts.h"
#include "network_state.h"
#include "sim_card.h"

namespace goldfish::legacy {
namespace {

constexpr std::string_view kDefaultImei = "358240051111110";
constexpr std::string_view kDefaultModemActivityInfo =
        "+MAI: sleep=1000 idle=100 rx=19 tx0=5 tx1=8 tx2=2 tx3=3 tx4=3";
constexpr absl::Duration kWakeNitzThreshold = absl::Seconds(120);
constexpr int64_t kSecondsPerQuarterHour = 900;
constexpr std::string_view kCopsCompoundQuery =
        "+COPS=3,0;+COPS?;+COPS=3,1;+COPS?;+COPS=3,2;+COPS?";

std::string EscapeZoneinfoForNitz(const std::string_view timezone) {
    std::string escaped(timezone);
    std::replace(escaped.begin(), escaped.end(), '/', '!');
    return escaped;
}

// Offset of a time zone from UTC at one instant, as NITZ reports it.
struct UtcOffset {
    int64_t seconds = 0;
    bool is_dst = false;
};

UtcOffset UtcOffsetIn(const absl::TimeZone zone, const absl::Time when) {
    const absl::TimeZone::CivilInfo info = zone.At(when);
    return {.seconds = info.offset, .is_dst = info.is_dst};
}

// Converts `utc_seconds` to the wall time of the host's own time zone.
std::optional<std::tm> HostLocalTime(const std::time_t utc_seconds) {
    std::tm local = {};
#ifdef _WIN32
    const bool converted = localtime_s(&local, &utc_seconds) == 0;
#else
    const bool converted = localtime_r(&utc_seconds, &local) != nullptr;
#endif
    return converted ? std::optional<std::tm>(local) : std::nullopt;
}

// Reads a wall time as if it were UTC. Normalizes `wall_time` and clears its
// DST flag.
std::time_t ReadAsUtc(std::tm& wall_time) {
#ifdef _WIN32
    return _mkgmtime(&wall_time);
#else
    return timegm(&wall_time);
#endif
}

// Returns the offset of the host's own time zone at `when`, from the C runtime.
//
// Abseil resolves a zone from a zoneinfo database on disk, which a Windows host
// does not have; there it reports UTC for every zone, the host's included. The
// C runtime knows the host's zone on every platform.
UtcOffset HostUtcOffsetAt(const absl::Time when) {
    const std::time_t utc_seconds = absl::ToTimeT(when);
    std::optional<std::tm> local = HostLocalTime(utc_seconds);
    if (!local.has_value()) {
        return {};
    }
    const bool is_dst = local->tm_isdst > 0;
    // The local wall time read as if it were UTC is ahead of `when` by the offset.
    const std::time_t local_read_as_utc = ReadAsUtc(*local);
    return {.seconds = static_cast<int64_t>(local_read_as_utc) - static_cast<int64_t>(utc_seconds),
            .is_dst = is_dst};
}

// Returns the zone whose offset NITZ reports, or nullopt for the host's own
// zone as the C runtime sees it.
std::optional<absl::TimeZone> ResolveTimeZone(const LegacyModemConfig& config) {
    if (config.time_zone_override.has_value()) {
        return config.time_zone_override;
    }
    if (config.timezone.empty()) {
        return std::nullopt;
    }
    absl::TimeZone loaded;
    if (absl::LoadTimeZone(config.timezone, &loaded)) {
        return loaded;
    }
    LOG(INFO) << "LegacyModem: this host has no zoneinfo data for '" << config.timezone
              << "'; NITZ reports the UTC offset of the host's own time zone.";
    return std::nullopt;
}

std::string_view MilestoneName(const ModemMilestone milestone) {
    switch (milestone) {
    case ModemMilestone::kFirstAtLine:
        return "first AT line received";
    case ModemMilestone::kRadioOn:
        return "radio powered on";
    case ModemMilestone::kImsiRead:
        return "IMSI read";
    case ModemMilestone::kRegistrationAnswered:
        return "registration answered";
    case ModemMilestone::kDataCallUp:
        return "data call active";
    }
    return "unknown milestone";
}

bool IsSimpleOkCommand(const std::string_view cmd) {
    static constexpr std::string_view kExactOkCommands[] = {
        "E0Q0V1",  "S0=0",    "+CMEE=0",     "+CMEE=1",         "+CMEE=2",       "+CMOD=0",
        "+CMUT=0", "+CMUT=1", "+CSSN=0,1",   "+COLP=0",         "+CSCS=\"HEX\"", "+CUSD=1",
        "+CUSD=2", "+CCWA=1", "+CGEREP=1,0", "+CNMI=1,2,2,1,1", "+CLCC",         "%CPHS=1",
        "%CTZV=1", "%CPI=3",  "%CSTAT=1",
    };
    for (const std::string_view candidate : kExactOkCommands) {
        if (cmd == candidate) {
            return true;
        }
    }
    return absl::StartsWith(cmd, "%CPRIM=") || absl::StartsWith(cmd, "%DATA=");
}

}  // namespace

LegacyModem::LegacyModem(LegacyModemConfig config)
        : clock_(config.clock)
        , sim_card_(std::make_unique<SimCard>(config.sim_present, config.base_port))
        , network_state_(std::make_unique<NetworkState>())
        , data_contexts_(std::make_unique<DataContexts>(config.legacy_wifi))
        , escaped_timezone_(EscapeZoneinfoForNitz(config.timezone))
        , time_zone_(ResolveTimeZone(config))
        , snapshot_update_time_(config.snapshot_update_time) {}

LegacyModem::~LegacyModem() = default;

std::optional<std::string> LegacyModem::ProcessCommand(const std::string_view line) {
    if (!absl::StartsWith(line, "AT") || line.size() == 2U) {
        return std::nullopt;
    }

    absl::MutexLock lock(&mu_);
    LogMilestoneLocked(ModemMilestone::kFirstAtLine);
    return DispatchCommandLocked(line.substr(2U));
}

std::string LegacyModem::ProcessSmsPdu(const std::string_view /*pdu*/) {
    return "ERROR: UNSUPPORTED";
}

uint64_t LegacyModem::RegisterUnsolicitedSink(UnsolicitedSink sink) {
    std::shared_ptr<const UnsolicitedSink> new_sink =
            sink ? std::make_shared<const UnsolicitedSink>(std::move(sink)) : nullptr;
    std::shared_ptr<const UnsolicitedSink> old_sink;
    uint64_t id = 0U;
    {
        absl::MutexLock lock(&mu_);
        id = next_sink_id_++;
        active_sink_id_ = id;
        old_sink = std::exchange(active_sink_, std::move(new_sink));
        logged_milestones_ = 0U;
    }
    // `old_sink` destructs outside `mu_` to preserve the leaf-lock invariant.
    return id;
}

void LegacyModem::UnregisterUnsolicitedSink(const uint64_t sink_id) {
    std::shared_ptr<const UnsolicitedSink> old_sink;
    {
        absl::MutexLock lock(&mu_);
        if (active_sink_id_ == sink_id) {
            active_sink_id_ = 0U;
            old_sink = std::move(active_sink_);
        }
    }
    // `old_sink` destructs outside `mu_` to preserve the leaf-lock invariant.
}

void LegacyModem::OnSnapshotLoaded() {
    absl::MutexLock lock(&mu_);
    skip_init_time_update_ = !snapshot_update_time_;
}

void LegacyModem::SendUnsolicitedTimeUpdate() {
    std::shared_ptr<const UnsolicitedSink> sink;
    std::string payload;
    {
        absl::MutexLock lock(&mu_);
        sink = active_sink_;
        if (sink == nullptr) {
            return;
        }
        const absl::Time now = clock_.TimeNow();
        payload = absl::StrCat(FormatNitzLineLocked(now), "\r");
        last_signal_query_time_ = now;
        nitz_sent_ = true;
    }
    (*sink)(payload);
}

RadioState LegacyModem::GetRadioState() const {
    absl::MutexLock lock(&mu_);
    return radio_state_;
}

bool LegacyModem::IsPhysicalChannelConfigEnabled() const {
    absl::MutexLock lock(&mu_);
    return phys_channel_cfg_enabled_;
}

std::string LegacyModem::FormatNitzLine(const absl::Time now) const {
    absl::MutexLock lock(&mu_);
    return FormatNitzLineLocked(now);
}

std::optional<std::string> LegacyModem::DispatchCommandLocked(const std::string_view cmd) {
    if (IsSimpleOkCommand(cmd)) {
        return std::string("OK");
    }
    if (cmd == "+CFUN?") {
        return absl::StrFormat("+CFUN: %d\rOK", static_cast<int>(radio_state_));
    }
    if (absl::StartsWith(cmd, "+CFUN=")) {
        return HandleRadioPowerLocked(cmd.substr(6U));
    }
    if (cmd == "+CMGF=0") {
        // The RIL sends this command at the end of its initialization.
        const absl::Time now = clock_.TimeNow();
        last_signal_query_time_ = now;
        nitz_sent_ = true;
        if (std::exchange(skip_init_time_update_, false)) {
            return std::string("OK");
        }
        return absl::StrCat(FormatNitzLineLocked(now), "\rOK");
    }
    if (cmd == "+CGSN") {
        return absl::StrCat(kDefaultImei, "\rOK");
    }
    if (cmd == "+CSMS=1") {
        return std::string("+CSMS: 1, 1, 1\rOK");
    }
    if (cmd == "+CNMI?") {
        return std::string("+CNMI: 1,2,2,1,1\rOK");
    }
    if (cmd == "+MAI") {
        return absl::StrCat(kDefaultModemActivityInfo, "\rOK");
    }
    if (cmd == "%CGFPCCFG=1") {
        phys_channel_cfg_enabled_ = true;
        return std::string("OK");
    }
    if (cmd == "%CGFPCCFG=0") {
        phys_channel_cfg_enabled_ = false;
        return std::string("OK");
    }
    if (cmd == "+CPIN?") {
        return sim_card_->HandlePinQuery();
    }
    if (absl::StartsWith(cmd, "+CPIN=")) {
        return sim_card_->HandlePinCommand(cmd.substr(6U));
    }
    if (cmd == "+CIMI") {
        bool imsi_ok = false;
        std::string resp = sim_card_->HandleImsi(&imsi_ok);
        if (imsi_ok) {
            LogMilestoneLocked(ModemMilestone::kImsiRead);
        }
        return resp;
    }
    if (absl::StartsWith(cmd, "+CRSM=")) {
        return sim_card_->HandleCrsm(cmd.substr(6U));
    }
    if (absl::StartsWith(cmd, "+CSIM=")) {
        return sim_card_->HandleCsim(cmd.substr(6U));
    }
    if (absl::StartsWith(cmd, "+CRRSTR=")) {
        return sim_card_->HandleCarrierRestrictions(cmd.substr(8U));
    }
    if (absl::StartsWith(cmd, "+CCHO=")) {
        return sim_card_->HandleOpenLogicalChannel(cmd.substr(6U));
    }
    if (absl::StartsWith(cmd, "+CCHC=")) {
        return sim_card_->HandleCloseLogicalChannel(cmd.substr(6U));
    }
    if (absl::StartsWith(cmd, "+CGLA=")) {
        return sim_card_->HandleTransmitLogicalChannel(cmd.substr(6U));
    }
    if (absl::StartsWith(cmd, "+CTEC")) {
        return network_state_->HandleTechnology(cmd.substr(5U));
    }
    if (absl::StartsWith(cmd, "+CREG")) {
        bool queried = false;
        std::string resp = network_state_->HandleVoiceRegistration(cmd.substr(5U), &queried);
        if (queried) {
            LogMilestoneLocked(ModemMilestone::kRegistrationAnswered);
        }
        return resp;
    }
    if (absl::StartsWith(cmd, "+CGREG")) {
        bool queried = false;
        std::string resp = network_state_->HandleDataRegistration(
                cmd.substr(6U), phys_channel_cfg_enabled_, &queried);
        if (queried) {
            LogMilestoneLocked(ModemMilestone::kRegistrationAnswered);
        }
        return resp;
    }
    if (cmd == kCopsCompoundQuery) {
        return network_state_->HandleOperatorCompoundQuery(radio_state_ == RadioState::kOn);
    }
    if (absl::StartsWith(cmd, "+COPS")) {
        return network_state_->HandleOperatorSelection(cmd.substr(5U),
                                                       radio_state_ == RadioState::kOn);
    }
    if (cmd == "+CSQ") {
        std::string out;
        if (std::optional<std::string> nitz = ConsumePendingNitzLocked(clock_.TimeNow());
            nitz.has_value()) {
            absl::StrAppend(&out, *nitz, "\r");
        }
        if (phys_channel_cfg_enabled_) {
            absl::StrAppend(
                    &out, data_contexts_->FormatPhysicalChannelConfigs(
                                  network_state_->EffectiveDataNetwork(phys_channel_cfg_enabled_)));
        }
        absl::StrAppend(&out, network_state_->FormatSignalStrengthLine(), "\rOK");
        return out;
    }
    if (absl::StartsWith(cmd, "+CGDCONT")) {
        return data_contexts_->HandleDefineContext(cmd.substr(8U));
    }
    if (absl::StartsWith(cmd, "+CGACT")) {
        return data_contexts_->HandleActivateContext(cmd.substr(6U));
    }
    if (absl::StartsWith(cmd, "+CGQREQ=") || absl::StartsWith(cmd, "+CGQMIN=")) {
        return std::string("OK");
    }
    if (absl::StartsWith(cmd, "D*99")) {
        bool activated = false;
        std::string resp = data_contexts_->HandleDataDial(cmd.substr(1U), &activated);
        if (activated) {
            LogMilestoneLocked(ModemMilestone::kDataCallUp);
        }
        return resp;
    }
    if (std::optional<std::string> cdma = network_state_->HandleCdmaShim(cmd); cdma.has_value()) {
        return *cdma;
    }
    return std::string("ERROR: UNSUPPORTED");
}

std::string LegacyModem::HandleRadioPowerLocked(const std::string_view args) {
    if (args == "0") {
        radio_state_ = RadioState::kOff;
        return "OK";
    }
    if (args == "1") {
        radio_state_ = RadioState::kOn;
        LogMilestoneLocked(ModemMilestone::kRadioOn);
        return "OK";
    }
    return "ERROR: BAD COMMAND";
}

std::string LegacyModem::FormatNitzLineLocked(const absl::Time now) const {
    const absl::TimeZone::CivilInfo utc = absl::UTCTimeZone().At(now);
    const UtcOffset local =
            time_zone_.has_value() ? UtcOffsetIn(*time_zone_, now) : HostUtcOffsetAt(now);

    const int64_t year_mod = utc.cs.year() % 100;
    const int year_2digit = static_cast<int>(year_mod < 0 ? year_mod + 100 : year_mod);
    const int64_t offset_quarters = local.seconds / kSecondsPerQuarterHour;
    const char sign = offset_quarters < 0 ? '-' : '+';
    const int64_t abs_quarters = offset_quarters < 0 ? -offset_quarters : offset_quarters;
    const int dst = local.is_dst ? 1 : 0;

    std::string line = absl::StrFormat("%%CTZV: %02d/%02d/%02d:%02d:%02d:%02d%c%d:%d", year_2digit,
                                       utc.cs.month(), utc.cs.day(), utc.cs.hour(), utc.cs.minute(),
                                       utc.cs.second(), sign, abs_quarters, dst);
    if (!escaped_timezone_.empty()) {
        absl::StrAppend(&line, ":", escaped_timezone_);
    }
    return line;
}

std::optional<std::string> LegacyModem::ConsumePendingNitzLocked(const absl::Time now) {
    const bool wake_elapsed = last_signal_query_time_ != absl::InfinitePast() &&
                              (now - last_signal_query_time_ > kWakeNitzThreshold);
    last_signal_query_time_ = now;
    if (!nitz_sent_ || wake_elapsed) {
        nitz_sent_ = true;
        return FormatNitzLineLocked(now);
    }
    return std::nullopt;
}

void LegacyModem::LogMilestoneLocked(const ModemMilestone milestone) {
    const uint8_t bit = static_cast<uint8_t>(1U << static_cast<uint8_t>(milestone));
    if ((logged_milestones_ & bit) != 0U) {
        return;
    }
    logged_milestones_ |= bit;
    LOG(INFO) << "LegacyModem: " << MilestoneName(milestone);
}

}  // namespace goldfish::legacy
