// Copyright 2024 The Android Open Source Project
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

#include "cpu_device.h"

#include <string>
#include <string_view>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"

#include "android/base/system.h"
#include "android/cpu/cpu_accelerator.h"
#include "android/goldfish/avd.h"
#include "android/goldfish/hardware_config.h"
#include "android/status/status_macros.h"

namespace android::goldfish {

namespace {

using namespace std::string_view_literals;
using android::base::System;

Avd::CpuArchitecture the_forced_arch = Avd::CpuArchitecture::kUnknown;

Avd::CpuArchitecture getHostArch() {
    if (the_forced_arch != Avd::CpuArchitecture::kUnknown) {
        return the_forced_arch;
    }

#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
    return Avd::CpuArchitecture::kArm;
#elif defined(__x86_64__)
    return Avd::CpuArchitecture::kX86;
#else
    return Avd::CpuArchitecture::kUnknown;
#endif
}

bool getAccelForcedOff(const EmulatorConfig& emulator) {
    if (char* accel = emulator.opts().accel; accel && std::string_view(accel) == "off"sv) {
        return true;
    }
    return false;
}

absl::StatusOr<std::string> getAccelString(const EmulatorConfig& emulator,
                                           Avd::CpuArchitecture host_arch,
                                           Avd::CpuArchitecture target_arch) {
    if (getAccelForcedOff(emulator)) {
        if (System::Get()->GetEnvironmentVariable("ANDROID_I_WANT_MY_TCG") != "yes") {
            return absl::InvalidArgumentError(
                    "Software CPU emulation (-accel off) is not supported. A hardware CPU "
                    "accelerator is required (or set ANDROID_I_WANT_MY_TCG=yes to force TCG "
                    "software emulation).");
        }
        LOG(WARNING) << "-accel off option passed so forcing TCG. This will "
                     << "result in a very slow emulator!";
        return "tcg";
    }

    auto supported = GetCurrentCpuAccelerator();
    if (supported == CPU_ACCELERATOR_NONE) {
        return absl::InvalidArgumentError(
                "CPU accelerator not available. If you really want to use TCG then set "
                "ANDROID_I_WANT_MY_TCG=yes and pass -accel off");
    }

    if (target_arch != host_arch) {
        LOG(WARNING) << "target arch does not match host arch so forcing TCG. "
                     << "This will result in a very slow emulator!";
        return absl::InvalidArgumentError(
                "CPU accelerator does not match target arch. If you really want to use TCG then "
                "set ANDROID_I_WANT_MY_TCG=yes and pass -accel off");
    }

    // TODO(whollins): support any other values of -accel flag?

    return CpuAcceleratorToString(supported);
}

// First Android API level whose x86 guest kernel boots with `-cpu host` on
// every supported KVM host and handles `tsc-deadline` when `no-kvmclock` leaves
// `tsc_khz == 0` under nested virtualization:
// - With `-cpu host`, the API 24-25 Linux 3.10 kernels crash `init`
//   (SIGSEGV -> kernel panic) on AMD Zen 3/4 hosts (b/583283278).
// - With `SandyBridge` exposing `tsc-deadline` while `kernel_device.cc` passes
//   `no-kvmclock` for API < 26, nested-KVM PIO/MMIO TSC calibration failure
//   leaves `tsc_khz == 0` and Linux 3.10 divides by zero in `setup_APIC_timer`
//   -> `clockevents_config` (b/584312225).
constexpr int kHostCpuModelMinApiLevel = 26;

absl::StatusOr<std::string> getCpuString(Avd::CpuArchitecture target_arch,
                                         std::string_view accelerator, int api_level) {
    switch (target_arch) {
    case Avd::CpuArchitecture::kArm:
        return accelerator == "tcg"sv ? "cortex-a53" : "max";
    case Avd::CpuArchitecture::kX86: {
        const bool disable_tsc_deadline = api_level > 0 && api_level < kHostCpuModelMinApiLevel;
        if (accelerator == "aehd"sv) {
            return disable_tsc_deadline ? "SandyBridge,-rdtscp,-tsc-deadline"
                                        : "SandyBridge,-rdtscp";
        }
        if (accelerator == "kvm"sv && !disable_tsc_deadline) {
            return "host";
        }
        return disable_tsc_deadline ? "SandyBridge,-tsc-deadline" : "SandyBridge";
    }
    case Avd::CpuArchitecture::kRiscV:
    case Avd::CpuArchitecture::kUnknown:
    default:
        return absl::UnimplementedError("No CPU available for target architecture");
    }
}

absl::StatusOr<int> getCores(const EmulatorConfig& emulator, const HardwareConfig& hw) {
    if (auto* c = emulator.opts().cores; c != nullptr) {
        uint64_t cores;
        if (absl::SimpleAtoi(c, &cores)) {
            return cores;
        } else {
            return absl::InvalidArgumentError(absl::StrCat("Failed to parse -cores flag: ", c));
        }
    }
    return hw.hw_cpu_ncore;
}

}  // namespace

// static
void CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture arch) {
    the_forced_arch = arch;
}

absl::Status CpuDevice::initialize(const EmulatorConfig& emulator) {
    // TODO(jansene): do a series of checks.
    // TODO(invoking qemu --accel help will give supported hypervisors)
    // TODO(invoking qemu --cpu help will give supported cpus)

    const Avd& avd = emulator.avd();
    auto target_arch = avd.Arch();
    auto aehd_enable = System::Get()->GetEnvironmentVariable("ENABLE_AEHD_IN_QEMU");

    if (aehd_enable.empty() || aehd_enable.compare("1")) {
        ASSIGN_OR_RETURN(mAccelerator, getAccelString(emulator, getHostArch(), target_arch));
    } else {
        mAccelerator = "aehd";
    }
    ASSIGN_OR_RETURN(mCpu, getCpuString(target_arch, mAccelerator, avd.ApiLevel()));
    ASSIGN_OR_RETURN(mCores, getCores(emulator, avd.Hw()));

    return absl::OkStatus();
}

std::vector<std::string> CpuDevice::getQemuParameters(const EmulatorConfig& emulator) const {
    return {
        "-smp", std::to_string(mCores), "-cpu", mCpu, "-accel", mAccelerator,
    };
}

absl::flat_hash_map<std::string, std::string> CpuDevice::getQemuEnv(
        const EmulatorConfig& /*emulator*/) const {
    // TODO: Pass through KVM_DEVICE_NAME if custom KVM device paths need to be
    // supported in QEMU.
    return {};
}

}  // namespace android::goldfish
