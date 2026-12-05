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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "goldfish/archive/deque_archive.h"
#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/avd_universe/vehicle/vehicle_data.h"
#include "goldfish/devices/qemud/qemud.h"
#include "goldfish/devices/test_connector_registry.h"
#include "goldfish/eventing/with_callbacks.h"

#ifdef ERROR
#undef ERROR
#endif
#ifdef ERROR_INVALID_OPERATION
#undef ERROR_INVALID_OPERATION
#endif
#include "VehicleHalProto.pb.h"

namespace goldfish::devices::vehicle {

using goldfish::async::testing::TestEventLoop;
using ::goldfish::avd_universe::vehicle::VehicleChannel;
using ::goldfish::avd_universe::vehicle::VehiclePropValue;

class VehicleDeviceTest : public ::testing::Test {
  protected:
    void SetUp() override {
        mClientLoop = TestEventLoop::Create();
        mQemuLoop = TestEventLoop::Create();

        mChannel = std::make_unique<VehicleChannel>();

        IVehicleDevice::RegisterDevice(mChannel.get(), &registry, mClientLoop.get(),
                                       mQemuLoop.get());

        device = registry.ConstructHalDevice<IVehicleDevice>();
        test_socket = registry.HalSocket();
    }

    void TearDown() override {
        registry.Close();
        mClientLoop->RunAll();
    }

    std::unique_ptr<TestEventLoop> mClientLoop;
    std::unique_ptr<TestEventLoop> mQemuLoop;
    std::unique_ptr<VehicleChannel> mChannel;
    TestConnectorRegistry registry;
    TestHalSocket* test_socket;
    IVehicleDevice* device;
};

TEST_F(VehicleDeviceTest, canCreateDevice) {
    EXPECT_NE(device, nullptr);
    EXPECT_EQ(IVehicleDevice::kServiceName, "car");
}

TEST_F(VehicleDeviceTest, onConnectRequestsAllProperties) {
    device->OnConnect();

    vhal_proto::EmulatorMessage expected_cmd;
    expected_cmd.set_msg_type(vhal_proto::GET_PROPERTY_ALL_CMD);
    expected_cmd.set_status(vhal_proto::RESULT_OK);
    std::string expected_payload;
    ASSERT_TRUE(expected_cmd.SerializeToString(&expected_payload));

    EXPECT_EQ(test_socket->storage, qemud::EncodeQemudPacket(expected_payload));
}

TEST_F(VehicleDeviceTest, guestToHostSendsData) {
    vhal_proto::EmulatorMessage emulator_msg;
    emulator_msg.set_msg_type(vhal_proto::SET_PROPERTY_ASYNC);
    emulator_msg.set_status(vhal_proto::RESULT_OK);

    vhal_proto::VehiclePropValue* guest_prop = emulator_msg.add_value();
    guest_prop->set_prop(123);
    guest_prop->set_area_id(2);
    guest_prop->set_timestamp(987654321);
    guest_prop->set_status(vhal_proto::AVAILABLE);
    guest_prop->add_int32_values(42);
    guest_prop->add_float_values(3.5f);
    guest_prop->set_string_value("test_val");

    std::string payload;
    ASSERT_TRUE(emulator_msg.SerializeToString(&payload));
    std::string framed = qemud::EncodeQemudPacket(payload);

    // Send header and payload in separate chunks to verify QEMUD framing
    device->OnReceive(std::string_view(framed).substr(0, qemud::kSizeSize));
    device->OnReceive(std::string_view(framed).substr(qemud::kSizeSize));

    VehiclePropValue received_prop = mChannel->GuestToHost().GetValue();
    EXPECT_EQ(received_prop.prop(), 123);
    EXPECT_EQ(received_prop.area_id(), 2);
    EXPECT_EQ(received_prop.timestamp(), 987654321);
    EXPECT_EQ(received_prop.status(), VehiclePropValue::AVAILABLE);
    ASSERT_EQ(received_prop.int32_values_size(), 1);
    EXPECT_EQ(received_prop.int32_values(0), 42);
    ASSERT_EQ(received_prop.float_values_size(), 1);
    EXPECT_FLOAT_EQ(received_prop.float_values(0), 3.5f);
    EXPECT_EQ(received_prop.string_value(), "test_val");

    const std::optional<VehiclePropValue> cached = mChannel->GetGuestState(123, 2);
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(cached->int32_values(0), 42);
}

TEST_F(VehicleDeviceTest, getPropertyAllRespPopulatesStateMap) {
    vhal_proto::EmulatorMessage emulator_msg;
    emulator_msg.set_msg_type(vhal_proto::GET_PROPERTY_ALL_RESP);
    emulator_msg.set_status(vhal_proto::RESULT_OK);

    vhal_proto::VehiclePropValue* guest_prop = emulator_msg.add_value();
    guest_prop->set_prop(789);
    guest_prop->set_area_id(0);
    guest_prop->set_status(vhal_proto::UNAVAILABLE);
    guest_prop->add_int32_values(7);

    std::string payload;
    ASSERT_TRUE(emulator_msg.SerializeToString(&payload));
    device->OnReceive(qemud::EncodeQemudPacket(payload));

    const std::optional<VehiclePropValue> cached = mChannel->GetGuestState(789, 0);
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(cached->status(), VehiclePropValue::NOT_AVAILABLE_GENERAL);
    ASSERT_EQ(cached->int32_values_size(), 1);
    EXPECT_EQ(cached->int32_values(0), 7);
}

TEST_F(VehicleDeviceTest, hostToGuestSendsData) {
    VehiclePropValue prop;
    prop.set_prop(456);
    prop.set_area_id(1);
    prop.set_status(VehiclePropValue::AVAILABLE);
    prop.add_int32_values(99);

    mChannel->HostToGuest().SetValue(prop);

    vhal_proto::EmulatorMessage expected_msg;
    expected_msg.set_msg_type(vhal_proto::SET_PROPERTY_CMD);
    expected_msg.set_status(vhal_proto::RESULT_OK);
    vhal_proto::VehiclePropValue* expected_val = expected_msg.add_value();
    expected_val->set_prop(456);
    expected_val->set_area_id(1);
    expected_val->set_timestamp(0);
    expected_val->set_status(vhal_proto::AVAILABLE);
    expected_val->add_int32_values(99);

    std::string expected_payload;
    ASSERT_TRUE(expected_msg.SerializeToString(&expected_payload));

    EXPECT_EQ(test_socket->storage, qemud::EncodeQemudPacket(expected_payload));

    const std::optional<VehiclePropValue> cached = mChannel->GetGuestState(456, 1);
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(cached->int32_values(0), 99);

    // Updating the same (prop, area_id) replaces the previously cached entry.
    prop.set_int32_values(0, 100);
    mChannel->HostToGuest().SetValue(prop);
    const std::optional<VehiclePropValue> updated = mChannel->GetGuestState(456, 1);
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(updated->int32_values(0), 100);
}

TEST_F(VehicleDeviceTest, rotaryInputAppendsMonotonicSequenceNumber) {
    constexpr int32_t kPropHwRotaryInput = 0x11410A20;

    VehiclePropValue prop;
    prop.set_prop(kPropHwRotaryInput);
    prop.set_area_id(0);
    prop.add_int32_values(0);
    prop.add_int32_values(-1);
    prop.add_int32_values(0);

    mChannel->HostToGuest().SetValue(prop);
    std::string first_packet = test_socket->storage;
    test_socket->storage.clear();

    mChannel->HostToGuest().SetValue(prop);
    std::string second_packet = test_socket->storage;

    ASSERT_GT(first_packet.size(), qemud::kSizeSize);
    ASSERT_GT(second_packet.size(), qemud::kSizeSize);

    vhal_proto::EmulatorMessage first_msg;
    vhal_proto::EmulatorMessage second_msg;
    ASSERT_TRUE(first_msg.ParseFromString(first_packet.substr(qemud::kSizeSize)));
    ASSERT_TRUE(second_msg.ParseFromString(second_packet.substr(qemud::kSizeSize)));

    ASSERT_EQ(first_msg.value_size(), 1);
    ASSERT_EQ(second_msg.value_size(), 1);
    ASSERT_EQ(first_msg.value(0).int64_values_size(), 1);
    ASSERT_EQ(second_msg.value(0).int64_values_size(), 1);
    EXPECT_GT(first_msg.value(0).int64_values(0), 0);
    EXPECT_GT(second_msg.value(0).int64_values(0), first_msg.value(0).int64_values(0));
}

TEST_F(VehicleDeviceTest, keyInputAppendsMonotonicTimestampAndPreservesCallerInt64Values) {
    constexpr int32_t kPropHwKeyInput = 0x11410A10;

    VehiclePropValue prop;
    prop.set_prop(kPropHwKeyInput);
    prop.set_area_id(0);
    prop.set_timestamp(5000000000LL);
    prop.add_int32_values(0);
    prop.add_int32_values(4);
    prop.add_int32_values(0);

    mChannel->HostToGuest().SetValue(prop);
    std::string first_packet = test_socket->storage;
    test_socket->storage.clear();

    // Repeat with the same timestamp to verify strict monotonicity
    mChannel->HostToGuest().SetValue(prop);
    std::string second_packet = test_socket->storage;
    test_socket->storage.clear();

    // Now supply an explicit int64_values entry and verify it is preserved unchanged
    prop.add_int64_values(123456789LL);
    mChannel->HostToGuest().SetValue(prop);
    std::string third_packet = test_socket->storage;

    vhal_proto::EmulatorMessage first_msg;
    vhal_proto::EmulatorMessage second_msg;
    vhal_proto::EmulatorMessage third_msg;
    ASSERT_TRUE(first_msg.ParseFromString(first_packet.substr(qemud::kSizeSize)));
    ASSERT_TRUE(second_msg.ParseFromString(second_packet.substr(qemud::kSizeSize)));
    ASSERT_TRUE(third_msg.ParseFromString(third_packet.substr(qemud::kSizeSize)));

    ASSERT_EQ(first_msg.value_size(), 1);
    ASSERT_EQ(first_msg.value(0).int64_values_size(), 1);
    EXPECT_EQ(first_msg.value(0).int64_values(0), 5000000000LL);

    ASSERT_EQ(second_msg.value_size(), 1);
    ASSERT_EQ(second_msg.value(0).int64_values_size(), 1);
    EXPECT_EQ(second_msg.value(0).int64_values(0), 5000000001LL);

    ASSERT_EQ(third_msg.value_size(), 1);
    ASSERT_EQ(third_msg.value(0).int64_values_size(), 1);
    EXPECT_EQ(third_msg.value(0).int64_values(0), 123456789LL);
}

TEST_F(VehicleDeviceTest, dropsOversizedHostToGuestPayload) {
    VehiclePropValue prop;
    prop.set_prop(555);
    prop.set_area_id(0);
    prop.set_string_value(std::string(2048, 'a'));

    mChannel->HostToGuest().SetValue(prop);

    EXPECT_TRUE(test_socket->storage.empty());
    EXPECT_FALSE(mChannel->GetGuestState(555, 0).has_value());
}

TEST_F(VehicleDeviceTest, malformedFrameIsDroppedWithoutBreakingNextValidFrame) {
    // Send a QEMUD-framed corrupted protobuf payload followed by a valid frame
    device->OnReceive(qemud::EncodeQemudPacket("not_a_valid_protobuf_payload_\xFF\xFF"));

    vhal_proto::EmulatorMessage valid_msg;
    valid_msg.set_msg_type(vhal_proto::SET_PROPERTY_ASYNC);
    valid_msg.set_status(vhal_proto::RESULT_OK);
    vhal_proto::VehiclePropValue* guest_prop = valid_msg.add_value();
    guest_prop->set_prop(321);
    guest_prop->set_area_id(0);
    guest_prop->add_int32_values(88);

    std::string valid_payload;
    ASSERT_TRUE(valid_msg.SerializeToString(&valid_payload));
    device->OnReceive(qemud::EncodeQemudPacket(valid_payload));

    VehiclePropValue received_prop = mChannel->GuestToHost().GetValue();
    EXPECT_EQ(received_prop.prop(), 321);
    ASSERT_EQ(received_prop.int32_values_size(), 1);
    EXPECT_EQ(received_prop.int32_values(0), 88);
}

TEST_F(VehicleDeviceTest, channelTracksConnectBootProbeSendReceiveAndClose) {
    std::vector<bool> connection_events;
    std::vector<std::pair<std::string, VehicleChannel::SendOrigin>> outbound_events;
    std::vector<std::string> inbound_events;

    const auto conn_id = mChannel->GuestConnected().AddCallback(
            [&](bool connected) { connection_events.push_back(connected); });
    const auto out_id = mChannel->OutboundMessages().AddCallback(
            [&](const VehicleChannel::OutboundMessage& msg) {
                outbound_events.emplace_back(std::string(msg.payload), msg.origin);
            });
    const auto in_id = mChannel->GuestMessages().AddCallback(
            [&](const std::string& payload) { inbound_events.push_back(payload); });

    EXPECT_FALSE(mChannel->IsGuestConnected());
    device->OnConnect();
    EXPECT_TRUE(mChannel->IsGuestConnected());
    ASSERT_EQ(connection_events, std::vector<bool>({true}));
    ASSERT_EQ(outbound_events.size(), 1U);
    EXPECT_EQ(outbound_events[0].second, VehicleChannel::SendOrigin::kInternal);
    vhal_proto::EmulatorMessage boot_cmd;
    ASSERT_TRUE(boot_cmd.ParseFromString(outbound_events[0].first));
    EXPECT_EQ(boot_cmd.msg_type(), vhal_proto::GET_PROPERTY_ALL_CMD);

    test_socket->storage.clear();
    EXPECT_TRUE(mChannel->SendToGuest("client_payload", VehicleChannel::SendOrigin::kClient));
    EXPECT_EQ(test_socket->storage, qemud::EncodeQemudPacket("client_payload"));
    ASSERT_EQ(outbound_events.size(), 2U);
    EXPECT_EQ(outbound_events[1].second, VehicleChannel::SendOrigin::kClient);

    // Payloads exceeding VehicleChannel::kMaxOutboundPayloadBytes are rejected before notifying
    // OutboundMessages() or writing to the socket.
    test_socket->storage.clear();
    EXPECT_FALSE(
            mChannel->SendToGuest(std::string(VehicleChannel::kMaxOutboundPayloadBytes + 1U, 'x'),
                                  VehicleChannel::SendOrigin::kClient));
    EXPECT_EQ(outbound_events.size(), 2U);
    EXPECT_TRUE(test_socket->storage.empty());

    const std::string max_payload(VehicleChannel::kMaxOutboundPayloadBytes, 'y');
    EXPECT_TRUE(mChannel->SendToGuest(max_payload, VehicleChannel::SendOrigin::kClient));
    EXPECT_EQ(outbound_events.size(), 3U);
    EXPECT_EQ(test_socket->storage, qemud::EncodeQemudPacket(max_payload));

    device->OnReceive(qemud::EncodeQemudPacket("raw_guest_msg_\xFF"));
    ASSERT_EQ(inbound_events.size(), 1U);
    EXPECT_EQ(inbound_events[0], "raw_guest_msg_\xFF");

    device->OnClose();
    EXPECT_FALSE(mChannel->IsGuestConnected());
    EXPECT_EQ(connection_events, std::vector<bool>({true, false}));

    // Late receive/send after OnClose() must be ignored rather than using the legacy fallback.
    test_socket->storage.clear();
    device->OnReceive(qemud::EncodeQemudPacket("late_after_close"));
    EXPECT_EQ(inbound_events.size(), 1U);
    VehiclePropValue late_prop;
    late_prop.set_prop(999);
    late_prop.set_area_id(0);
    late_prop.add_int32_values(1);
    mChannel->HostToGuest().SetValue(late_prop);
    EXPECT_TRUE(test_socket->storage.empty());

    mChannel->GuestMessages().RemoveCallback(in_id);
    mChannel->OutboundMessages().RemoveCallback(out_id);
    mChannel->GuestConnected().RemoveCallback(conn_id);
}

TEST_F(VehicleDeviceTest, channelSentinelGuardsAndConcurrentSendWireOrder) {
    VehicleChannel channel;
    std::mutex order_mutex;
    std::vector<std::string> observed_order;
    std::vector<std::string> wire_order;

    const auto out_id =
            channel.OutboundMessages().AddCallback([&](const VehicleChannel::OutboundMessage& msg) {
                const std::lock_guard<std::mutex> lock(order_mutex);
                observed_order.emplace_back(msg.payload);
            });

    // Sentinel and disconnected guards.
    EXPECT_EQ(channel.AttachSender(nullptr), VehicleChannel::kInvalidConnectionToken);
    EXPECT_FALSE(channel.IsGuestConnected());
    EXPECT_FALSE(channel.IsActiveConnection(VehicleChannel::kInvalidConnectionToken));
    EXPECT_FALSE(channel.SendToGuest("offline", VehicleChannel::SendOrigin::kClient));
    EXPECT_FALSE(channel.SendToGuestForToken(VehicleChannel::kInvalidConnectionToken, "invalid",
                                             VehicleChannel::SendOrigin::kInternal));
    channel.DetachSender(VehicleChannel::kInvalidConnectionToken);
    EXPECT_TRUE(observed_order.empty());

    // Concurrent SendToGuest / AttachSender / DetachSender preserve outbound_messages == wire
    // order.
    auto make_sender = [&]() {
        return [&](std::string_view payload) {
            const std::lock_guard<std::mutex> lock(order_mutex);
            wire_order.emplace_back(payload);
        };
    };
    const auto initial_token = channel.AttachSender(make_sender());
    ASSERT_NE(initial_token, VehicleChannel::kInvalidConnectionToken);

    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 3; ++t) {
        threads.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < 40; ++i) {
                channel.SendToGuest("m_" + std::to_string(t) + "_" + std::to_string(i),
                                    VehicleChannel::SendOrigin::kClient);
            }
        });
    }
    threads.emplace_back([&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 0; i < 15; ++i) {
            const auto tok = channel.AttachSender(make_sender());
            if ((i % 2) == 0) {
                channel.DetachSender(tok);
            }
        }
    });
    start.store(true, std::memory_order_release);
    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(observed_order, wire_order);
    channel.OutboundMessages().RemoveCallback(out_id);
}

TEST_F(VehicleDeviceTest, supersededDeviceIgnoresStaleReceiveSetContentsAndClose) {
    std::vector<bool> connection_events;
    std::vector<std::string> inbound_events;
    std::vector<VehicleChannel::SendOrigin> outbound_origins;

    const auto conn_id = mChannel->GuestConnected().AddCallback(
            [&](bool connected) { connection_events.push_back(connected); });
    const auto in_id = mChannel->GuestMessages().AddCallback(
            [&](const std::string& payload) { inbound_events.push_back(payload); });
    const auto out_id = mChannel->OutboundMessages().AddCallback(
            [&](const VehicleChannel::OutboundMessage& msg) {
                outbound_origins.push_back(msg.origin);
            });

    device->OnConnect();

    TestConnectorRegistry registry2;
    IVehicleDevice::RegisterDevice(mChannel.get(), &registry2, mClientLoop.get(), mQemuLoop.get());
    auto* device2 = registry2.ConstructHalDevice<IVehicleDevice>();
    auto* socket2 = registry2.HalSocket();
    device2->OnConnect();

    EXPECT_EQ(connection_events, std::vector<bool>({true, false, true}));
    test_socket->storage.clear();
    socket2->storage.clear();
    outbound_origins.clear();

    // Stale device receive must not fire guest_messages, guest_to_host, or mutate guest_state_map.
    std::vector<int32_t> guest_to_host_values;
    const auto g2h_sub = MakeScopedCallback(
            mChannel->GuestToHost(),
            [&](const VehiclePropValue& val) { guest_to_host_values.push_back(val.prop()); });

    device->OnReceive(qemud::EncodeQemudPacket("stale_frame"));
    vhal_proto::EmulatorMessage stale_async;
    stale_async.set_msg_type(vhal_proto::SET_PROPERTY_ASYNC);
    stale_async.set_status(vhal_proto::RESULT_OK);
    auto* stale_val = stale_async.add_value();
    stale_val->set_prop(777);
    stale_val->set_area_id(0);
    stale_val->add_int32_values(999);
    std::string stale_payload;
    ASSERT_TRUE(stale_async.SerializeToString(&stale_payload));
    device->OnReceive(qemud::EncodeQemudPacket(stale_payload));

    EXPECT_TRUE(inbound_events.empty());
    EXPECT_TRUE(guest_to_host_values.empty());
    EXPECT_FALSE(mChannel->GetGuestState(777, 0).has_value());

    // Host-to-guest write routes only through the active device with kInternal origin.
    VehiclePropValue prop;
    prop.set_prop(456);
    prop.set_area_id(0);
    prop.add_int32_values(11);
    mChannel->HostToGuest().SetValue(prop);
    EXPECT_TRUE(test_socket->storage.empty());
    EXPECT_FALSE(socket2->storage.empty());
    EXPECT_EQ(outbound_origins,
              std::vector<VehicleChannel::SendOrigin>({VehicleChannel::SendOrigin::kInternal}));

    // Closing the superseded device leaves device2 connected; destroying device2 detaches it.
    device->OnClose();
    EXPECT_TRUE(mChannel->IsGuestConnected());

    registry2.Close();
    EXPECT_FALSE(mChannel->IsGuestConnected());

    mChannel->OutboundMessages().RemoveCallback(out_id);
    mChannel->GuestMessages().RemoveCallback(in_id);
    mChannel->GuestConnected().RemoveCallback(conn_id);
}

TEST_F(VehicleDeviceTest, snapshotRoundTripRestoresPartialQemudFrameAndTimestamp) {
    constexpr int32_t kPropHwKeyInput = 0x11410A10;
    EXPECT_TRUE(device->SupportsSnapshot());

    VehiclePropValue key_prop;
    key_prop.set_prop(kPropHwKeyInput);
    key_prop.set_area_id(0);
    key_prop.set_timestamp(7000000000LL);
    key_prop.add_int32_values(0);
    key_prop.add_int32_values(4);
    key_prop.add_int32_values(0);
    mChannel->HostToGuest().SetValue(key_prop);

    vhal_proto::EmulatorMessage async_msg;
    async_msg.set_msg_type(vhal_proto::SET_PROPERTY_ASYNC);
    async_msg.set_status(vhal_proto::RESULT_OK);
    auto* guest_prop = async_msg.add_value();
    guest_prop->set_prop(654);
    guest_prop->set_area_id(0);
    guest_prop->add_int32_values(12);
    std::string payload;
    ASSERT_TRUE(async_msg.SerializeToString(&payload));
    const std::string framed = qemud::EncodeQemudPacket(payload);
    const size_t split = framed.size() / 2U;

    device->OnReceive(std::string_view(framed).substr(0, split));

    archive::DequeArchive snapshot;
    ASSERT_TRUE(device->SaveToSnapshot(snapshot));

    VehicleChannel restored_channel;
    TestConnectorRegistry registry2;
    IVehicleDevice::RegisterDevice(&restored_channel, &registry2, mClientLoop.get(),
                                   mQemuLoop.get());
    auto* restored = registry2.ConstructHalDevice<IVehicleDevice>();
    auto* restored_socket = registry2.HalSocket();

    ASSERT_TRUE(restored->LoadFromSnapshot(snapshot));
    EXPECT_TRUE(snapshot.Empty());

    restored->OnRestore();
    EXPECT_TRUE(restored_channel.IsGuestConnected());
    EXPECT_FALSE(restored_socket->storage.empty());

    restored->OnReceive(std::string_view(framed).substr(split));
    const VehiclePropValue received = restored_channel.GuestToHost().GetValue();
    EXPECT_EQ(received.prop(), 654);
    ASSERT_EQ(received.int32_values_size(), 1);
    EXPECT_EQ(received.int32_values(0), 12);

    restored_socket->storage.clear();
    restored_channel.HostToGuest().SetValue(key_prop);
    vhal_proto::EmulatorMessage sent_key;
    ASSERT_TRUE(sent_key.ParseFromString(restored_socket->storage.substr(qemud::kSizeSize)));
    ASSERT_EQ(sent_key.value_size(), 1);
    ASSERT_EQ(sent_key.value(0).int64_values_size(), 1);
    EXPECT_EQ(sent_key.value(0).int64_values(0), 7000000001LL);

    archive::DequeArchive bad_version_archive;
    const uint32_t bad_version = 99U;
    const int64_t dummy_ts = 0LL;
    bad_version_archive << bad_version << dummy_ts;
    EXPECT_FALSE(restored->LoadFromSnapshot(bad_version_archive));

    archive::DequeArchive empty_archive;
    EXPECT_FALSE(restored->LoadFromSnapshot(empty_archive));

    archive::DequeArchive truncated_parser_archive;
    const uint32_t valid_version = 1U;
    truncated_parser_archive << valid_version << dummy_ts;
    EXPECT_FALSE(restored->LoadFromSnapshot(truncated_parser_archive));

    registry2.Close();
}

}  // namespace goldfish::devices::vehicle
