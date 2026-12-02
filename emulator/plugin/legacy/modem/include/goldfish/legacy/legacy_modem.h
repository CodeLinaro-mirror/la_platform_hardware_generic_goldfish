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

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock_interface.h"
#include "absl/time/time.h"

namespace goldfish::legacy {

class DataContexts;
class NetworkState;
class SimCard;

/**
 * @brief Power state of the legacy virtual radio (`AT+CFUN`).
 */
enum class RadioState : uint8_t {
    kOff = 0,  ///< Radio powered down (`+CFUN: 0`).
    kOn = 1,   ///< Radio powered on (`+CFUN: 1`).
};

/**
 * @brief Boot and telephony milestones logged once per guest connection.
 */
enum class ModemMilestone : uint8_t {
    kFirstAtLine = 0,           ///< First non-empty AT command line received.
    kRadioOn = 1,               ///< Guest powered the radio on (`AT+CFUN=1`).
    kImsiRead = 2,              ///< Guest queried the SIM IMSI (`AT+CIMI`).
    kRegistrationAnswered = 3,  ///< Guest queried registration state (`AT+CREG?`/`AT+CGREG?`).
    kDataCallUp = 4,            ///< Guest activated a PDP data context (`AT+CGDCONT=`/`ATD*99`).
};

/**
 * @brief Configuration for `LegacyModem`.
 */
struct LegacyModemConfig {
    /// Injectable wall clock (must outlive `LegacyModem`); defaults to
    /// `absl::Clock::GetRealClock()`.
    absl::Clock& clock = absl::Clock::GetRealClock();
    /// IANA zoneinfo name appended to NITZ `%CTZV:` (e.g. `"America/Los_Angeles"`).
    /// Empty omits the zone name suffix.
    std::string timezone;
    /// Explicit timezone for NITZ UTC offset and DST calculation. When unset,
    /// `LegacyModem` loads `timezone` from the host's zoneinfo database. Where
    /// that fails (a Windows host has no such database) or `timezone` is empty,
    /// the offset and DST flag are those of the host's own zone, from the C
    /// runtime.
    std::optional<absl::TimeZone> time_zone_override;
    /// Emulator console port used to synthesize the default SIM MSISDN
    /// (`+1555521<port % 10000>`).
    int base_port = 5554;
    /// Whether a SIM card is inserted initially.
    bool sim_present = true;
    /// Whether legacy guest WiFi (`qemu.wifi=1`) is enabled; selects
    /// `192.168.200.2/24` instead of `10.0.2.15/24` in `+CGDCONT?`.
    bool legacy_wifi = false;
    /// Whether the guest gets the time (NITZ `%CTZV:`) when its RIL initializes
    /// the modem again after a snapshot load; see `OnSnapshotLoaded()`.
    bool snapshot_update_time = true;
};

/**
 * @brief Thread-safe AT modem simulator for legacy Android RILs (API 24-30).
 *
 * Implements the legacy Goldfish AT dialect expected by Android API 24-30
 * `libreference-ril.so` and `libgoldfish-ril.so` over `pipe:qemud:gsm`.
 *
 * Locking invariant: the internal mutex `mu_` is a leaf lock and is never held
 * while invoking or destroying an unsolicited output sink.
 */
class LegacyModem final {
  public:
    /// Callback delivering unsolicited AT wire text (already CR-terminated).
    using UnsolicitedSink = absl::AnyInvocable<void(std::string_view) const>;

    /**
     * @brief Constructs a modem initialized with radio off (`+CFUN: 0`).
     *
     * @param config Initial modem parameters, timezone, and optional test clock.
     */
    explicit LegacyModem(LegacyModemConfig config);

    ~LegacyModem();

    LegacyModem(const LegacyModem&) = delete;
    LegacyModem& operator=(const LegacyModem&) = delete;

    /**
     * @brief Processes one CR/LF-stripped AT command line.
     *
     * Lines that do not start with `"AT"` or consist of bare `"AT"` produce no
     * response (`std::nullopt`). All other lines return the wire response
     * without a trailing CR (`0x0D`).
     *
     * @param line Single AT command line without line terminators.
     * @return Wire response text without trailing CR, or `std::nullopt`.
     */
    std::optional<std::string> ProcessCommand(std::string_view line) ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Processes one Ctrl-Z-terminated SMS PDU payload.
     *
     * @param pdu Hex-encoded SMS-SUBMIT PDU payload without trailing Ctrl-Z.
     * @return Wire response text without trailing CR.
     */
    std::string ProcessSmsPdu(std::string_view pdu) ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Registers the active unsolicited output sink for a guest connection.
     *
     * Replaces any previously registered sink and resets per-connection
     * milestone logging so a reconnecting guest (such as after `rild` restart
     * or snapshot load) logs fresh milestones.
     *
     * The sink runs on the thread that produces the unsolicited output, with
     * `mu_` released, so it can run on several threads at once and in any
     * order. A delivery that started before the sink was replaced or
     * unregistered can still be running, or begin, after that call returns, and
     * the sink is destroyed by whichever thread drops its last reference. A
     * sink must therefore own, or hold weakly, everything it touches.
     *
     * @param sink Callback invoked outside `mu_` with unsolicited wire text.
     * @return Unique handle to pass to `UnregisterUnsolicitedSink()`.
     */
    uint64_t RegisterUnsolicitedSink(UnsolicitedSink sink) ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Unregisters the unsolicited sink if @p sink_id is still active.
     *
     * Does not wait for a delivery in progress; see `RegisterUnsolicitedSink()`.
     *
     * @param sink_id Handle returned by `RegisterUnsolicitedSink()`.
     */
    void UnregisterUnsolicitedSink(uint64_t sink_id) ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Tells the modem that a snapshot was loaded.
     *
     * A snapshot load closes the guest's AT channel, so the guest RIL connects
     * and initializes the modem again. It ends that with `AT+CMGF=0`, whose
     * response carries a `%CTZV:` time update. When
     * `LegacyModemConfig::snapshot_update_time` is false, the next `AT+CMGF=0`
     * after this call gets no time update, so the guest keeps the time of the
     * snapshot. Later time updates are not affected.
     */
    void OnSnapshotLoaded() ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Formats and emits an unsolicited `%CTZV:` line to the active sink.
     */
    void SendUnsolicitedTimeUpdate() ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Returns the current radio power state.
     *
     * @return Current `RadioState`.
     */
    RadioState GetRadioState() const ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Returns whether API 30 `%CGFPCCFG:` reporting has been enabled.
     *
     * @return True after the guest has sent `AT%CGFPCCFG=1` without disabling it.
     */
    bool IsPhysicalChannelConfigEnabled() const ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Formats a NITZ `%CTZV:` line for the given instant.
     *
     * @param now Wall-clock instant to format in UTC with local offset and DST.
     * @return Formatted `%CTZV: yy/mm/dd:hh:mm:ss+/-tz:dst[:tzname]` string.
     */
    std::string FormatNitzLine(absl::Time now) const ABSL_LOCKS_EXCLUDED(mu_);

  private:
    std::optional<std::string> DispatchCommandLocked(std::string_view cmd)
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
    std::string HandleRadioPowerLocked(std::string_view args) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
    std::string FormatNitzLineLocked(absl::Time now) const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
    std::optional<std::string> ConsumePendingNitzLocked(absl::Time now)
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
    void LogMilestoneLocked(ModemMilestone milestone) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

    mutable absl::Mutex mu_;
    absl::Clock& clock_;
    std::shared_ptr<const UnsolicitedSink> active_sink_ ABSL_GUARDED_BY(mu_);
    std::unique_ptr<SimCard> sim_card_ ABSL_GUARDED_BY(mu_);
    std::unique_ptr<NetworkState> network_state_ ABSL_GUARDED_BY(mu_);
    std::unique_ptr<DataContexts> data_contexts_ ABSL_GUARDED_BY(mu_);
    std::string escaped_timezone_ ABSL_GUARDED_BY(mu_);
    /// Zone whose offset NITZ reports; nullopt for the host's own zone as the C
    /// runtime sees it.
    std::optional<absl::TimeZone> time_zone_ ABSL_GUARDED_BY(mu_);
    absl::Time last_signal_query_time_ ABSL_GUARDED_BY(mu_) = absl::InfinitePast();
    uint64_t next_sink_id_ ABSL_GUARDED_BY(mu_) = 1U;
    uint64_t active_sink_id_ ABSL_GUARDED_BY(mu_) = 0U;
    uint8_t logged_milestones_ ABSL_GUARDED_BY(mu_) = 0U;
    RadioState radio_state_ ABSL_GUARDED_BY(mu_) = RadioState::kOff;
    bool phys_channel_cfg_enabled_ ABSL_GUARDED_BY(mu_) = false;
    bool snapshot_update_time_ ABSL_GUARDED_BY(mu_) = true;
    /// The next `AT+CMGF=0` gets no time update; see `OnSnapshotLoaded()`.
    bool skip_init_time_update_ ABSL_GUARDED_BY(mu_) = false;
    bool nitz_sent_ ABSL_GUARDED_BY(mu_) = false;
};

}  // namespace goldfish::legacy
