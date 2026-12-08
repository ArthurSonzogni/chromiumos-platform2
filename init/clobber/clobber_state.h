// Copyright 2018 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef INIT_CLOBBER_CLOBBER_STATE_H_
#define INIT_CLOBBER_CLOBBER_STATE_H_

#include <sys/stat.h>

#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <base/files/file.h>
#include <base/files/file_path.h>
#include <base/time/time.h>
#include <brillo/blkdev_utils/lvm.h>
#include <brillo/process/process.h>
#include <libcrossystem/crossystem.h>
#include <libdlcservice/utils_interface.h>

#include "init/clobber/clobber_lvm.h"
#include "init/clobber/clobber_state_log.h"
#include "init/clobber/clobber_ui.h"
#include "init/clobber/clobber_wipe.h"

class ClobberState {
 public:
  struct Arguments {
    // Run in the context of a factory flow, do not reboot when done.
    bool factory_wipe = false;
    // Less thorough data destruction.
    bool fast_wipe = false;
    // Don't delete the non-active set of kernel/root partitions.
    bool keepimg = false;
    // Preserve some files.
    bool safe_wipe = false;
    // Preserve rollback data.
    bool rollback_wipe = false;
    // Preserve initial reason for triggering clobber, if available.
    // Assume that the reason string is already sanitized by session
    // manager (non-alphanumeric characters replaced with '_').
    std::string reason = "";
    // Run in the context of an RMA flow. Additionally save the RMA
    // state file.
    bool rma_wipe = false;
    // Preserve the flag file used to skip some OOBE screens during the Chromad
    // to cloud migration.
    bool ad_migration_wipe = false;
    // Preserve LVM stateful without wiping entire stateful partition.
    // (Only supported/enforced on LVM stateful devices)
    bool preserve_lvs = false;
    // Force disable LVM stateful, even if the device supports it.
    bool disable_lvm_install = false;
    // Default-key-stateful migration wipe.
    bool default_key_migration_wipe = false;
    // Dry-run does not change the state of the system. It is only used for
    // getting the list of files persisting through powerwash.
    bool dry_run = false;
  };

  struct DeviceWipeInfo {
    // Paths under /dev for the various devices to wipe.
    base::FilePath stateful_partition_device;
    // Devices using logical volumes on the stateful partition will use a
    // logical volume on top of the stateful partition device.
    base::FilePath stateful_filesystem_device;
    base::FilePath inactive_root_device;
    base::FilePath inactive_kernel_device;
    // Used only on default_key_stateful layouts.
    base::FilePath cros_metadata_device;

    // The partition number for the currently booted kernel partition.
    int active_kernel_partition = -1;
  };

  // Extracts ClobberState's arguments from argv.
  static Arguments ParseArgv(int argc,
                             char const* const argv[],
                             bool metadata_partition_needed);

  // Attempts to increment the contents of `path` by 1. If the contents cannot
  // be read, or if the contents are not an integer, writes '1' to the file.
  static bool IncrementFileCounter(const base::FilePath& path);

  // Attempts to write the last powerwash time to `path`.
  // The `time` is that when the device have powerwash completed.
  static bool WriteLastPowerwashTime(const base::FilePath& path,
                                     const base::Time& time);

  // Given a list of files to preserve (relative to `preserved_files_root`),
  // creates a tar file containing those files at `tar_file_path`.
  // The directory structure of the preserved files is preserved.
  static int PreserveFiles(const base::FilePath& preserved_files_root,
                           const std::vector<base::FilePath>& preserved_files,
                           const base::FilePath& tar_file_path);

  // Determine the devices to be wiped and their properties, and populate
  // `wipe_info_out` with the results. Returns true if successful.
  static bool GetDevicesToWipe(const base::FilePath& root_disk,
                               const base::FilePath& root_device,
                               const ClobberWipe::PartitionNumbers& partitions,
                               DeviceWipeInfo* wipe_info_out);

  // Removes well-known keys from the VPD.
  static void RemoveVpdKeys();

  // Runs `run_umount` (returning 0 on success) with bounded retries and a short
  // delay between attempts via `sleep_fn`. Returns true if unmounting succeeds.
  static bool UnmountEncryptedStatefulWithRetry(
      const std::function<int()>& run_umount,
      const std::function<void(base::TimeDelta)>& sleep_fn);

  // Parses a /proc/<pid>/mounts-format file at `mounts_path` via getmntent_r()
  // and returns the last matching mount source for `mount_target`, or an empty
  // FilePath if not mounted or unreadable.
  static base::FilePath GetMountSourceFromMounts(
      const base::FilePath& mounts_path, const base::FilePath& mount_target);

  // Attempts to unmount `target` via `try_umount` (returning 0 on success or a
  // positive POSIX errno on failure), treating EINVAL as already unmounted,
  // retrying EBUSY with `kill_holders` and `sleep_fn`, and failing fast on
  // unexpected errors.
  static bool UnmountPathWithRetry(
      const base::FilePath& target,
      const std::function<int()>& try_umount,
      const std::function<void()>& kill_holders,
      const std::function<void(base::TimeDelta)>& sleep_fn);

  // Waits until `device` can be opened exclusively (`try_open_excl` returns 0,
  // ENOENT, or ENXIO), invoking `kill_holders` on EBUSY retries and sleeping
  // via `sleep_fn`. Fails fast on unexpected non-EBUSY errors.
  static bool WaitForExclusiveDeviceRelease(
      const base::FilePath& device,
      const std::function<int()>& try_open_excl,
      const std::function<void()>& kill_holders,
      const std::function<void(base::TimeDelta)>& sleep_fn);

  // Retries removing/deactivating the LVM stack via `remove_lvm_stack`,
  // invoking `kill_holders` and sleeping via `sleep_fn` on failure.
  static bool RemoveLogicalVolumeStackWithRetry(
      const std::function<bool()>& remove_lvm_stack,
      const std::function<void()>& kill_holders,
      const std::function<void(base::TimeDelta)>& sleep_fn);

  // Scans `pstore_dir` for pmsg-ramoops-* files containing a "rollback_data "
  // line and appends matching lines to `pmsg_path` so rollback data survives a
  // retry reboot after a fail-closed abort. Returns true if rollback data was
  // found and appended.
  static bool PreservePstoreRollbackDataIfPresent(
      const base::FilePath& pstore_dir, const base::FilePath& pmsg_path);

  // ClobberState object relies on sub-objects to run:
  // cros_system : to access/mock crossystem
  // ui : to present data on screen
  // clobber_wipe: low level partition wiping
  // clobber_lvm : to deal with Logical Volumes.
  ClobberState(const Arguments& args,
               std::unique_ptr<crossystem::Crossystem> cros_system,
               std::unique_ptr<ClobberUi> ui,
               std::unique_ptr<ClobberWipe> clobber_wipe,
               std::unique_ptr<ClobberLvm> clobber_lvm);

  // Run the clobber state routine.
  int Run();

  bool IsInDeveloperMode();

  bool MarkDeveloperMode();

  // Attempt to switch rotational drives and drives that support
  // secure_erase_file to a fast wipe by taking some (secure) shortcuts.
  void AttemptSwitchToFastWipe(bool is_rotational);

  // If the stateful filesystem is available and the disk is rotational, do some
  // best-effort content shredding. Since on a rotational disk the filesystem is
  // not mounted with "data=journal", writes really do overwrite the block
  // contents (unlike on an SSD).
  void ShredRotationalStatefulFiles();

  // Wipe key information from the stateful partition for supported devices.
  bool WipeKeyMaterial();

  // Forces a delay, writing progress to the TTY.  This is used to prevent
  // developer mode transitions from happening too quickly.
  void ForceDelay();

  // Returns vector of files to be preserved. All FilePaths are relative to
  // stateful_.
  std::vector<base::FilePath> GetPreservedFilesList();

  // Copies encrypted stateful files to the unencrypted preserve directory.
  void PreserveEncryptedFiles();

  void SetArgsForTest(const Arguments& args);
  Arguments GetArgsForTest();
  void SetStatefulForTest(const base::FilePath& stateful_path);
  void SetRootPathForTest(const base::FilePath& root_path);

 private:
  bool ClearBiometricSensorEntropy();

  // Makes a new filesystem on `filesystem_device`.
  int CreateFileSystem(const std::string& filesystem_device);

  void Reboot();

  // Helper to wrap calls removing logical volumes and device level wipes.
  bool ResetStatefulPartition(bool* retry_encrypted_unmount);

  // Helper to reset metadata partition.
  void ResetMetadataPartition();

  Arguments args_;
  std::unique_ptr<crossystem::Crossystem> cros_system_;
  std::unique_ptr<ClobberUi> ui_;
  base::FilePath stateful_;
  base::FilePath root_path_;
  ClobberWipe::PartitionNumbers partitions_;
  base::FilePath root_disk_;
  DeviceWipeInfo wipe_info_;
  base::TimeTicks wipe_start_time_;

  std::unique_ptr<ClobberLvm> clobber_lvm_;
  std::unique_ptr<ClobberWipe> clobber_wipe_;
};

#endif  // INIT_CLOBBER_CLOBBER_STATE_H_
