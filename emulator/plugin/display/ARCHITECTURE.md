# Component: Display Plugin

**Role:** Abstraction layer and reactive frame pipeline for emulator displays, screenshots,
multi-display management, and WebM video recording. **Location:** `emulator/plugin/display/`
**Namespace:** `goldfish::display`
**Agent Playbook:** [`AGENTS.md`](AGENTS.md)

## Integration Guide

| Class / Interface                 | Bazel Target                                                | Header Path                                         | Description                                                                                                     |
| :-------------------------------- | :---------------------------------------------------------- | :-------------------------------------------------- | :-------------------------------------------------------------------------------------------------------------- |
| `IDisplay`                        | `@goldfish//emulator/plugin/display:base`                   | `include/goldfish/display/display.h`                | Base display interface: frame listeners, latest-frame access, `GetPixels` readback, and input event injection.  |
| `PixmanDisplay`                   | `@goldfish//emulator/plugin/display:primary_display`        | `include/goldfish/display/pixman_display.h`         | Display backed by a `pixman_image_t`, captured through `FrameProducer` and `LegacySurfaceSource`.               |
| `QemuDisplay`                     | `@goldfish//emulator/plugin/display:primary_display`        | `qemu_display.h`                                    | `PixmanDisplay` subclass owning the QEMU `DisplayChangeListener`; turns guest surface updates into frames.      |
| `IMultiDisplay`                   | `@goldfish//emulator/plugin/display:abstract_multi_display` | `include/goldfish/display/abstract_multi_display.h` | Interface for managing primary and secondary displays.                                                          |
| `VirtualDisplay`                  | `@goldfish//emulator/plugin/display:display`                | `include/goldfish/display/virtual_display.h`        | Secondary display copying gfxstream color buffers; `multi_display.cc` implements the `IMultiDisplay` registry.  |
| `VideoRecorder` / `WebMEncoder`   | `@goldfish//emulator/plugin/display:video_recorder`         | `include/goldfish/display/video_recorder.h`         | Pull-based recorder: a worker thread calls a `DrawCallback` per frame; `WebMEncoder` writes VP9 WebM (FFmpeg).  |

## Critical Infrastructure

- **Reactive Display Pipeline (`//emulator/libs/display_pipeline`):**
  - The producer of `PixmanDisplay` and `VirtualDisplay` (`FrameProducer` with a
    `LegacySurfaceSource`) captures into pooled slots and publishes immutable frames (`FramePtr`,
    a `std::shared_ptr<const SurfaceFrame>`) to the display's `DisplayFrames`.
  - Consumers (gRPC screenshot and screen-recording services, the WebRTC video source) subscribe
    with `AddFrameListener()` or fetch with `AcquireLatestFrame()` / `WaitForFreshFrame()`, then
    read pixels with `SurfaceFrame::ReadInto()`, which converts, scales, and rotates in
    `CpuReadPipeline()` (`//emulator/libs/display_pipeline:cpu_pipeline`).
- **Asynchronous Video Recording (`:video_recorder`):**
  - `VideoRecorder` does not subscribe to frames: its worker thread calls the caller's
    `DrawCallback` `fps` times a second and passes each RGB24 buffer to `WebMEncoder`, which
    encodes VP9 on its own thread (`@ffmpeg`).

## Dependencies

- **Core:** `@abseil-cpp//absl/status`, `@abseil-cpp//absl/time`.
- **Goldfish:** `//emulator/libs/display_pipeline:core`,
  `//emulator/libs/display_pipeline:cpu_pipeline`, `//emulator/libs/base`,
  `//emulator/libs/fps_calculator`, `//emulator/libs/async:async_api`,
  `//emulator/plugin/hal/multidisplay`.
- **External:** `@pixman//:pixman-1`, `@libpng//:png`, `@ffmpeg//libavcodec:avcodec`,
  `@ffmpeg//libavformat:avformat`, `@ffmpeg//libswscale:swscale`.

## Threading Model

- **Thread Safe:** `IDisplay` frame access (`AddFrameListener()`, `AcquireLatestFrame()`,
  `WaitForFreshFrame()`, `WaitForFrame()`, `CurrentFrameId()`) is thread-safe.
- **Non-Blocking Producer Contract:** Frame updates on the QEMU main loop under the BQL
  (`dpy_gfx_update`) or on the display event loop (`VirtualDisplay`) must never block on slow
  consumers. Consumers wait for frames and read pixels (`WaitForFreshFrame()`,
  `SurfaceFrame::ReadInto()`, `GetPixels()`) on their own threads, never on those two loops, and
  `WebMEncoder` encodes on its own thread.
