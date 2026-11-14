# Component: Storage Primitives

**Role:** Strongly-typed byte capacity value type (`StorageCapacity`) and IEEE 1541 binary unit literals for memory and storage sizing.
**Location:** `hardware/generic/goldfish/emulator/libs/storage`
**Namespace:** `android::base` / `goldfish::storage`

## Integration Guide
| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `StorageCapacity` | `@goldfish//emulator/libs/storage` | `include/goldfish/storage/storage_capacity.h` | `constexpr` byte capacity value type (`_B`, `_KiB`, `_MiB`, `_GiB`, `_TiB`, `.Bytes()`..`.TiB()`, `Align()`, `Parse()`). |

Tested in `storage_capacity_test.cc` (`@goldfish//emulator/libs/storage:storage_capacity_test`).

## Critical Infrastructure
* **Compile-Time Evaluation:** Construction, binary unit literals (`_B`, `_KiB`, `_MiB`, `_GiB`, `_TiB`), unit accessors (`.Bytes()`..`.TiB()`), `Align()`, comparisons, and arithmetic are `constexpr` and `noexcept`.
* **String Parsing & Formatting:** `StorageCapacity::Parse()` parses human-readable capacity strings (`1024`, `8k`, `2MiB`, `4GiB`, `1T`) with overflow checking via `std::from_chars`.

## Dependencies
* **Abseil:** `@abseil-cpp//absl/status`, `@abseil-cpp//absl/status:statusor`, `@abseil-cpp//absl/strings`, `@abseil-cpp//absl/strings:str_format`.

## Threading Model
* **Thread Safe:** `StorageCapacity` is an immutable-style value type with no shared mutable state.
