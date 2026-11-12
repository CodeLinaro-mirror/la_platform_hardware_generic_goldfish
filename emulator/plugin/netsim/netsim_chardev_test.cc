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

#include "goldfish/netsim/netsim_chardev.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/status/status.h"

#include "emulator/plugin/netsim/packet_transport.h"
#include "fake_qemu_callbacks.h"
#include "goldfish/avd/fake_avd_universe.h"

extern "C" {
// clang-format off
// IWYU pragma: begin_keep
#include "qemu/osdep.h"
#include "chardev/char.h"
#include "qemu/error-report.h"
#include "qom/object.h"
// IWYU pragma: end_keep
// clang-format on
}

#undef send

namespace {

struct FakeChardevEnv {
    std::unordered_map<std::string, TypeInfo> types;
    int transport_create_count = 0;
    int transport_destroy_count = 0;
    int next_recv_count = 0;
    goldfish::netsim::PacketTransport::RecvCallback recv_cb;
    std::vector<goldfish::netsim::Packet> sent_packets;
    std::vector<std::string> guest_writes;
};

FakeChardevEnv& GetFakeEnv() {
    static auto* env = new FakeChardevEnv();
    return *env;
}

class FakePacketTransport : public goldfish::netsim::PacketTransport {
  public:
    explicit FakePacketTransport(RecvCallback recv_cb) {
        ++GetFakeEnv().transport_create_count;
        GetFakeEnv().recv_cb = std::move(recv_cb);
    }
    ~FakePacketTransport() override { ++GetFakeEnv().transport_destroy_count; }
    absl::Status initialize(const goldfish::netsim::ChipConfig& /*chip*/) override {
        return absl::OkStatus();
    }
    void send(goldfish::netsim::Packet packet) override {
        GetFakeEnv().sent_packets.push_back(std::move(packet));
    }
    void next_recv() override { ++GetFakeEnv().next_recv_count; }
};

}  // namespace

extern "C" {

Type type_register_static(const TypeInfo* info) {
    if (info != nullptr && info->name != nullptr) {
        GetFakeEnv().types[info->name] = *info;
    }
    return nullptr;
}

Object* object_dynamic_cast_assert(Object* obj, const char*, const char*, int, const char*) {
    return obj;
}

ObjectClass* object_class_dynamic_cast_assert(ObjectClass* k, const char*, const char*, int,
                                              const char*) {
    return k;
}

void qemu_chr_be_event(Chardev*, QEMUChrEvent) {}
void qemu_chr_be_write(Chardev*, const uint8_t* buf, int len) {
    GetFakeEnv().guest_writes.emplace_back(reinterpret_cast<const char*>(buf), len);
}
int error_printf(const char*, ...) {
    return 0;
}

}  // extern "C"

namespace goldfish::netsim {

// :netsim_chardev_core omits //emulator/plugin/netsim/grpc_transport so this
// test supplies CreatePacketTransport directly without a duplicate symbol.
std::unique_ptr<PacketTransport> CreatePacketTransport(PacketTransport::RecvCallback recv_cb) {
    return std::make_unique<FakePacketTransport>(std::move(recv_cb));
}

namespace {

class NetsimChardevTest : public ::testing::Test {
  protected:
    void SetUp() override {
        GetFakeEnv() = FakeChardevEnv{};
        fake_qemu_reset();
    }

    void TearDown() override {
        if (chr_ != nullptr) {
            GetFakeEnv()
                    .types.at("chardev-netsim")
                    .instance_finalize(reinterpret_cast<Object*>(chr_));
            chr_ = nullptr;
        }
        fake_qemu_reset();
    }

    std::unique_ptr<uint8_t[]> storage_;
    std::string label_ = "cellular";
    Chardev* chr_ = nullptr;
};

TEST_F(NetsimChardevTest, ReusesTransportAcrossFeOpenToggleAndDeliversPackets) {
    ::goldfish::avd::FakeAvdUniverse fake_avd;
    auto& env = GetFakeEnv();

    netsim_chardev_register_types();
    ChardevClass chr_class{};
    env.types.at("chardev-netsim").class_init(reinterpret_cast<ObjectClass*>(&chr_class), nullptr);

    const TypeInfo& cellular = env.types.at("chardev-netsim-cellular");
    storage_ = std::make_unique<uint8_t[]>(cellular.instance_size);
    std::memset(storage_.get(), 0, cellular.instance_size);
    chr_ = reinterpret_cast<Chardev*>(storage_.get());
    chr_->label = label_.data();
    cellular.instance_init(reinterpret_cast<Object*>(chr_));

    chr_class.chr_set_fe_open(chr_, 1);
    EXPECT_EQ(env.transport_create_count, 1);
    ASSERT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.guest_writes[0], "+CFUN: 0\r\n");

    const std::string partial_at = "AT+CG";
    chr_class.chr_write(chr_, reinterpret_cast<const uint8_t*>(partial_at.data()),
                        partial_at.size());
    Packet stale_packet{'+', 'C', 'R', 'E', 'G', ':', ' ', '1', '\r', '\n'};
    EXPECT_FALSE(env.recv_cb(stale_packet));
    EXPECT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.next_recv_count, 0);

    chr_class.chr_set_fe_open(chr_, 0);
    EXPECT_EQ(env.next_recv_count, 1);
    fake_qemu_advance_ms(1);
    EXPECT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.next_recv_count, 1);

    chr_class.chr_set_fe_open(chr_, 1);
    EXPECT_EQ(env.transport_create_count, 1);
    EXPECT_EQ(env.transport_destroy_count, 0);
    ASSERT_EQ(env.guest_writes.size(), 2);
    EXPECT_EQ(env.guest_writes[1], "+CFUN: 0\r\n");

    const std::string full_at = "AT+CFUN=1\r";
    chr_class.chr_write(chr_, reinterpret_cast<const uint8_t*>(full_at.data()), full_at.size());
    ASSERT_EQ(env.sent_packets.size(), 1);
    EXPECT_EQ(std::string(env.sent_packets[0].begin(), env.sent_packets[0].end()), "AT+CFUN=1\r");

    Packet incoming{'O', 'K', '\r', '\n'};
    EXPECT_FALSE(env.recv_cb(incoming));
    EXPECT_EQ(env.guest_writes.size(), 2);
    EXPECT_EQ(env.next_recv_count, 1);

    fake_qemu_advance_ms(1);
    ASSERT_EQ(env.guest_writes.size(), 3);
    EXPECT_EQ(env.guest_writes.back(), "OK\r\n");
    EXPECT_EQ(env.next_recv_count, 2);

    env.types.at("chardev-netsim").instance_finalize(reinterpret_cast<Object*>(chr_));
    chr_ = nullptr;
    EXPECT_EQ(env.transport_destroy_count, 1);
}

}  // namespace
}  // namespace goldfish::netsim
