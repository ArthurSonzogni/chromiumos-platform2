// Copyright 2022 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "metrics/structured/recorder_singleton.h"

#include <memory>
#include <utility>

#include <base/no_destructor.h>
#include <base/synchronization/lock.h>
#include <base/time/time.h>

#include "metrics/structured/recorder_impl.h"

namespace metrics::structured {
namespace {

constexpr char kEventsPath[] = "/var/lib/metrics/structured/events";

constexpr char kKeysPath[] = "/var/lib/metrics/structured/keys";

// Max bytes size for event proto in-memory before a flush is triggered.
constexpr int kMaxEventBytesSize = 10000;  // 10KB

// Max time elapsed since last write before a flush of events is triggered. Set
// to 0 so events are flushed immediately and are not lost at process exit when
// callers do not explicitly call Flush().
constexpr base::TimeDelta kFlushTimeLimitSeconds = base::Seconds(0);

}  // namespace

RecorderSingleton* RecorderSingleton::GetInstance() {
  static base::NoDestructor<RecorderSingleton> recorder_singleton{};
  return recorder_singleton.get();
}

Recorder* RecorderSingleton::GetRecorder() {
  base::AutoLock auto_lock(lock_);
  // Create a default recorder if one does not exist.
  if (!owned_recorder_) {
    if (recorder_factory_for_test_) {
      owned_recorder_ = recorder_factory_for_test_.Run();
    } else {
      owned_recorder_ = std::unique_ptr<RecorderImpl>(new RecorderImpl(
          kEventsPath, kKeysPath,
          Recorder::RecorderParams{
              .write_cadence = kFlushTimeLimitSeconds,
              .max_in_memory_size_bytes = kMaxEventBytesSize}));
    }
  }
  return owned_recorder_.get();
}

void RecorderSingleton::SetRecorderForTest(std::unique_ptr<Recorder> recorder) {
  base::AutoLock auto_lock(lock_);
  owned_recorder_ = std::move(recorder);
}

void RecorderSingleton::DestroyRecorderForTest() {
  base::AutoLock auto_lock(lock_);
  owned_recorder_.reset();
}

RecorderSingleton::RecorderSingleton() = default;

RecorderSingleton::RecorderSingleton(RecorderFactory recorder_factory_for_test)
    : recorder_factory_for_test_(std::move(recorder_factory_for_test)) {}

RecorderSingleton::~RecorderSingleton() = default;

}  // namespace metrics::structured
