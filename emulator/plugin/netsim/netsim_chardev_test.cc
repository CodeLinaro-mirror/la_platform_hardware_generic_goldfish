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
#include "migration/snapshot.h"
#include "qemu/main-loop.h"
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
        fake_qemu_set_bql_tracking(true);
        bql_lock();
        netsim_chardev_register_types();
        GetFakeEnv()
                .types.at("chardev-netsim")
                .class_init(reinterpret_cast<ObjectClass*>(&chr_class_), nullptr);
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

    void CreateChardev(const std::string& type) {
        const TypeInfo& info = GetFakeEnv().types.at(type);
        storage_ = std::make_unique<uint8_t[]>(info.instance_size);
        std::memset(storage_.get(), 0, info.instance_size);
        chr_ = reinterpret_cast<Chardev*>(storage_.get());
        chr_->label = label_.data();
        info.instance_init(reinterpret_cast<Object*>(chr_));
    }

    static void FireLoad(QemuSnapshotPhase phase) {
        QemuSnapshotProgress progress{};
        progress.operation = QEMU_SNAPSHOT_OP_LOAD;
        progress.phase = phase;
        fake_qemu_fire_snapshot_progress(&progress);
    }

    ::goldfish::avd::FakeAvdUniverse fake_avd_;
    ChardevClass chr_class_{};
    std::unique_ptr<uint8_t[]> storage_;
    std::string label_ = "cellular";
    Chardev* chr_ = nullptr;
};

TEST_F(NetsimChardevTest, ReusesTransportAcrossFeOpenToggleAndDeliversPackets) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-cellular");

    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_EQ(env.transport_create_count, 1);
    EXPECT_TRUE(env.guest_writes.empty());

    const std::string partial_at = "AT+CG";
    chr_class_.chr_write(chr_, reinterpret_cast<const uint8_t*>(partial_at.data()),
                         partial_at.size());
    Packet stale_packet{'+', 'C', 'R', 'E', 'G', ':', ' ', '1', '\r', '\n'};
    EXPECT_FALSE(env.recv_cb(stale_packet));
    EXPECT_TRUE(env.guest_writes.empty());
    EXPECT_EQ(env.next_recv_count, 0);

    chr_class_.chr_set_fe_open(chr_, 0);
    EXPECT_EQ(env.next_recv_count, 1);
    fake_qemu_advance_ms(1);
    EXPECT_TRUE(env.guest_writes.empty());
    EXPECT_EQ(env.next_recv_count, 1);

    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_EQ(env.transport_create_count, 1);
    EXPECT_EQ(env.transport_destroy_count, 0);
    EXPECT_TRUE(env.guest_writes.empty());

    const std::string full_at = "AT+CFUN=1\r";
    chr_class_.chr_write(chr_, reinterpret_cast<const uint8_t*>(full_at.data()), full_at.size());
    ASSERT_EQ(env.sent_packets.size(), 1);
    EXPECT_EQ(std::string(env.sent_packets[0].begin(), env.sent_packets[0].end()), "AT+CFUN=1\r");

    Packet incoming{'O', 'K', '\r', '\n'};
    EXPECT_FALSE(env.recv_cb(incoming));
    EXPECT_TRUE(env.guest_writes.empty());
    EXPECT_EQ(env.next_recv_count, 1);

    fake_qemu_advance_ms(1);
    ASSERT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.guest_writes.back(), "OK\r\n");
    EXPECT_EQ(env.next_recv_count, 2);

    env.types.at("chardev-netsim").instance_finalize(reinterpret_cast<Object*>(chr_));
    chr_ = nullptr;
    EXPECT_EQ(env.transport_destroy_count, 1);
}

TEST_F(NetsimChardevTest, SnapshotLoadResetsGuestOnNextOpenOnly) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-cellular");

    FireLoad(QEMU_SNAPSHOT_PHASE_PREPARING);
    FireLoad(QEMU_SNAPSHOT_PHASE_COMPLETED);
    chr_class_.chr_set_fe_open(chr_, 1);
    ASSERT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.guest_writes[0], "+CFUN: 0\r\n");

    chr_class_.chr_set_fe_open(chr_, 0);
    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_EQ(env.guest_writes.size(), 1);
}

TEST_F(NetsimChardevTest, FailedSnapshotLoadDoesNotResetGuest) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-cellular");

    FireLoad(QEMU_SNAPSHOT_PHASE_PREPARING);
    FireLoad(QEMU_SNAPSHOT_PHASE_FAILED);
    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_TRUE(env.guest_writes.empty());
}

TEST_F(NetsimChardevTest, SnapshotLoadSendsUwbDeviceStateError) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-uwb");

    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_TRUE(env.guest_writes.empty());

    chr_class_.chr_set_fe_open(chr_, 0);
    FireLoad(QEMU_SNAPSHOT_PHASE_COMPLETED);
    chr_class_.chr_set_fe_open(chr_, 1);
    ASSERT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.guest_writes[0], std::string("\x60\x01\x00\x01\xff", 5));
}

}  // namespace
}  // namespace goldfish::netsim
