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

#include "goldfish/avd_universe/vehicle/vehicle_data.h"

#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

#include "absl/log/log.h"
#include "absl/synchronization/mutex.h"

namespace goldfish::avd_universe::vehicle {

void VehicleChannel::SetGuestState(VehiclePropValue prop_value) {
    const absl::MutexLock lock(&guest_state_mutex_);
    guest_state_.erase(prop_value);
    guest_state_.insert(std::move(prop_value));
}

std::optional<VehiclePropValue> VehicleChannel::GetGuestState(int32_t prop_id,
                                                              int32_t area_id) const {
    const absl::MutexLock lock(&guest_state_mutex_);
    const auto it = guest_state_.find(PropKey{prop_id, area_id});
    if (it == guest_state_.end()) {
        return std::nullopt;
    }
    return *it;
}

VehicleChannel::ConnectionToken VehicleChannel::AttachSender(Sender sender) {
    if (!sender) {
        return kInvalidConnectionToken;
    }
    const absl::MutexLock conn_lock(&connection_mutex_);
    bool had_active = false;
    {
        const absl::MutexLock send_lock(&send_mutex_);
        const absl::MutexLock state_lock(&state_mutex_);
        if (active_token_ != kInvalidConnectionToken) {
            had_active = true;
            active_token_ = kInvalidConnectionToken;
            active_sender_ = nullptr;
        }
    }
    if (had_active) {
        guest_connected_.FireEvent(false);
    }

    ConnectionToken token = kInvalidConnectionToken;
    {
        const absl::MutexLock send_lock(&send_mutex_);
        const absl::MutexLock state_lock(&state_mutex_);
        if (++next_token_.value == kInvalidConnectionToken.value) {
            ++next_token_.value;
        }
        token = next_token_;
        active_token_ = token;
        active_sender_ = std::move(sender);
    }
    guest_connected_.FireEvent(true);
    return token;
}

void VehicleChannel::DetachSender(ConnectionToken token) {
    if (token == kInvalidConnectionToken) {
        return;
    }
    const absl::MutexLock conn_lock(&connection_mutex_);
    bool detached = false;
    {
        const absl::MutexLock send_lock(&send_mutex_);
        const absl::MutexLock state_lock(&state_mutex_);
        if (active_token_ == token) {
            active_token_ = kInvalidConnectionToken;
            active_sender_ = nullptr;
            detached = true;
        }
    }
    if (detached) {
        guest_connected_.FireEvent(false);
    }
}

bool VehicleChannel::IsGuestConnected() const {
    const absl::MutexLock state_lock(&state_mutex_);
    return active_token_ != kInvalidConnectionToken;
}

bool VehicleChannel::IsActiveConnection(ConnectionToken token) const {
    if (token == kInvalidConnectionToken) {
        return false;
    }
    const absl::MutexLock state_lock(&state_mutex_);
    return active_token_ == token;
}

bool VehicleChannel::SendToGuest(std::string_view payload, SendOrigin origin) {
    return SendImpl(std::nullopt, payload, origin);
}

bool VehicleChannel::SendToGuestForToken(ConnectionToken token, std::string_view payload,
                                         SendOrigin origin) {
    if (token == kInvalidConnectionToken) {
        return false;
    }
    return SendImpl(token, payload, origin);
}

bool VehicleChannel::SendImpl(std::optional<ConnectionToken> required_token,
                              std::string_view payload, SendOrigin origin) {
    if (payload.size() > kMaxOutboundPayloadBytes) {
        LOG(WARNING) << "Dropping outbound VHAL payload (" << payload.size()
                     << " bytes) exceeding guest PipeComm limit (" << kMaxOutboundPayloadBytes
                     << " bytes).";
        return false;
    }
    const absl::MutexLock send_lock(&send_mutex_);
    Sender sender;
    {
        const absl::MutexLock state_lock(&state_mutex_);
        if (!active_sender_ || (required_token.has_value() && active_token_ != *required_token)) {
            return false;
        }
        sender = active_sender_;
    }
    outbound_messages_.FireEvent(OutboundMessage{payload, origin});
    sender(payload);
    return true;
}

}  // namespace goldfish::avd_universe::vehicle
