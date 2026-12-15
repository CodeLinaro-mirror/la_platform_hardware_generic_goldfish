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

#include "goldfish/legacy/gsm_pipe_plug.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/check.h"
#include "absl/log/log.h"

namespace goldfish::legacy {
namespace {

constexpr int kLogPeriodSeconds = 10;

}  // namespace

std::shared_ptr<GsmPipePlug> GsmPipePlug::Create(async::EventLoop* const client_loop,
                                                 std::shared_ptr<LegacyModem> modem) {
    return std::make_shared<GsmPipePlug>(Private{}, client_loop, std::move(modem));
}

GsmPipePlug::GsmPipePlug(Private, async::EventLoop* const client_loop,
                         std::shared_ptr<LegacyModem> modem)
        : client_loop_(client_loop), modem_(std::move(modem)) {
    DCHECK(client_loop_ != nullptr);
    DCHECK(modem_ != nullptr);
}

GsmPipePlug::~GsmPipePlug() {
    if (sink_id_ != 0U && modem_ != nullptr) {
        modem_->UnregisterUnsolicitedSink(std::exchange(sink_id_, 0U));
    }
}

void GsmPipePlug::OnConnect() {
    DCHECK(client_loop_->IsOnLoopThread());
    if (closed_) {
        Socket()->Close();
        return;
    }
    guest_connected_ = true;

    std::weak_ptr<GsmPipePlug> weak_self = weak_from_this();
    async::EventLoop* const loop = client_loop_;
    sink_id_ = modem_->RegisterUnsolicitedSink([weak_self, loop](const std::string_view payload) {
        loop->Post([weak_self, data = std::string(payload)]() {
                if (const auto self = weak_self.lock()) {
                    self->SendToGuest(data);
                }
            }).IgnoreError();
    });

    if (!pending_to_modem_.empty()) {
        ProcessGuestBytes(std::exchange(pending_to_modem_, ""));
    }
}

void GsmPipePlug::OnReceive(const std::string_view data) {
    DCHECK(client_loop_->IsOnLoopThread());
    if (closed_ || data.empty()) {
        return;
    }
    if (!guest_connected_) {
        if (data.size() > kMaxPendingToModemBytes ||
            pending_to_modem_.size() > kMaxPendingToModemBytes - data.size()) {
            LOG_EVERY_N_SEC(WARNING, kLogPeriodSeconds)
                    << "GsmPipePlug: closing 'pipe:qemud:gsm' channel because guest sent more "
                       "than "
                    << kMaxPendingToModemBytes << " bytes before connection completed.";
            closed_ = true;
            pending_to_modem_.clear();
            return;
        }
        pending_to_modem_.append(data);
        return;
    }

    ProcessGuestBytes(data);
}

void GsmPipePlug::OnClose() {
    DCHECK(client_loop_->IsOnLoopThread());
    closed_ = true;
    guest_connected_ = false;
    pending_to_modem_.clear();
    framer_.Reset();
    if (sink_id_ != 0U) {
        modem_->UnregisterUnsolicitedSink(std::exchange(sink_id_, 0U));
    }
}

void GsmPipePlug::ProcessGuestBytes(const std::string_view data) {
    const std::string responses = framer_.Feed(
            data, [this](const std::string_view line) { return modem_->ProcessCommand(line); },
            [this](const std::string_view pdu) { return modem_->ProcessSmsPdu(pdu); });
    if (!responses.empty()) {
        SendToGuest(responses);
    }
}

void GsmPipePlug::SendToGuest(const std::string_view data) {
    DCHECK(client_loop_->IsOnLoopThread());
    if (closed_ || !guest_connected_ || data.empty()) {
        return;
    }
    Socket()->Send(data);
}

void RegisterGsmPipeService(devices::IConnectorRegistry* const registry,
                            async::EventLoop* const client_loop, async::EventLoop* const qemu_loop,
                            std::shared_ptr<LegacyModem> modem) {
    DCHECK(registry != nullptr);
    DCHECK(client_loop != nullptr);
    DCHECK(qemu_loop != nullptr);
    DCHECK(modem != nullptr);

    registry->RegisterHalQemuDevice(
            std::string(GsmPipePlug::kServiceName), client_loop, qemu_loop,
            [client_loop, modem = std::move(modem)](
                    std::string_view /*args*/) -> std::shared_ptr<devices::HalPlug> {
                return GsmPipePlug::Create(client_loop, modem);
            });
}

}  // namespace goldfish::legacy
