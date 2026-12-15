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

#include <memory>
#include <utility>

#include "grpc_transport.h"

#include "emulator/plugin/netsim/packet_transport.h"

namespace goldfish::netsim {

// Kept in a separate translation unit from grpc_transport.cc so static linking
// of unit tests that inject a custom client provider does not pull
// netsim_connection.o and its QEMU QOM dependencies.
std::unique_ptr<PacketTransport> CreatePacketTransport(PacketTransport::RecvCallback recv_cb) {
    return std::make_unique<NetsimTransport>(std::move(recv_cb));
}

}  // namespace goldfish::netsim
