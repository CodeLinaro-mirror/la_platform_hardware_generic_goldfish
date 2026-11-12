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
#pragma once

namespace android::goldfish {

// TODO(b/579556831): Finish end-to-end verification for API 25 quickboot
// (`default_boot` snapshot save at exit) and API 24.
constexpr int kMinSupportedApiLevel = 24;

// Minimum Android API level whose guest kernel builds in CONFIG_VIRTIO_INPUT.
// Earlier APIs (API 24-28) lack a virtio_input driver and require the legacy
// goldfish-events ("qwerty2", ACPI GFSH0002) SysBus device.
constexpr int kVirtioInputMinApiLevel = 29;

// Minimum Android API level where virtio-vsock is available and used by adbd
// and vendor HALs. Earlier APIs (API 24-30) disable virtio-vsock and use
// goldfish_pipe ("pipe:qemud:adb:<port>") for ADB.
constexpr int kVirtioVsockMinApiLevel = 31;

// Minimum Android API level with dual-screen foldable support
// (SupportPixelFold, HWC external foldable display, and misc/pixel_fold data).
constexpr int kMinFoldableApiLevel = 34;

// Minimum Android API level with resizable AVD support (hw.resizable.configs:
// HWC multi-configs on display 0 and display mode switches). Below it the
// resizable configs are ignored and the AVD boots as a fixed hw.lcd display.
constexpr int kMinResizableApiLevel = 34;

// Minimum Android API level whose system image knows the DESKTOP resizable
// mode (hw.resizable.configs id 3). Older images were built against the
// classic emulator, which only registers the PHONE, FOLDABLE and TABLET
// configs with the guest (its PRESET_SIZE_MAX is 3 and it ignores desktop),
// and their SurfaceFlinger mode table is sized and indexed accordingly
// (guest mode = 2 - mode): offering a 4th config confuses the guest's mode
// selection. Below this level the desktop config is dropped.
constexpr int kMinResizableDesktopModeApiLevel = 37;

// Whether a resizable AVD of `api_level` gets the DESKTOP mode.
constexpr bool SupportsResizableDesktopMode(int api_level) {
    return api_level >= kMinResizableDesktopModeApiLevel;
}

// Minimum Android API level where virtio-gpu (minigbm/gfxstream) and modern
// virtio devices replace legacy goldfish_pipe, goldfish_sync, and
// goldfish_address_space.
constexpr int kVirtioReadyApiLevel = 37;

// Whether graphics use the modern virtio-gpu (minigbm/gfxstream) path rather
// than the legacy goldfish_pipe GPU path. Enabled by default from
// `kVirtioReadyApiLevel`, or on earlier API levels when the `Minigbm` feature
// flag is enabled (e.g. via `-feature Minigbm`).
constexpr bool UseVirtioGpu(int api_level, bool minigbm_enabled) {
    return api_level >= kVirtioReadyApiLevel || minigbm_enabled;
}

// Minimum Android API level whose goldfish radio HAL
// (android.hardware.radio-service.ranchu) works with netsimd's cellular modem.
// Earlier images abort on the empty operator strings netsimd returns while
// unregistered (unguarded `operatorNumeric.substr(3)` in getMcc()/getMnc()),
// so they use the in-process modem simulator, as the classic emulator did.
constexpr int kNetsimModemMinApiLevel = 37;

// Whether telephony goes through netsimd's cellular modem (otherwise the
// launcher starts the in-process modem simulator). `api_level` is
// `Avd::ApiLevel()`.
constexpr bool UseNetsimModem(bool no_netsim_modem_opt, int api_level) {
    return !no_netsim_modem_opt && api_level >= kNetsimModemMinApiLevel;
}

}  // namespace android::goldfish
