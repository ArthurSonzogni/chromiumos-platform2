// Copyright 2024 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "metrics/structured/recorder_impl.h"

#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <base/containers/flat_set.h>
#include <base/files/file_enumerator.h>
#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/files/scoped_temp_dir.h>
#include <base/functional/bind.h>
#include <base/functional/callback.h>
#include <base/functional/callback_helpers.h>
#include <base/memory/raw_ptr.h>
#include <base/run_loop.h>
#include <base/strings/strcat.h>
#include <base/strings/string_number_conversions.h>
#include <base/synchronization/waitable_event.h>
#include <base/task/sequenced_task_runner.h>
#include <base/task/thread_pool/thread_pool_instance.h>
#include <base/test/task_environment.h>
#include <base/threading/platform_thread.h>
#include <base/threading/simple_thread.h>
#include <base/time/time.h>
#include <base/values.h>
#include <brillo/files/file_util.h>
#include <gtest/gtest.h>
#include <metrics/fake_metrics_library.h>

#include "metrics/structured/lib/proto/metrics_key.pb.h"
#include "metrics/structured/proto/storage.pb.h"
#include "metrics/structured/recorder.h"
#include "metrics/structured/recorder_singleton.h"
#include "metrics/structured/structured_events.h"

namespace metrics::structured {

namespace {

// These project, event, and metric names are used for testing.
// - project: TestProjectOne
//   - event: TestEventOne
//     - metric: TestMetricOne
//     - metric: TestMetricTwo
//     - metric: TestMetricThree

// The name hash of "TestProjectOne".
constexpr uint64_t kProjectOneHash = UINT64_C(16881314472396226433);
// The name hash of "TestEventOne".
constexpr uint64_t kEventOneHash = UINT64_C(16542188217976373364);
// The name hash of "TestMetricOne".
constexpr uint64_t kMetricOneHash = UINT64_C(637929385654885975);
// The name hash of "TestMetricTwo".
constexpr uint64_t kMetricTwoHash = UINT64_C(14083999144141567134);
// The name hash of "TestMetricThree".
constexpr uint64_t kMetricThreeHash = UINT64_C(13469300759843809564);

// Name hash of "TestEventThree".
constexpr uint64_t kEventTwoHash = UINT64_C(18051195235939111613);

class ClosureThread : public base::SimpleThread {
 public:
  ClosureThread(const std::string& name, base::OnceClosure task)
      : base::SimpleThread(name), task_(std::move(task)) {}

  void Run() override { std::move(task_).Run(); }

 private:
  base::OnceClosure task_;
};

}  // namespace

class RecorderTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_dir_.CreateUniqueTempDir());
    ASSERT_TRUE(base::CreateDirectory(GetEventPath()));

    // Create and set a test recorder.
    RecorderSingleton::GetInstance()->SetRecorderForTest(CreateNewRecorder(
        GetEventPath().value(), GetKeyPath().value(),
        Recorder::RecorderParams{.write_cadence = base::Seconds(0),
                                 .max_in_memory_size_bytes = 100000},
        GetResetCounterPath(), std::make_unique<FakeMetricsLibrary>()));
  }

  void TearDown() override {
    RecorderSingleton::GetInstance()->DestroyRecorderForTest();
  }

  base::FilePath GetKeyPath() { return temp_dir_.GetPath().Append("keys"); }
  base::FilePath GetEventPath() { return temp_dir_.GetPath().Append("events"); }
  base::FilePath GetResetCounterPath() {
    return temp_dir_.GetPath().Append("reset_counter");
  }

  // Read the on-disk file and return the information about the key for
  // |project_name_hash|. Fails if a key does not exist.
  KeyProto GetKey(const uint64_t project_name_hash) {
    std::string proto_str;
    // CHECK(base::PathIsReadable(GetKeyPath()));
    CHECK(base::PathIsWritable(GetKeyPath()));
    CHECK(base::PathExists(GetKeyPath()));
    CHECK(base::ReadFileToString(GetKeyPath(), &proto_str));
    KeyDataProto proto;
    CHECK(proto.ParseFromString(proto_str));

    const auto it = proto.keys().find(project_name_hash);
    CHECK(it != proto.keys().end());
    return it->second;
  }

  // Reads from disk all events persisted.
  std::vector<StructuredEventProto> GetEvents() {
    std::vector<StructuredEventProto> events;
    base::FileEnumerator file_iter(GetEventPath(), false,
                                   base::FileEnumerator::FILES);
    for (base::FilePath path = file_iter.Next(); !path.empty();
         path = file_iter.Next()) {
      std::string proto_str;
      CHECK(base::ReadFileToString(path, &proto_str));
      EventsProto proto;
      CHECK(proto.ParseFromString(proto_str));

      for (const StructuredEventProto& event_proto : proto.non_uma_events()) {
        events.emplace_back(event_proto);
      }
    }
    return events;
  }

  void PopulateResetCounterFile(std::string reset_counter) {
    EXPECT_TRUE(base::WriteFile(GetResetCounterPath(), reset_counter));
  }

  std::unique_ptr<RecorderImpl> CreateNewRecorder(
      const std::string& events_directory,
      const std::string& keys_path,
      Recorder::RecorderParams params,
      const base::FilePath& reset_counter_file,
      std::unique_ptr<MetricsLibraryInterface> metrics_library) {
    return std::unique_ptr<RecorderImpl>(
        new RecorderImpl(events_directory, keys_path, params,
                         reset_counter_file, std::move(metrics_library)));
  }

  base::ScopedTempDir temp_dir_;
};

TEST_F(RecorderTest, WriteEvent) {
  events::test_project_one::TestEventOne event1;
  event1.SetTestMetricOne("test").SetTestMetricTwo(1).SetTestMetricThree(2.0);

  EXPECT_TRUE(RecorderSingleton::GetInstance()->GetRecorder()->Record(event1));

  // Check that the project key exists and contains something.
  KeyProto key = GetKey(kProjectOneHash);
  EXPECT_TRUE(key.has_key());

  // There should only be one recorded event.
  EXPECT_EQ(GetEvents().size(), 1);
  StructuredEventProto event = GetEvents().front();
  EXPECT_EQ(event.event_name_hash(), kEventOneHash);

  // Ensure that recorded event is the same.
  StructuredEventProto_Metric metric1 = event.metrics()[0];
  EXPECT_EQ(metric1.name_hash(), kMetricOneHash);
  StructuredEventProto_Metric metric2 = event.metrics()[1];
  EXPECT_EQ(metric2.name_hash(), kMetricTwoHash);
  EXPECT_EQ(metric2.value_int64(), 1);
  StructuredEventProto_Metric metric3 = event.metrics()[2];
  EXPECT_EQ(metric3.name_hash(), kMetricThreeHash);
  EXPECT_EQ(metric3.value_double(), 2.0);

  // Ensure that no sequence metadata has been attached.
  EXPECT_FALSE(event.has_event_sequence_metadata());
}

TEST_F(RecorderTest, SequenceMetadataAttached) {
  PopulateResetCounterFile("5");

  events::test_project_two::TestEventThree event3;
  event3.SetTestMetricFour("abcd");
  EXPECT_TRUE(RecorderSingleton::GetInstance()->GetRecorder()->Record(event3));

  // There should only be one recorded event.
  EXPECT_EQ(GetEvents().size(), 1);
  StructuredEventProto event = GetEvents().front();
  EXPECT_EQ(event.event_name_hash(), kEventTwoHash);

  // Ensure that sequence metadata is correctly attached.
  EXPECT_EQ(event.event_sequence_metadata().reset_counter(), 5);
  EXPECT_NE(event.event_sequence_metadata().system_uptime(),
            kCounterFileUnread);
}

TEST_F(RecorderTest, EventsFlushOnDestruction) {
  std::unique_ptr<RecorderImpl> test_recorder = CreateNewRecorder(
      GetEventPath().value(), GetKeyPath().value(),
      Recorder::RecorderParams{.write_cadence = base::Seconds(10000),
                               .max_in_memory_size_bytes = 1000},
      GetResetCounterPath(), std::make_unique<FakeMetricsLibrary>());

  events::test_project_one::TestEventOne event1;
  event1.SetTestMetricOne("test").SetTestMetricTwo(1).SetTestMetricThree(2.0);
  EXPECT_TRUE(test_recorder->Record(event1));

  // A flush should not have triggered yet.
  EXPECT_EQ(GetEvents().size(), 0);

  // Destroy the recorder.
  test_recorder.reset();

  // Event should have been flushed.
  EXPECT_EQ(GetEvents().size(), 1);
}

TEST_F(RecorderTest, ConcurrentRecordAndFlush) {
  PopulateResetCounterFile("7");

  // Use a non-zero write_cadence and small byte threshold so the flusher
  // thread genuinely contends with AddEvent() over buffered events, alongside
  // size-triggered flushes inside AddEvent().
  RecorderSingleton::GetInstance()->SetRecorderForTest(CreateNewRecorder(
      GetEventPath().value(), GetKeyPath().value(),
      Recorder::RecorderParams{.write_cadence = base::Seconds(10000),
                               .max_in_memory_size_bytes = 512},
      GetResetCounterPath(), std::make_unique<FakeMetricsLibrary>()));

  constexpr int kNumThreads = 4;
  constexpr int kEventsPerThread = 50;

  base::WaitableEvent start_event;
  std::atomic<bool> stop_flushing{false};

  ClosureThread flusher(
      "flusher",
      base::BindOnce(
          [](base::WaitableEvent* start_event,
             std::atomic<bool>* stop_flushing) {
            start_event->Wait();
            while (!stop_flushing->load(std::memory_order_relaxed)) {
              RecorderSingleton::GetInstance()->GetRecorder()->Flush();
              base::PlatformThread::YieldCurrentThread();
            }
          },
          &start_event, &stop_flushing));
  flusher.Start();

  std::vector<std::unique_ptr<ClosureThread>> writers;
  writers.reserve(kNumThreads);
  for (int t = 0; t < kNumThreads; ++t) {
    writers.push_back(std::make_unique<ClosureThread>(
        "writer_" + std::to_string(t),
        base::BindOnce(
            [](base::WaitableEvent* start_event, int t, int events_per_thread) {
              start_event->Wait();
              for (int i = 0; i < events_per_thread; ++i) {
                if (i % 2 == 0) {
                  events::test_project_one::TestEventOne event1;
                  event1.SetTestMetricOne("val_" + std::to_string(t))
                      .SetTestMetricTwo(i)
                      .SetTestMetricThree(1.5);
                  EXPECT_TRUE(event1.Record());
                } else {
                  events::test_project_two::TestEventThree event3;
                  event3.SetTestMetricFour("seq_" + std::to_string(t));
                  EXPECT_TRUE(event3.Record());
                }
              }
            },
            &start_event, t, kEventsPerThread)));
    writers.back()->Start();
  }

  start_event.Signal();
  for (auto& w : writers) {
    w->Join();
  }
  stop_flushing.store(true, std::memory_order_relaxed);
  flusher.Join();

  RecorderSingleton::GetInstance()->GetRecorder()->Flush();

  std::vector<StructuredEventProto> events = GetEvents();
  EXPECT_EQ(events.size(), kNumThreads * kEventsPerThread);
  EXPECT_TRUE(GetKey(kProjectOneHash).has_key());

  int sequence_events = 0;
  for (const auto& event : events) {
    if (event.event_name_hash() == kEventTwoHash) {
      EXPECT_EQ(event.event_sequence_metadata().reset_counter(), 7);
      ++sequence_events;
    }
  }
  EXPECT_EQ(sequence_events, (kNumThreads * kEventsPerThread) / 2);
}

class RecorderSingletonTest : public testing::Test {
 protected:
  class NoOpRecorder : public Recorder {
   public:
    bool Record(const EventBase& event) override { return true; }
    void Flush() override {}
  };

  RecorderSingleton CreateSingleton() {
    return RecorderSingleton(base::BindRepeating(
        [](std::atomic<int>* calls) -> std::unique_ptr<Recorder> {
          calls->fetch_add(1, std::memory_order_relaxed);
          return std::make_unique<NoOpRecorder>();
        },
        &factory_calls_));
  }

  std::atomic<int> factory_calls_{0};
};

TEST_F(RecorderSingletonTest, ConcurrentGetRecorderReturnsSingleInstance) {
  RecorderSingleton singleton = CreateSingleton();

  constexpr int kNumThreads = 8;
  base::WaitableEvent start_event;
  std::vector<Recorder*> results(kNumThreads, nullptr);
  std::vector<std::unique_ptr<ClosureThread>> threads;
  threads.reserve(kNumThreads);

  for (int i = 0; i < kNumThreads; ++i) {
    threads.push_back(std::make_unique<ClosureThread>(
        "get_recorder_" + std::to_string(i),
        base::BindOnce(
            [](base::WaitableEvent* start_event, RecorderSingleton* singleton,
               Recorder** out) {
              start_event->Wait();
              *out = singleton->GetRecorder();
              ASSERT_NE(*out, nullptr);
              (*out)->Flush();
            },
            &start_event, &singleton, &results[i])));
    threads.back()->Start();
  }

  start_event.Signal();
  for (auto& t : threads) {
    t->Join();
  }

  EXPECT_EQ(factory_calls_.load(), 1);
  ASSERT_NE(results[0], nullptr);
  for (int i = 1; i < kNumThreads; ++i) {
    EXPECT_EQ(results[i], results[0]);
  }
}

TEST_F(RecorderSingletonTest, SetAndDestroyRecorderForTestClearsAndRecreates) {
  RecorderSingleton singleton = CreateSingleton();

  // Injecting a test recorder before GetRecorder() must avoid invoking the
  // default factory.
  auto injected_recorder = std::make_unique<NoOpRecorder>();
  Recorder* injected_ptr = injected_recorder.get();
  singleton.SetRecorderForTest(std::move(injected_recorder));
  EXPECT_EQ(singleton.GetRecorder(), injected_ptr);
  EXPECT_EQ(factory_calls_.load(), 0);

  // Destroying the test recorder must clear the singleton so GetRecorder()
  // creates a fresh recorder instead of returning a dangling pointer.
  singleton.DestroyRecorderForTest();
  EXPECT_NE(singleton.GetRecorder(), nullptr);
  EXPECT_EQ(factory_calls_.load(), 1);

  // Replacing an existing recorder with a new test recorder must not invoke
  // the factory.
  auto replacement = std::make_unique<NoOpRecorder>();
  Recorder* replacement_ptr = replacement.get();
  singleton.SetRecorderForTest(std::move(replacement));
  EXPECT_EQ(singleton.GetRecorder(), replacement_ptr);
  EXPECT_EQ(factory_calls_.load(), 1);

  // Replacing with nullptr must also clear the singleton cleanly.
  singleton.SetRecorderForTest(nullptr);
  EXPECT_NE(singleton.GetRecorder(), nullptr);
  EXPECT_EQ(factory_calls_.load(), 2);
}

}  // namespace metrics::structured
