// Copyright 2022 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef MISSIVE_MISSIVE_MISSIVE_ARGS_H_
#define MISSIVE_MISSIVE_MISSIVE_ARGS_H_

#include <string>
#include <vector>

#include <base/functional/callback_forward.h>
#include <base/functional/callback_helpers.h>
#include <base/memory/weak_ptr.h>
#include <base/thread_annotations.h>
#include <base/threading/sequence_bound.h>
#include <base/time/time.h>
#include <featured/feature_library.h>

#include "missive/util/statusor.h"

namespace reporting {

// The body of the SequenceBound arguments container.
class MissiveArgs {
 public:
  // Collector feature parameters:
  static constexpr VariationsFeature kCollectorFeature{
      "CrOSLateBootMissiveCollector", FEATURE_ENABLED_BY_DEFAULT};
  static constexpr char kEnqueuingRecordTallierParameter[] =
      "enqueuing_record_tallier";
  static constexpr char kCpuCollectorIntervalParameter[] =
      "cpu_collector_interval";
  static constexpr char kStorageCollectorIntervalParameter[] =
      "storage_collector_interval";
  static constexpr char kMemoryCollectorIntervalParameter[] =
      "memory_collector_interval";

  static constexpr char kEnqueuingRecordTallierDefault[] = "3m";
  static constexpr char kCpuCollectorIntervalDefault[] = "10m";
  static constexpr char kStorageCollectorIntervalDefault[] = "1h";
  static constexpr char kMemoryCollectorIntervalDefault[] = "10m";
  struct CollectionParameters {
    base::TimeDelta enqueuing_record_tallier;
    base::TimeDelta cpu_collector_interval;
    base::TimeDelta storage_collector_interval;
    base::TimeDelta memory_collector_interval;
  };

  // Storage feature parameters:
  static constexpr bool kCompressionEnabledDefault = true;
  static constexpr char kCompressionEnabledParameter[] = "compression_enabled";
  // Encryption is always enabled: `kEncryptionEnabledParameter` is ignored,
  // since feature parameters must not be able to weaken record encryption.
  static constexpr bool kEncryptionEnabledDefault = true;
  static constexpr char kEncryptionEnabledParameter[] = "encryption_enabled";
  static constexpr bool kControlledDegradationDefault = true;
  static constexpr char kControlledDegradationParameter[] =
      "controlled_degradation";
  static const char* kLegacyStorageEnabledDefault;
  static constexpr char kLegacyStorageEnabledParameter[] =
      "legacy_storage_enabled";
  // Signature verification always uses the production key:
  // `kSignatureVerificationDevEnabledParameter` is ignored, for the same reason
  // as `kEncryptionEnabledParameter`.
  static constexpr bool kSignatureVerificationDevEnabledDefault = false;
  static constexpr char kSignatureVerificationDevEnabledParameter[] =
      "signature_verification_dev_enabled";
  static constexpr VariationsFeature kStorageFeature{
      "CrOSLateBootMissiveStorage", FEATURE_ENABLED_BY_DEFAULT};
  // Dedicated kill switch (separate from `kStorageFeature` so it can be
  // disabled independently): when enabled (default), a legacy
  // (single-generation) queue that cannot restore its metadata on startup
  // (DATA_LOSS) has its files erased.
  static constexpr VariationsFeature kEraseLegacyQueueOnDataLossFeature{
      "CrOSLateBootMissiveEraseLegacyQueueOnDataLoss",
      FEATURE_ENABLED_BY_DEFAULT};
  static constexpr bool kEraseLegacyQueueOnDataLossDefault =
      kEraseLegacyQueueOnDataLossFeature.default_state ==
      FEATURE_ENABLED_BY_DEFAULT;
  struct StorageParameters {
    bool compression_enabled = kCompressionEnabledDefault;
    bool encryption_enabled = kEncryptionEnabledDefault;
    bool controlled_degradation = kControlledDegradationDefault;
    std::string legacy_storage_enabled = kLegacyStorageEnabledDefault;
    bool signature_verification_dev_enabled =
        kSignatureVerificationDevEnabledDefault;
    bool erase_legacy_queue_on_data_loss = kEraseLegacyQueueOnDataLossDefault;
  };

  // Configuration file feature parameters:
  static constexpr bool kBlockingDestinationsEnabledDefault = false;
  static constexpr char kBlockingDestinationsEnabledParameter[] =
      "blocking_destinations_enabled";
  static constexpr bool kBlockingMetricsEnabledDefault = false;
  static constexpr char kBlockingMetricsEnabledParameter[] =
      "blocking_metrics_enabled";
  static constexpr VariationsFeature kConfigFileFeature{
      "CrOSLateBootMissiveConfigurationFile", FEATURE_DISABLED_BY_DEFAULT};
  struct ConfigFileParameters {
    bool blocking_destinations_enabled = kBlockingDestinationsEnabledDefault;
    bool blocking_metrics_enabled = kBlockingMetricsEnabledDefault;
  };

  explicit MissiveArgs(feature::PlatformFeaturesInterface* feature_lib);
  MissiveArgs(const MissiveArgs&) = delete;
  MissiveArgs& operator=(const MissiveArgs&) = delete;
  ~MissiveArgs();

  // Retrieves initial parameters settings after they are retrieved for the
  // first time.
  void GetCollectionParameters(
      base::OnceCallback<void(StatusOr<CollectionParameters>)> result_cb);
  void GetStorageParameters(
      base::OnceCallback<void(StatusOr<StorageParameters>)> result_cb);
  void GetConfigFileParameters(
      base::OnceCallback<void(StatusOr<ConfigFileParameters>)> result_cb);

  // Registers a repeatable callback to be invoked every time the listener
  // notifies about possible update. `done_cb` is called once `update_cb`
  // has been registered.
  void OnCollectionParametersUpdate(
      base::RepeatingCallback<void(CollectionParameters)> update_cb,
      base::OnceClosure done_cb);
  void OnStorageParametersUpdate(
      base::RepeatingCallback<void(StorageParameters)> update_cb,
      base::OnceClosure done_cb);
  void OnConfigFileParametersUpdate(
      base::RepeatingCallback<void(ConfigFileParameters)> update_cb,
      base::OnceClosure done_cb);

 private:
  void OnParamResultInitially(
      feature::PlatformFeaturesInterface::ParamsResult result);
  void OnParamResult(feature::PlatformFeaturesInterface::ParamsResult result);

  void UpdateParameters(
      feature::PlatformFeaturesInterface::ParamsResult result);

  void EnableListeningForUpdates(base::OnceClosure done_cb);

  feature::PlatformFeaturesInterface* feature_lib_;

  const std::vector<const VariationsFeature*> features_to_load_;

  SEQUENCE_CHECKER(sequence_checker_);
  bool responded_ GUARDED_BY_CONTEXT(sequence_checker_) = false;
  CollectionParameters collection_parameters_
      GUARDED_BY_CONTEXT(sequence_checker_);
  StorageParameters storage_parameters_ GUARDED_BY_CONTEXT(sequence_checker_);
  ConfigFileParameters config_file_parameters_
      GUARDED_BY_CONTEXT(sequence_checker_);

  // `Get...Parameters` calls made before `OnParamResult` will be delayed and
  // responded after it.
  std::vector<base::OnceClosure> delayed_response_cbs_
      GUARDED_BY_CONTEXT(sequence_checker_);

  // Registered callbacks for updates.
  std::vector<base::RepeatingClosure> update_cbs_
      GUARDED_BY_CONTEXT(sequence_checker_);

  base::WeakPtrFactory<MissiveArgs> weak_ptr_factory_{this};
};

// SequenceBound arguments container.
using SequencedMissiveArgs = base::SequenceBound<MissiveArgs>;

}  // namespace reporting

#endif  // MISSIVE_MISSIVE_MISSIVE_ARGS_H_
