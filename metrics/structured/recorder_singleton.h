// Copyright 2022 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef METRICS_STRUCTURED_RECORDER_SINGLETON_H_
#define METRICS_STRUCTURED_RECORDER_SINGLETON_H_

#include <memory>

#include <base/functional/callback.h>
#include <base/no_destructor.h>
#include <base/synchronization/lock.h>
#include <base/thread_annotations.h>
#include <brillo/brillo_export.h>

#include "metrics/structured/recorder.h"

namespace metrics::structured {

// RecorderSingleton provides a way to set MockRecorder or FakeRecorder for
// testing. This is used internally by events, but shouldn't need to be
// explicitly called by clients in non-test code.
//
// Example Usage:
//   RecorderSingleton::GetInstance()->SetRecorderForTest(
//         std::move(your_mock_recorder));
class BRILLO_EXPORT RecorderSingleton {
 public:
  RecorderSingleton();
  ~RecorderSingleton();
  RecorderSingleton(const RecorderSingleton&) = delete;
  RecorderSingleton& operator=(const RecorderSingleton&) = delete;

  static RecorderSingleton* GetInstance();
  Recorder* GetRecorder();

  // Test helpers. Callers must ensure no concurrent Record()/Flush() calls are
  // in flight when replacing or destroying the global recorder.
  void SetRecorderForTest(std::unique_ptr<Recorder> recorder);
  void DestroyRecorderForTest();

 private:
  friend class RecorderSingletonTest;

  using RecorderFactory = base::RepeatingCallback<std::unique_ptr<Recorder>()>;

  explicit RecorderSingleton(RecorderFactory recorder_factory_for_test);

  const RecorderFactory recorder_factory_for_test_;

  base::Lock lock_;

  // Note that this instance is never destroyed, because GetInstance() creates a
  // base::NoDestructor instance of |this|. The unique_ptr is used to document
  // ownership.
  std::unique_ptr<Recorder> owned_recorder_ GUARDED_BY(lock_);
};

}  // namespace metrics::structured

#endif  // METRICS_STRUCTURED_RECORDER_SINGLETON_H_
