//
// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "goldfish/modem_simulator/modem_simulator_client.h"

#include <sys/types.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"

#include "android/status/status_macros.h"
#include "common/libs/fs/shared_buf.h"
#include "common/libs/fs/shared_select.h"
#include "goldfish/gsm/sms.h"
#include "goldfish/parsing/hexbin.h"

namespace goldfish::modem_simulator {
using cuttlefish::SharedFD;
using cuttlefish::WriteAll;

using ::goldfish::gsm::SmsPdu;
using ::goldfish::gsm::SmsPdusFromBinary;
using ::goldfish::gsm::SmsPdusFromUtf8;
using ::goldfish::parsing::BinToHex;

using Call = IModemSimulatorClient::Call;
using CellInfo = IModemSimulatorClient::CellInfo;

namespace {

unsigned ToPercentage(const IModemSimulatorClient::SignalStrength ss) {
    switch (ss) {
    case IModemSimulatorClient::SignalStrength::NONE_OR_UNKNOWN:
        return 0;

    case IModemSimulatorClient::SignalStrength::POOR:
        return 25;

    case IModemSimulatorClient::SignalStrength::MODERATE:
        return 50;

    case IModemSimulatorClient::SignalStrength::GOOD:
        return 75;

    case IModemSimulatorClient::SignalStrength::GREAT:
        return 100;
    }

    return 0;
}

unsigned RssiToPercentage(const int32_t rssi) {
    if (rssi <= 0 || rssi == IModemSimulatorClient::kUnknownAsuRssi) {
        return 0;
    }
    const int32_t clamped = std::min<int32_t>(rssi, IModemSimulatorClient::kMaxAsuRssi);
    return static_cast<unsigned>((clamped * 100) / IModemSimulatorClient::kMaxAsuRssi);
}

unsigned ToInt(const IModemSimulatorClient::CellStandard cs) {
    switch (cs) {  // see network_service.h
    case IModemSimulatorClient::CellStandard::UNKNOWN:
    case IModemSimulatorClient::CellStandard::GSM:
    case IModemSimulatorClient::CellStandard::HSCSD:
    case IModemSimulatorClient::CellStandard::GPRS:
    case IModemSimulatorClient::CellStandard::EDGE:
        return 1U << 0;  // GSM

    case IModemSimulatorClient::CellStandard::UMTS:
    case IModemSimulatorClient::CellStandard::HSDPA:
        return 1U << 1;  // WCDMA

    case IModemSimulatorClient::CellStandard::LTE:
        return 1U << 5;  // LTE

    case IModemSimulatorClient::CellStandard::FULL:
    case IModemSimulatorClient::CellStandard::NR_5G:
        return 1U << 6;  // 5G
    }

    return 1U << 0;  // GSM
}

// Maps CellStatus to cuttlefish::NetworkService::RegistrationState (3GPP TS 27.007 +CREG/+CGREG):
// 0 = UNREGISTERED, 1 = HOME, 2 = SEARCHING, 3 = DENIED, 4 = UNKNOWN, 5 = ROAMING.
unsigned ToRegistrationStateInt(const IModemSimulatorClient::CellStatus cs) {
    switch (cs) {
    case IModemSimulatorClient::CellStatus::UNREGISTERED:
        return 0;
    case IModemSimulatorClient::CellStatus::HOME:
        return 1;
    case IModemSimulatorClient::CellStatus::SEARCHING:
        return 2;
    case IModemSimulatorClient::CellStatus::DENIED:
        return 3;
    case IModemSimulatorClient::CellStatus::UNKNOWN:
        return 4;
    case IModemSimulatorClient::CellStatus::ROAMING:
        return 5;
    }

    return 4;
}

ModemSimulatorClient::ModemCallState ToModemCallState(const IModemSimulatorClient::CallState cs) {
    switch (cs) {
    case IModemSimulatorClient::CallState::UNSPECIFIED:
        return ModemSimulatorClient::ModemCallState::HANGUP;
    case IModemSimulatorClient::CallState::ACTIVE:
        return ModemSimulatorClient::ModemCallState::ACTIVE;
    case IModemSimulatorClient::CallState::HELD:
        return ModemSimulatorClient::ModemCallState::HELD;
    case IModemSimulatorClient::CallState::DIALING:
        return ModemSimulatorClient::ModemCallState::DIALING;
    case IModemSimulatorClient::CallState::ALERTING:
        return ModemSimulatorClient::ModemCallState::ALERTING;
    case IModemSimulatorClient::CallState::INCOMING:
        return ModemSimulatorClient::ModemCallState::INCOMING;
    case IModemSimulatorClient::CallState::WAITING:
        return ModemSimulatorClient::ModemCallState::WAITING;
    }

    return ModemSimulatorClient::ModemCallState::HANGUP;
}

IModemSimulatorClient::CallState ToCallState(const ModemSimulatorClient::ModemCallState mcs) {
    switch (mcs) {
    case ModemSimulatorClient::ModemCallState::ACTIVE:
        return IModemSimulatorClient::CallState::ACTIVE;
    case ModemSimulatorClient::ModemCallState::HELD:
        return IModemSimulatorClient::CallState::HELD;
    case ModemSimulatorClient::ModemCallState::DIALING:
        return IModemSimulatorClient::CallState::DIALING;
    case ModemSimulatorClient::ModemCallState::ALERTING:
        return IModemSimulatorClient::CallState::ALERTING;
    case ModemSimulatorClient::ModemCallState::INCOMING:
        return IModemSimulatorClient::CallState::INCOMING;
    case ModemSimulatorClient::ModemCallState::WAITING:
        return IModemSimulatorClient::CallState::WAITING;
    case ModemSimulatorClient::ModemCallState::HANGUP:
        return IModemSimulatorClient::CallState::UNSPECIFIED;
    }

    return IModemSimulatorClient::CallState::UNSPECIFIED;
}

CellInfo DefaultCellInfo() {
    return CellInfo{
        .identity =
                {
                    .operatorLong = "Android Virtual Operator",
                    .operatorShort = "Android",
                },
        .standard = IModemSimulatorClient::CellStandard::LTE,
        .voiceStatus = IModemSimulatorClient::CellStatus::HOME,
        .dataStatus = IModemSimulatorClient::CellStatus::HOME,
        .signalStrength = IModemSimulatorClient::SignalStrength::GOOD,
        .rssi = std::nullopt,
        .meterStatus = IModemSimulatorClient::MeterStatus::METERED,
        .simStatus = IModemSimulatorClient::SimStatus::PRESENT,
    };
}

std::string_view ExtractModemCommandName(const std::string_view req) {
    const size_t end = req.find_first_of(":=\r");
    return end == std::string_view::npos ? req : req.substr(0, end);
}

absl::Status SendModemRequest(SharedFD& socket, const std::string_view req) {
    VLOG(2) << "Sending modem request:" << req;
    const ssize_t bytes_written = WriteAll(socket, req);
    if (bytes_written != static_cast<ssize_t>(req.size())) {
        return absl::InternalError(
                absl::StrCat("Failed to send '", ExtractModemCommandName(req), "' command (",
                             req.size(), " bytes) to the modem simulator (wrote ", bytes_written,
                             " bytes). Verify that the modem simulator connection is still open."));
    }
    return absl::OkStatus();
}

void FlushModemSocket(SharedFD&) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

absl::StatusOr<SharedFD> ConnectToSimulator(const int serverPort) {
    SharedFD socket = SharedFD::SocketLocalClient(serverPort);
    if (!socket) {
        return absl::UnavailableError(absl::StrCat(
                "Failed to connect to modem simulator on port ", serverPort,
                " over IPv4 or IPv6. Verify that the modem simulator service is running and "
                "listening on that port."));
    }

    using namespace std::literals::string_view_literals;

    // Send the "REM0" registration sequence to attach as a remote client
    absl::Status status = SendModemRequest(socket, "REM0"sv);
    if (!status.ok()) {
        return status;
    }

    return socket;
}

absl::Status SetSignalStrengthPercent(SharedFD& socket, const unsigned percent) {
    using namespace std::literals::string_view_literals;
    const std::string req = absl::StrCat("AT+REMOTESIGNAL: "sv, percent, "\r"sv);
    return SendModemRequest(socket, req);
}

absl::Status SetCellStandard(SharedFD& socket, const IModemSimulatorClient::CellStandard cs) {
    using namespace std::literals::string_view_literals;
    const std::string req = absl::StrCat("AT+REMOTECTEC: "sv, ToInt(cs), "\r"sv);
    return SendModemRequest(socket, req);
}

absl::Status SetRegistrationStatus(SharedFD& socket, const IModemSimulatorClient::CellStatus cs) {
    using namespace std::literals::string_view_literals;
    const std::string req =
            absl::StrCat("AT+REMOTEREG: "sv, ToRegistrationStateInt(cs), "\r"sv);
    return SendModemRequest(socket, req);
}

absl::Status SendSmsPdus(const int serverPort, const std::vector<SmsPdu>& pdus) {
    ASSIGN_OR_RETURN(SharedFD socket, ConnectToSimulator(serverPort));

    for (const SmsPdu& pdu : pdus) {
        using namespace std::literals::string_view_literals;
        const std::string req = absl::StrCat("AT+REMOTESMS="sv, BinToHex(pdu.data), "\r"sv);

        RETURN_IF_ERROR(SendModemRequest(socket, req));
    }

    FlushModemSocket(socket);
    return absl::OkStatus();
}

absl::StatusOr<SharedFD> SendCallRequest(const int serverPort,
                                         const ModemSimulatorClient::ModemCallState mcs,
                                         const std::string_view number) {
    ASSIGN_OR_RETURN(SharedFD socket, ConnectToSimulator(serverPort));

    using namespace std::literals::string_view_literals;
    const std::string req = absl::StrCat("AT+REMOTECALL="sv, static_cast<unsigned>(mcs),
                                         ",0,0,\""sv, number, "\",129\r"sv);

    RETURN_IF_ERROR(SendModemRequest(socket, req));
    return socket;
}

}  // namespace

ModemSimulatorClient::ModemCall::ModemCall(SharedFD modemConn) {
    SharedFD cancelListener;
    if (!SharedFD::Pipe(&cancelListener, &cancelator_)) {
        LOG(FATAL) << "Could not create a pipe";
    }

    socketThread_ = std::thread(
            [this, modemConn = std::move(modemConn), cancelListener = std::move(cancelListener)]() {
                std::string requestBuf;

                while (true) {
                    cuttlefish::SharedFDSet readSet;
                    readSet.Set(modemConn);
                    readSet.Set(cancelListener);

                    const int nfds = cuttlefish::Select(&readSet, nullptr, nullptr, nullptr);
                    if (nfds < 0) {
                        break;
                    }
                    if (nfds == 0) {
                        continue;
                    }

                    if (readSet.IsSet(modemConn)) {
                        if (!ProcessCallData(modemConn, requestBuf)) {
                            break;
                        }
                    } else if (readSet.IsSet(cancelListener)) {
                        break;
                    }
                }

                const absl::MutexLock lock(mtx_);
                state_ = ModemCallState::HANGUP;
            });
}

ModemSimulatorClient::ModemCall::~ModemCall() {
    cancelator_->Write("q", 1);
    socketThread_.join();
}

bool ModemSimulatorClient::ModemCall::ProcessCallData(const cuttlefish::SharedFD& socket,
                                                      std::string& requestBuf) {
    char buf[64];
    const ssize_t nBytes = socket->Read(buf, sizeof(buf));
    if (nBytes <= 0) {
        return false;
    }

    for (size_t i = 0; i < static_cast<size_t>(nBytes); ++i) {
        const char c = buf[i];
        if (c == '\n') {
            continue;
        }
        if (c == '\r') {
            std::string line = std::move(requestBuf);
            requestBuf.clear();
            if (!ProcessRequest(std::move(line))) {
                return false;
            }
            continue;
        }
        if (requestBuf.size() >= kMaxRequestSize) {
            return false;
        }
        requestBuf.push_back(c);
    }

    return true;
}

bool ModemSimulatorClient::ModemCall::ProcessRequest(std::string request) {
    const std::string_view trimmed = absl::StripAsciiWhitespace(request);
    if (trimmed.empty() || trimmed == "OK") {
        return true;
    }
    if (trimmed == "KO") {
        return false;
    }

    constexpr std::string_view kRemoteCallPrefix = "AT+REMOTECALL=";
    if (absl::StartsWith(trimmed, kRemoteCallPrefix)) {
        std::string_view rest = trimmed.substr(kRemoteCallPrefix.size());
        const size_t comma = rest.find(',');
        if (comma != std::string_view::npos) {
            rest = rest.substr(0, comma);
        }
        int remote_state = -1;
        if (absl::SimpleAtoi(rest, &remote_state) && remote_state >= 0 &&
            remote_state <= static_cast<int>(ModemCallState::HANGUP)) {
            const auto new_state = static_cast<ModemCallState>(remote_state);
            if (new_state == ModemCallState::HANGUP) {
                return false;
            }
            UpdateState(new_state);
            return true;
        }
    }

    return true;
}

void ModemSimulatorClient::ModemCall::UpdateState(const ModemCallState mcs) {
    const absl::MutexLock lock(mtx_);
    if (state_ != ModemCallState::HANGUP) {
        state_ = mcs;
        if (mcs == ModemCallState::HANGUP) {
            cancelator_->Write("q", 1);
        }
    }
}

ModemSimulatorClient::ModemCallState ModemSimulatorClient::ModemCall::GetState() const {
    const absl::MutexLock lock(mtx_);
    return state_;
}

ModemSimulatorClient::ModemSimulatorClient(int serverPort)
        : cell_info_(DefaultCellInfo()), serverPort_(serverPort) {}

void ModemSimulatorClient::PruneHungUpCallsLocked() {
    for (auto it = calls_.begin(); it != calls_.end();) {
        if (it->second->GetState() == ModemCallState::HANGUP) {
            calls_.erase(it++);
        } else {
            ++it;
        }
    }
}

absl::StatusOr<CellInfo> ModemSimulatorClient::SetCellInfo(const CellInfo& ci) {
    ASSIGN_OR_RETURN(SharedFD socket, ConnectToSimulator(serverPort_));

    if (ci.standard != CellStandard::UNKNOWN) {
        RETURN_IF_ERROR(SetCellStandard(socket, ci.standard));
    }

    if (ci.voiceStatus != CellStatus::UNKNOWN) {
        RETURN_IF_ERROR(SetRegistrationStatus(socket, ci.voiceStatus));
    } else if (ci.dataStatus != CellStatus::UNKNOWN) {
        RETURN_IF_ERROR(SetRegistrationStatus(socket, ci.dataStatus));
    }

    if (ci.signalStrength.has_value()) {
        RETURN_IF_ERROR(SetSignalStrengthPercent(socket, ToPercentage(*ci.signalStrength)));
    } else if (ci.rssi.has_value()) {
        RETURN_IF_ERROR(SetSignalStrengthPercent(socket, RssiToPercentage(*ci.rssi)));
    }

    FlushModemSocket(socket);

    const absl::MutexLock lock(mtx_);
    cell_info_.MergeFrom(ci);
    return cell_info_;
}

absl::StatusOr<CellInfo> ModemSimulatorClient::GetCellInfo() {
    const absl::MutexLock lock(mtx_);
    return cell_info_;
}

absl::StatusOr<Call> ModemSimulatorClient::CreateCall(const Call& call) {
    {
        const absl::MutexLock lock(mtx_);
        PruneHungUpCallsLocked();
        if (calls_.contains(call.number)) {
            return absl::AlreadyExistsError(absl::StrCat(
                    "Failed to create incoming call for '", call.number,
                    "': an active call with this caller is already in progress. Use updateCall to "
                    "change its state or deleteCall to end it first."));
        }
    }

    ASSIGN_OR_RETURN(SharedFD activeCall,
                     SendCallRequest(serverPort_, ModemCallState::INCOMING, call.number));

    const absl::MutexLock lock(mtx_);
    PruneHungUpCallsLocked();
    const auto [where, inserted] = calls_.try_emplace(call.number);
    if (!inserted) {
        return absl::AlreadyExistsError(absl::StrCat(
                "Failed to create incoming call for '", call.number,
                "': an active call with this caller is already in progress. Use updateCall to "
                "change its state or deleteCall to end it first."));
    }

    where->second = std::make_unique<ModemCall>(std::move(activeCall));

    Call result = call;
    result.state = IModemSimulatorClient::CallState::ACTIVE;
    return result;
}

absl::StatusOr<Call> ModemSimulatorClient::UpdateCall(const Call& call) {
    if (call.state == CallState::UNSPECIFIED) {
        return absl::InvalidArgumentError(
                "Failed to update call: call state is CallState::UNSPECIFIED (0). Specify an "
                "active call state such as ACTIVE, HELD, DIALING, ALERTING, INCOMING, or "
                "WAITING.");
    }

    const ModemCallState mcs = ToModemCallState(call.state);
    ASSIGN_OR_RETURN(SharedFD socket, SendCallRequest(serverPort_, mcs, call.number));
    FlushModemSocket(socket);

    const absl::MutexLock lock(mtx_);
    PruneHungUpCallsLocked();
    const auto i = calls_.find(call.number);
    if (i == calls_.end()) {
        return absl::NotFoundError(absl::StrCat(
                "Failed to update call for '", call.number,
                "': no active call found for this caller. Use createCall to start a call first "
                "or listCalls to inspect active calls."));
    }

    i->second->UpdateState(mcs);
    return call;
}

absl::Status ModemSimulatorClient::DeleteCall(const Call& call) {
    {
        const absl::MutexLock lock(mtx_);
        PruneHungUpCallsLocked();
        if (!calls_.contains(call.number)) {
            return absl::NotFoundError(absl::StrCat(
                    "Failed to delete call for '", call.number,
                    "': no active call found for this caller. Use listCalls to inspect active "
                    "calls."));
        }
    }

    ASSIGN_OR_RETURN(SharedFD socket,
                     SendCallRequest(serverPort_, ModemCallState::HANGUP, call.number));
    FlushModemSocket(socket);

    const absl::MutexLock lock(mtx_);
    calls_.erase(call.number);
    PruneHungUpCallsLocked();
    return absl::OkStatus();
}

absl::StatusOr<std::vector<Call>> ModemSimulatorClient::ListCalls() {
    std::vector<Call> result;

    const absl::MutexLock lock(mtx_);
    PruneHungUpCallsLocked();
    result.reserve(calls_.size());

    for (const auto& kv : calls_) {
        Call call = {
            .number = kv.first,
            .direction = CallDirection::INBOUND,
            .state = ToCallState(kv.second->GetState()),
        };

        result.push_back(std::move(call));
    }

    return result;
}

absl::Status ModemSimulatorClient::ReceiveSmsUtf8(const std::string_view sender,
                                                  const std::string_view message) {
    ASSIGN_OR_RETURN(auto pdus, SmsPdusFromUtf8(sender, message));
    return SendSmsPdus(serverPort_, pdus);
}

absl::Status ModemSimulatorClient::ReceiveSmsEncoded(std::vector<uint8_t> binary) {
    ASSIGN_OR_RETURN(auto pdus, SmsPdusFromBinary(std::move(binary)));
    return SendSmsPdus(serverPort_, pdus);
}

absl::Status ModemSimulatorClient::UpdateClock() {
    ASSIGN_OR_RETURN(SharedFD socket, ConnectToSimulator(serverPort_));

    using namespace std::literals::string_view_literals;
    RETURN_IF_ERROR(SendModemRequest(socket, "AT+REMOTETIMEUPDATE: \r"sv));
    FlushModemSocket(socket);
    return absl::OkStatus();
}

absl::Status ModemSimulatorClient::OnSnapshotLoaded() {
    ASSIGN_OR_RETURN(SharedFD socket, ConnectToSimulator(serverPort_));

    using namespace std::literals::string_view_literals;
    // Send all commands in a single write so ChannelMonitor::ReadCommand()
    // receives and dispatches the full sequence before the remote client closes.
    RETURN_IF_ERROR(SendModemRequest(
            socket, "AT+CREG=2\rAT+CGREG=2\rAT+CEREG=2\rAT+REMOTECFUN=1\r"sv));
    FlushModemSocket(socket);
    return absl::OkStatus();
}

}  // namespace goldfish::modem_simulator
