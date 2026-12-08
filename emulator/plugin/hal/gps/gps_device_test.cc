// Copyright (C) 2017 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
#include "goldfish/devices/gps/gps_device.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "absl/time/time.h"

#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/devices/test_connector_registry.h"

namespace goldfish::devices::gps {

using async::testing::TestEventLoop;
using goldfish::avd_universe::gps::Location;
using ::testing::IsEmpty;
using ::testing::MatchesRegex;

class GpsDeviceTest : public ::testing::Test {
    void SetUp() override {
        IGpsDevice::RegisterDevice(&location, &registry, mQemuLoop.get());
        device = registry.ConstructHalDevice<IGpsDevice>();
        test_socket = registry.HalSocket();
    }

    void TearDown() override {
        mQemuLoop->Post([this] { registry.Close(); }).IgnoreError();
        mQemuLoop->RunAll();
    }

  public:
    void clear() { test_socket->storage.clear(); }

  protected:
    const std::unique_ptr<TestEventLoop> mQemuLoop = TestEventLoop::Create();
    ObservableLocation location;
    TestConnectorRegistry registry;
    IGpsDevice* device = nullptr;
    TestHalSocket* test_socket = nullptr;
};

TEST_F(GpsDeviceTest, canCreateDevice) {
    EXPECT_NE(device, nullptr);
}

TEST_F(GpsDeviceTest, canSendLocation) {
    const Location kAmsterdam = {
        .latitude = 52.3676,
        .longitude = 4.9041,
        .speed = 0.0,
        .bearing = 0.0,
        .altitude = 0.0,
        .accuracy = 0.0,
        .satellites = 4,
    };

    location.SetValue(kAmsterdam);
    EXPECT_THAT(test_socket->storage, IsEmpty());

    mQemuLoop->RunAll();
    EXPECT_THAT(
            test_socket->storage,
            MatchesRegex(
                    R"(\$GPGGA,.*,5222.0560,N,00454.2459,E,1,04,1.0,0.00,M,0.0,M,,.*\s*\$GPRMC,.*,A,5222.0560,N,00454.2459,E,0.00,0.00,.*,0.0,W.*\s*)"));
}

// The legacy gps.ranchu HAL (API 24-29) parses the pipe as a raw NMEA byte
// stream and does not skip bytes before '$', so every sentence must be sent
// without a qemud length header.
TEST_F(GpsDeviceTest, sendsRawNmeaSentencesWithoutQemudFraming) {
    location.SetValue(Location{.latitude = 52.3676, .longitude = 4.9041, .satellites = 4});
    mQemuLoop->RunAll();

    const std::string& stream = test_socket->storage;
    ASSERT_FALSE(stream.empty());
    std::vector<std::string> sentences;
    size_t start = 0;
    while (start < stream.size()) {
        const size_t end = stream.find("\r\n", start);
        ASSERT_NE(end, std::string::npos) << "Unterminated sentence: " << stream.substr(start);
        sentences.push_back(stream.substr(start, end - start));
        start = end + 2;
    }
    ASSERT_EQ(sentences.size(), 2u);
    EXPECT_THAT(sentences[0], ::testing::StartsWith("$GPGGA,"));
    EXPECT_THAT(sentences[1], ::testing::StartsWith("$GPRMC,"));
    for (const std::string& sentence : sentences) {
        // Exactly one '$', at the start, and a "*XX" checksum at the end.
        EXPECT_EQ(sentence.rfind('$'), 0u) << sentence;
        ASSERT_GE(sentence.size(), 3u);
        EXPECT_EQ(sentence[sentence.size() - 3], '*') << sentence;
    }
}

TEST_F(GpsDeviceTest, zeroSatellitesReportsLossOfFix) {
    const Location kTunnelNoFix = {
        .latitude = 52.3676,
        .longitude = 4.9041,
        .speed = 0.0,
        .bearing = 0.0,
        .altitude = 0.0,
        .accuracy = 0.0,
        .satellites = 0,
    };

    location.SetValue(kTunnelNoFix);
    mQemuLoop->RunAll();
    EXPECT_THAT(
            test_socket->storage,
            MatchesRegex(
                    R"(\$GPGGA,.*,5222.0560,N,00454.2459,E,0,00,1.0,0.00,M,0.0,M,,.*\s*\$GPRMC,.*,V,5222.0560,N,00454.2459,E,0.00,0.00,.*,0.0,W.*\s*)"));
}

TEST_F(GpsDeviceTest, disabledSignalReportsLossOfFix) {
    const Location kSignalOff = {
        .latitude = 52.3676,
        .longitude = 4.9041,
        .speed = 0.0,
        .bearing = 0.0,
        .altitude = 0.0,
        .accuracy = 0.0,
        .satellites = 4,
        .signal_enabled = false,
    };

    location.SetValue(kSignalOff);
    mQemuLoop->RunAll();
    EXPECT_THAT(
            test_socket->storage,
            MatchesRegex(
                    R"(\$GPGGA,.*,5222.0560,N,00454.2459,E,0,00,1.0,0.00,M,0.0,M,,.*\s*\$GPRMC,.*,V,5222.0560,N,00454.2459,E,0.00,0.00,.*,0.0,W.*\s*)"));
}

TEST_F(GpsDeviceTest, accuracyMapsToGpggaHdopField) {
    const Location kDegradedAccuracy = {
        .latitude = 52.3676,
        .longitude = 4.9041,
        .speed = 0.0,
        .bearing = 0.0,
        .altitude = 0.0,
        .accuracy = 25.5,
        .satellites = 6,
    };

    location.SetValue(kDegradedAccuracy);
    mQemuLoop->RunAll();
    EXPECT_THAT(
            test_socket->storage,
            MatchesRegex(
                    R"(\$GPGGA,.*,5222.0560,N,00454.2459,E,1,06,25.5,0.00,M,0.0,M,,.*\s*\$GPRMC,.*,A,5222.0560,N,00454.2459,E,0.00,0.00,.*,0.0,W.*\s*)"));
}

TEST_F(GpsDeviceTest, usesInitialObservableLocationOnConnect) {
    ObservableLocation preset_location;
    preset_location.SetValue(Location{
        .latitude = 52.3676,
        .longitude = 4.9041,
        .speed = 0.0,
        .bearing = 0.0,
        .altitude = 0.0,
        .accuracy = 3.5,
        .satellites = 7,
    });

    TestConnectorRegistry preset_registry;
    IGpsDevice::RegisterDevice(&preset_location, &preset_registry, mQemuLoop.get());
    IGpsDevice* preset_device = preset_registry.ConstructHalDevice<IGpsDevice>();
    TestHalSocket* preset_socket = preset_registry.HalSocket();

    mQemuLoop->Post([preset_device] { preset_device->OnConnect(); }).IgnoreError();
    mQemuLoop->RunAll();
    mQemuLoop->AdvanceClock(absl::Seconds(1));

    EXPECT_THAT(
            preset_socket->storage,
            MatchesRegex(
                    R"(\$GPGGA,.*,5222.0560,N,00454.2459,E,1,07,3.5,0.00,M,0.0,M,,.*\s*\$GPRMC,.*,A,5222.0560,N,00454.2459,E,0.00,0.00,.*,0.0,W.*\s*)"));

    mQemuLoop->Post([&preset_registry] { preset_registry.Close(); }).IgnoreError();
    mQemuLoop->RunAll();
}

TEST_F(GpsDeviceTest, periodicTimerSendsLocationOnQemuLoopAndStopsOnClose) {
    mQemuLoop->Post([this] { device->OnConnect(); }).IgnoreError();
    mQemuLoop->RunAll();
    EXPECT_THAT(test_socket->storage, IsEmpty());

    mQemuLoop->AdvanceClock(absl::Seconds(1));
    EXPECT_THAT(
            test_socket->storage,
            MatchesRegex(
                    R"(\$GPGGA,.*,3725.3211,N,12205.0383,W,1,08,1.0,10.00,M,0.0,M,,.*\s*\$GPRMC,.*,A,3725.3211,N,12205.0383,W,0.00,0.00,.*,0.0,W.*\s*)"));

    clear();
    mQemuLoop->Post([this] { registry.Close(); }).IgnoreError();
    mQemuLoop->RunAll();

    // Advancing the clock or updating location after OnClose must not send packets.
    mQemuLoop->AdvanceClock(absl::Seconds(1));
    location.SetValue(Location{.latitude = 52.3676, .longitude = 4.9041});
    mQemuLoop->RunAll();
    EXPECT_THAT(test_socket->storage, IsEmpty());
}

}  // namespace goldfish::devices::gps
