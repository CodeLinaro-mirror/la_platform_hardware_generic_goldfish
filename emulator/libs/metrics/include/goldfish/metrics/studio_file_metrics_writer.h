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

#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "goldfish/file/file.h"
#include "goldfish/metrics/metrics_writer.h"
#include "goldfish/system/steady_clock.h"

namespace goldfish::metrics {

/// Writes metrics events to Android Studio spool files (.open -> .trk).
///
/// All filesystem I/O (appending events, refreshing the .open.lock heartbeat,
/// and rotating spool files) executes on MetricsReporter's worker thread via
/// Write() and Flush(), never on an EventLoop thread.
class StudioFileMetricsWriter : public MetricsWriter {
  public:
    /// Constructs a writer for @p spool_dir and @p session_id.
    ///
    /// @param spool_dir Directory where spool (.open / .trk) and .lock files are written.
    /// @param session_id Metrics session UUID embedded in spool filenames.
    /// @param clock Monotonic clock used to measure spool file age; must outlive this writer.
    StudioFileMetricsWriter(const fs::path& spool_dir, const std::string& session_id,
                            const ::goldfish::system::SteadyClock& clock =
                                    ::goldfish::system::SteadyClock::GetRealClock());

    ~StudioFileMetricsWriter() override;

    /// Appends @p event to the active .open spool file, rotating once full.
    ///
    /// @param event Metrics event to serialize and flush to disk.
    void Write(MetricsEvent event) override ABSL_LOCKS_EXCLUDED(mutex_);

    /// Refreshes the active .open.lock heartbeat or rotates the spool file once
    /// its max duration has elapsed.
    ///
    /// No-op when no spool file is currently open. Called periodically by
    /// MetricsReporter on its worker thread every FlushInterval().
    void Flush() override ABSL_LOCKS_EXCLUDED(mutex_);

    /// Returns the periodic maintenance interval (10 s) so MetricsReporter
    /// drives lock refresh and file rotation on its worker thread.
    ///
    /// @return 10 seconds.
    absl::Duration FlushInterval() const override { return absl::Seconds(10); }

    /// Finalizes any abandoned .open files in @p spool_dir and returns the
    /// unique session IDs that had at least one abandoned file.
    ///
    /// @param spool_dir Directory containing Studio spool files.
    /// @return Unique session IDs whose abandoned .open files were finalized.
    static std::vector<std::string> FinalizeAbandonedSessionFiles(const fs::path& spool_dir);

    /// Finalizes all .open files in @p spool_dir written by (@p session_id, @p pid)
    /// after that child process has exited, without touching other processes' files.
    ///
    /// @param spool_dir Directory containing Studio spool files.
    /// @param session_id Metrics session UUID to match.
    /// @param pid Process ID of the exited child process.
    static void FinalizeProcessFiles(const fs::path& spool_dir, std::string_view session_id,
                                     uint32_t pid);

  private:
    void OpenNextFile() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);
    void FinalizeCurrentFile() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

    const fs::path spool_dir_;
    const std::string session_id_;
    const int pid_;
    const ::goldfish::system::SteadyClock& clock_;

    absl::Mutex mutex_;
    int file_counter_ ABSL_GUARDED_BY(mutex_) = 0;
    fs::path open_file_path_ ABSL_GUARDED_BY(mutex_);
    std::ofstream current_file_ ABSL_GUARDED_BY(mutex_);
    int current_file_record_count_ ABSL_GUARDED_BY(mutex_) = 0;
    absl::Duration current_file_latest_close_time_ ABSL_GUARDED_BY(mutex_) =
            absl::InfiniteDuration();

    const int kMaxRecordsPerFile = 1000;
    const absl::Duration kMaxFileDuration = absl::Seconds(10 * 60);
};

}  // namespace goldfish::metrics
