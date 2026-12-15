/* Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include "absl/time/time.h"

#include "studio_stats_wrapper.h"

namespace goldfish::metrics {

struct MetricsEvent {
    uint64_t time_ms;
    android_studio::AndroidStudioEvent as_event;
};

class MetricsWriter {
  public:
    /// Default interval between periodic Flush() calls on MetricsReporter's
    /// worker thread. Matches emu-main-dev's AsyncMetricsReporter::kFlushIntervalMs.
    static constexpr absl::Duration kDefaultFlushInterval = absl::Minutes(20);

    virtual ~MetricsWriter() = default;
    virtual void Write(MetricsEvent event) = 0;

    /// Performs periodic writer maintenance (uploading buffered events,
    /// refreshing lock files, or rotating spool files).
    ///
    /// Called by MetricsReporter on its worker thread every FlushInterval()
    /// without holding the reporter's queue lock.
    virtual void Flush() {}

    /// Returns the interval between periodic Flush() calls on MetricsReporter's
    /// worker thread.
    ///
    /// Called once by MetricsReporter::SetWriter() before the worker thread
    /// starts, so it never runs concurrently with Write(), Flush(), or
    /// BeginShutdown(). Must return a positive duration.
    ///
    /// @return Positive maintenance interval (defaults to kDefaultFlushInterval).
    virtual absl::Duration FlushInterval() const { return kDefaultFlushInterval; }

    /// Signals that shutdown has begun and starts the final upload budget.
    ///
    /// From this point on, any in-flight, already-scheduled, or final Flush()
    /// must finish within @p upload_budget in total, and failed uploads should
    /// be dropped rather than retried. May be called concurrently from another
    /// thread while Write() or Flush() is running (or right before a scheduled
    /// Flush() enters).
    ///
    /// @param upload_budget Maximum total time allowed for remaining uploads.
    virtual void BeginShutdown([[maybe_unused]] absl::Duration upload_budget) {}
};

}  // namespace goldfish::metrics
