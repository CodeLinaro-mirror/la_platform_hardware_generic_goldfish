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

#include "goldfish/devices/vehicle/vehicle_device.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/log.h"
#include "absl/strings/escaping.h"
#include "goldfish/devices/qemud/qemud.h"

// Prevent Windows macro collisions with enum values in VehicleHalProto.proto.
#ifdef ERROR
#undef ERROR
#endif
#ifdef ERROR_INVALID_OPERATION
#undef ERROR_INVALID_OPERATION
#endif
#include "VehicleHalProto.pb.h"

namespace goldfish::devices::vehicle {

using ::goldfish::avd_universe::vehicle::ObservableVehiclePropValue;
using ::goldfish::avd_universe::vehicle::VehicleChannel;
using ::goldfish::avd_universe::vehicle::VehiclePropValue;

using VehicleDataUpdateSubscription = std::unique_ptr<
        android::base::eventing::ScopedEventCallback<ObservableVehiclePropValue, VehiclePropValue>>;

namespace {

constexpr int32_t kPropHwKeyInput = 0x11410A10;
constexpr int32_t kPropHwRotaryInput = 0x11410A20;
// Guest PipeComm::read() uses a fixed 2048-byte buffer (MAX_RX_MSG_SZ) and
// terminates its read loop if a frame reaches or exceeds 2048 bytes.
constexpr size_t kMaxGuestPipeRxMsgSize = 2048;
constexpr size_t kMaxLoggedPayloadPrefixBytes = 64;

VehiclePropValue ConvertToHostPropValue(const vhal_proto::VehiclePropValue& guest_val) {
    VehiclePropValue host_val;
    host_val.set_prop(guest_val.prop());
    host_val.set_area_id(guest_val.area_id());
    host_val.set_timestamp(guest_val.timestamp());

    if (guest_val.has_status()) {
        switch (guest_val.status()) {
            case vhal_proto::AVAILABLE:
                host_val.set_status(VehiclePropValue::AVAILABLE);
                break;
            case vhal_proto::UNAVAILABLE:
                host_val.set_status(VehiclePropValue::NOT_AVAILABLE_GENERAL);
                break;
            case vhal_proto::ERROR:
                host_val.set_status(VehiclePropValue::ERROR);
                break;
            default:
                host_val.set_status(VehiclePropValue::AVAILABLE);
                break;
        }
    } else {
        host_val.set_status(VehiclePropValue::AVAILABLE);
    }

    for (int i = 0; i < guest_val.int32_values_size(); ++i) {
        host_val.add_int32_values(guest_val.int32_values(i));
    }
    for (int i = 0; i < guest_val.float_values_size(); ++i) {
        host_val.add_float_values(guest_val.float_values(i));
    }
    for (int i = 0; i < guest_val.int64_values_size(); ++i) {
        host_val.add_int64_values(guest_val.int64_values(i));
    }
    if (guest_val.has_bytes_value()) {
        host_val.set_byte_values(guest_val.bytes_value());
    }
    if (guest_val.has_string_value()) {
        host_val.set_string_value(guest_val.string_value());
    }
    return host_val;
}

void ConvertToGuestPropValue(const VehiclePropValue& host_val,
                             vhal_proto::VehiclePropValue* guest_val, int64_t event_timestamp_ns) {
    guest_val->set_prop(host_val.prop());
    guest_val->set_area_id(host_val.area_id());
    guest_val->set_timestamp(host_val.timestamp());

    switch (host_val.status()) {
        case VehiclePropValue::AVAILABLE:
            guest_val->set_status(vhal_proto::AVAILABLE);
            break;
        case VehiclePropValue::ERROR:
            guest_val->set_status(vhal_proto::ERROR);
            break;
        default:
            guest_val->set_status(vhal_proto::UNAVAILABLE);
            break;
    }

    for (int i = 0; i < host_val.int32_values_size(); ++i) {
        guest_val->add_int32_values(host_val.int32_values(i));
    }
    for (int i = 0; i < host_val.float_values_size(); ++i) {
        guest_val->add_float_values(host_val.float_values(i));
    }
    for (int i = 0; i < host_val.int64_values_size(); ++i) {
        guest_val->add_int64_values(host_val.int64_values(i));
    }
    if ((host_val.prop() == kPropHwKeyInput || host_val.prop() == kPropHwRotaryInput) &&
        host_val.int64_values_size() == 0) {
        // Populate a strictly increasing monotonic timestamp in nanoseconds so
        // guest InputHalService receives a valid event timestamp and AIDL VHAL
        // ON_VALUE_CHANGE deduplication does not drop repeated identical events.
        guest_val->add_int64_values(event_timestamp_ns);
    }
    if (!host_val.byte_values().empty()) {
        guest_val->set_bytes_value(host_val.byte_values());
    }
    if (!host_val.string_value().empty()) {
        guest_val->set_string_value(host_val.string_value());
    }
}

}  // namespace

class VehicleDevice : public IVehicleDevice {
  public:
    explicit VehicleDevice(VehicleChannel* vehicle_channel)
            : vehicle_channel_(*vehicle_channel),
              qemud_parser_([this](const void* data, size_t size) {
                  return HandleMessage(std::string_view(static_cast<const char*>(data), size));
              }) {
        VLOG(1) << "Vehicle device has been created";
    }

    void OnConnect() override {
        VLOG(1) << "Vehicle device has been connected";
        // Request all initial property values so guest_state_map is populated
        // even on legacy AAOS system images that do not push properties on boot.
        vhal_proto::EmulatorMessage cmd;
        cmd.set_msg_type(vhal_proto::GET_PROPERTY_ALL_CMD);
        cmd.set_status(vhal_proto::RESULT_OK);
        std::string payload;
        if (cmd.SerializeToString(&payload)) {
            Socket()->Send(qemud::EncodeQemudPacket(payload));
        }
    }

    void OnClose() override { VLOG(1) << "Vehicle device has been disconnected"; }

    void OnReceive(const std::string_view data) override {
        VLOG(1) << "VehicleDevice::OnReceive called with " << data.size() << " bytes";
        qemud_parser_.OnReceive(data.data(), data.size());
    }

    void SetContents(const VehiclePropValue& prop_value) {
        vhal_proto::EmulatorMessage emulator_msg;
        emulator_msg.set_msg_type(vhal_proto::SET_PROPERTY_CMD);
        emulator_msg.set_status(vhal_proto::RESULT_OK);

        const int64_t event_timestamp_ns = NextEventTimestampNs(prop_value.timestamp());
        ConvertToGuestPropValue(prop_value, emulator_msg.add_value(), event_timestamp_ns);

        std::string payload;
        if (!emulator_msg.SerializeToString(&payload)) {
            LOG(ERROR) << "VHAL serialization error: Failed to serialize the vehicle property (ID: "
                       << prop_value.prop()
                       << ") into a protobuf payload. The property change event could not "
                          "be sent to the Android guest system.";
            return;
        }

        if (payload.size() >= kMaxGuestPipeRxMsgSize) {
            LOG(WARNING) << "Dropping VHAL property update (ID: " << prop_value.prop()
                         << ") because serialized payload size (" << payload.size()
                         << " bytes) reaches or exceeds the guest PipeComm limit ("
                         << kMaxGuestPipeRxMsgSize << " bytes).";
            return;
        }

        {
            std::lock_guard<std::mutex> lock(vehicle_channel_.guest_state_mutex);
            vehicle_channel_.guest_state_map[{prop_value.prop(), prop_value.area_id()}] =
                    prop_value;
        }

        VLOG(1) << "Sending VHAL property update to guest: " << prop_value.prop();
        Socket()->Send(qemud::EncodeQemudPacket(payload));
    }

    void SetVehicleChangeSubscription(VehicleDataUpdateSubscription subscription) {
        vehicle_data_update_subscription_ = std::move(subscription);
    }

  private:
    int64_t NextEventTimestampNs(int64_t timestamp_ns) {
        const int64_t candidate_ns =
                timestamp_ns > 0
                        ? timestamp_ns
                        : std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        int64_t prev = last_event_timestamp_ns_.load(std::memory_order_relaxed);
        int64_t next = 0;
        do {
            next = std::max(candidate_ns, prev + 1);
        } while (!last_event_timestamp_ns_.compare_exchange_weak(prev, next,
                                                                 std::memory_order_relaxed));
        return next;
    }

    bool HandleMessage(std::string_view payload) {
        vhal_proto::EmulatorMessage emulator_msg;
        if (!emulator_msg.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
            const std::string_view prefix = payload.substr(0, kMaxLoggedPayloadPrefixBytes);
            LOG(ERROR)
                    << "VHAL communication error: The emulator host received an invalid "
                       "data payload from the Android guest system ("
                    << payload.size() << " bytes). Raw payload prefix (hex, up to "
                    << kMaxLoggedPayloadPrefixBytes << " bytes): " << absl::BytesToHexString(prefix);
            return false;
        }

        switch (emulator_msg.msg_type()) {
            case vhal_proto::SET_PROPERTY_ASYNC: {
                for (int i = 0; i < emulator_msg.value_size(); ++i) {
                    VehiclePropValue prop_value = ConvertToHostPropValue(emulator_msg.value(i));
                    VLOG(1) << "Received VHAL property update from guest: " << prop_value.prop();
                    {
                        std::lock_guard<std::mutex> lock(vehicle_channel_.guest_state_mutex);
                        vehicle_channel_
                                .guest_state_map[{prop_value.prop(), prop_value.area_id()}] =
                                prop_value;
                    }
                    vehicle_channel_.guest_to_host.SetValue(std::move(prop_value));
                }
                break;
            }
            case vhal_proto::GET_PROPERTY_ALL_RESP:
            case vhal_proto::GET_PROPERTY_RESP: {
                if (emulator_msg.has_status() && emulator_msg.status() != vhal_proto::RESULT_OK) {
                    VLOG(1) << "Guest VHAL returned non-OK status for property query: "
                            << vhal_proto::Status_Name(emulator_msg.status());
                    break;
                }
                std::lock_guard<std::mutex> lock(vehicle_channel_.guest_state_mutex);
                for (int i = 0; i < emulator_msg.value_size(); ++i) {
                    VehiclePropValue prop_value = ConvertToHostPropValue(emulator_msg.value(i));
                    vehicle_channel_.guest_state_map[{prop_value.prop(), prop_value.area_id()}] =
                            std::move(prop_value);
                }
                break;
            }
            case vhal_proto::SET_PROPERTY_RESP: {
                if (emulator_msg.has_status() && emulator_msg.status() != vhal_proto::RESULT_OK) {
                    LOG(WARNING) << "Guest VHAL returned error status for SET_PROPERTY_CMD: "
                                 << vhal_proto::Status_Name(emulator_msg.status());
                }
                break;
            }
            default:
                VLOG(1) << "Ignoring VHAL EmulatorMessage of type: " << emulator_msg.msg_type();
                break;
        }
        return true;
    }

    VehicleChannel& vehicle_channel_;
    qemud::Parser qemud_parser_;
    std::atomic<int64_t> last_event_timestamp_ns_{0};
    VehicleDataUpdateSubscription vehicle_data_update_subscription_;
};

void IVehicleDevice::RegisterDevice(avd_universe::vehicle::VehicleChannel* channel,
                                    IConnectorRegistry* registry, EventLoop* client_loop,
                                    EventLoop* qemu_loop) {
    registry->RegisterHalQemuDevice(
            std::string(IVehicleDevice::kServiceName), client_loop, qemu_loop,
            [channel](std::string_view /*args*/) -> std::shared_ptr<HalPlug> {
                auto dev = std::make_shared<VehicleDevice>(channel);
                std::weak_ptr<VehicleDevice> weak_dev = dev;

                auto change_subscription = MakeScopedCallback(
                        channel->host_to_guest,
                        [weak_dev = std::move(weak_dev)](const VehiclePropValue& val) {
                            if (const auto dev = weak_dev.lock()) {
                                dev->SetContents(val);
                            }
                        });

                dev->SetVehicleChangeSubscription(std::move(change_subscription));

                return dev;
            });
}

}  // namespace goldfish::devices::vehicle
