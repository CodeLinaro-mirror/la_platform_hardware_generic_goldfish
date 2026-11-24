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

#include <memory>
#include <string>

#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/devices/qemud/qemud.h"
#include "goldfish/devices/test_connector_registry.h"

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

    VehiclePropValue received_prop = mChannel->guest_to_host.GetValue();
    EXPECT_EQ(received_prop.prop(), 123);
    EXPECT_EQ(received_prop.area_id(), 2);
    EXPECT_EQ(received_prop.timestamp(), 987654321);
    EXPECT_EQ(received_prop.status(), VehiclePropValue::AVAILABLE);
    ASSERT_EQ(received_prop.int32_values_size(), 1);
    EXPECT_EQ(received_prop.int32_values(0), 42);
    ASSERT_EQ(received_prop.float_values_size(), 1);
    EXPECT_FLOAT_EQ(received_prop.float_values(0), 3.5f);
    EXPECT_EQ(received_prop.string_value(), "test_val");

    auto it = mChannel->guest_state_map.find({123, 2});
    ASSERT_NE(it, mChannel->guest_state_map.end());
    EXPECT_EQ(it->second.int32_values(0), 42);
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

    auto it = mChannel->guest_state_map.find({789, 0});
    ASSERT_NE(it, mChannel->guest_state_map.end());
    EXPECT_EQ(it->second.status(), VehiclePropValue::NOT_AVAILABLE_GENERAL);
    ASSERT_EQ(it->second.int32_values_size(), 1);
    EXPECT_EQ(it->second.int32_values(0), 7);
}

TEST_F(VehicleDeviceTest, hostToGuestSendsData) {
    VehiclePropValue prop;
    prop.set_prop(456);
    prop.set_area_id(1);
    prop.set_status(VehiclePropValue::AVAILABLE);
    prop.add_int32_values(99);

    mChannel->host_to_guest.SetValue(prop);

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

    auto it = mChannel->guest_state_map.find({456, 1});
    ASSERT_NE(it, mChannel->guest_state_map.end());
    EXPECT_EQ(it->second.int32_values(0), 99);
}

TEST_F(VehicleDeviceTest, rotaryInputAppendsMonotonicSequenceNumber) {
    constexpr int32_t kPropHwRotaryInput = 0x11410A20;

    VehiclePropValue prop;
    prop.set_prop(kPropHwRotaryInput);
    prop.set_area_id(0);
    prop.add_int32_values(0);
    prop.add_int32_values(-1);
    prop.add_int32_values(0);

    mChannel->host_to_guest.SetValue(prop);
    std::string first_packet = test_socket->storage;
    test_socket->storage.clear();

    mChannel->host_to_guest.SetValue(prop);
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

    mChannel->host_to_guest.SetValue(prop);
    std::string first_packet = test_socket->storage;
    test_socket->storage.clear();

    // Repeat with the same timestamp to verify strict monotonicity
    mChannel->host_to_guest.SetValue(prop);
    std::string second_packet = test_socket->storage;
    test_socket->storage.clear();

    // Now supply an explicit int64_values entry and verify it is preserved unchanged
    prop.add_int64_values(123456789LL);
    mChannel->host_to_guest.SetValue(prop);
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

    mChannel->host_to_guest.SetValue(prop);

    EXPECT_TRUE(test_socket->storage.empty());
    EXPECT_EQ(mChannel->guest_state_map.find({555, 0}), mChannel->guest_state_map.end());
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

    VehiclePropValue received_prop = mChannel->guest_to_host.GetValue();
    EXPECT_EQ(received_prop.prop(), 321);
    ASSERT_EQ(received_prop.int32_values_size(), 1);
    EXPECT_EQ(received_prop.int32_values(0), 88);
}

}  // namespace goldfish::devices::vehicle
