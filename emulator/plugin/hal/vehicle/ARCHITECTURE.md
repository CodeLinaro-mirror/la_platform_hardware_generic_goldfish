# Component: Vehicle HAL (VHAL)

**Role:** Simulates Android Automotive Vehicle Hardware Abstraction Layer (VHAL) properties (speed, gear, HVAC, night mode, fuel/battery level).
**Location:** `hardware/generic/goldfish/emulator/plugin/hal/vehicle`
**Namespace:** `goldfish::devices`

## Integration Guide
| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `VehicleDevice` | `:vehicle` | `include/goldfish/devices/vehicle/vehicle_device.h` | Vehicle HAL plugin device communicating with guest Car Service. |

## Critical Infrastructure
* **VHAL Property Protocol:** Translates between host `VehiclePropValue` and guest `vhal_proto::EmulatorMessage` over the `pipe:qemud:car` QEMUD channel (`RegisterHalQemuDevice`).
* **State Synchronization:** Integrates with `avd_universe::VehicleState` to reflect automotive sensor changes injected via gRPC or UI, and requests all initial properties (`GET_PROPERTY_ALL_CMD`) on guest connection.

## Dependencies
* **State Model:** `//emulator/plugin/avd_universe:vehicle`.
* **HAL Connector:** `//emulator/plugin/hal/connector:connector_registry`, `//emulator/plugin/hal/connector:qemud`.
* **Protos:** `@aemu//protos/services/incubating/car:vehicle_service_cc_proto`, `:vehicle_hal_cc_proto`.

## Threading Model
* **Thread Safe:** Property injection and listener notifications are synchronized.
