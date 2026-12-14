// Copyright 2017 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef VM_TOOLS_CONCIERGE_SERVICE_H_
#define VM_TOOLS_CONCIERGE_SERVICE_H_

#include <stdint.h>

#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <base/files/file_descriptor_watcher_posix.h>
#include <base/files/file_path.h>
#include <base/files/file_path_watcher.h>
#include <base/files/scoped_file.h>
#include <base/functional/callback.h>
#include <base/functional/callback_forward.h>
#include <base/memory/ref_counted.h>
#include <base/memory/weak_ptr.h>
#include <base/sequence_checker.h>
#include <base/synchronization/lock.h>
#include <base/thread_annotations.h>
#include <base/threading/thread.h>
#include <base/timer/timer.h>
#include <base/types/expected.h>
#include <brillo/dbus/dbus_method_response.h>
#include <brillo/dbus/dbus_object.h>
#include <chromeos/dbus/resource_manager/dbus-constants.h>
#include <dbus/bus.h>
#include <dbus/exported_object.h>
#include <dbus/message.h>
#include <featured/feature_library.h>
#include <grpcpp/grpcpp.h>
#include <gtest/gtest_prod.h>
#include <metrics/metrics_library.h>
#include <spaced/disk_usage_proxy.h>
#include <vm_cicerone/cicerone_service.pb.h>
#include <vm_concierge/concierge_service.pb.h>
#include <vm_protos/proto_bindings/common.pb.h>  // for EmptyMessage

#include "vm_tools/cicerone/dbus-proxies.h"
#include "vm_tools/common/vm_id.h"
#include "vm_tools/concierge/dbus_adaptors/org.chromium.VmConcierge.h"
#include "vm_tools/concierge/disk_image.h"
#include "vm_tools/concierge/mm/mm_service.h"
#include "vm_tools/concierge/power_manager_client.h"
#include "vm_tools/concierge/shill_client.h"
#include "vm_tools/concierge/startup_listener_impl.h"
#include "vm_tools/concierge/termina_vm.h"
#include "vm_tools/concierge/untrusted_vm_utils.h"
#include "vm_tools/concierge/vhost_user_starter_client.h"
#include "vm_tools/concierge/vm_base_impl.h"
#include "vm_tools/concierge/vm_builder.h"
#include "vm_tools/concierge/vm_util.h"
#include "vm_tools/concierge/vmm_swap_tbw_policy.h"
#include "vm_tools/concierge/vsock_cid_pool.h"

namespace vm_tools::concierge {

class DbusAdaptor;
class DlcHelper;

namespace internal {
base::expected<VMImageSpec, std::string> CreateImageSpecFromFds(
    const google::protobuf::RepeatedField<int>& fd_types,
    const std::vector<base::ScopedFD>& file_handles);
}  // namespace internal

// VM Launcher Service responsible for responding to DBus method calls for
// starting, stopping, and otherwise managing VMs.
class Service final : public org::chromium::VmConciergeInterface,
                      public spaced::SpacedObserverInterface {
 public:
  using MmServiceFactory = base::OnceCallback<std::unique_ptr<mm::MmService>(
      const raw_ref<MetricsLibraryInterface>)>;

  // Creates and hosts a service asynchronously on the current sequence, using
  // |signal_fd| to monitor for exits of pending VMs. Invokes |on_hosted| when
  // the service is up (with a service object) or when it fails to start (with
  // nullptr).
  //
  // TODO(b/304896852): remove signal_fd.
  static void CreateAndHost(
      int signal_fd,
      base::OnceCallback<void(std::unique_ptr<Service>)> on_hosted);

  // As above, but used in tests to provide a mock bus. Ensure your |bus|
  // IsConnected() before calling.
  static void CreateAndHost(
      scoped_refptr<dbus::Bus> bus,
      int signal_fd,
      MmServiceFactory mm_service_factory,
      base::OnceCallback<void(std::unique_ptr<Service>)> on_hosted);

  // Services should not be moved or copied.
  Service(const Service&) = delete;
  Service& operator=(const Service&) = delete;

  ~Service() override;

  // Called when the daemon notices that one of the child (VM) processes exited.
  void ChildExited();

  // Stops the service from being hosted asynchronously. Invokes
  // |on_stopped| when the service is finished cleaning up.
  void Stop(base::OnceClosure on_stopped);

 private:
  Service(int signal_fd, scoped_refptr<dbus::Bus> bus);

  // Describes GPU shader cache paths.
  struct VMGpuCacheSpec {
    base::FilePath device;
    base::FilePath render_server;
  };

  // TODO(b/296025701): Move code out of this method and into async helpers.
  bool Init(MmServiceFactory mm_service_factory);

  // Initialize VmMemoryManagementService.
  // Returns true on success, false if a VMMMS prerequisite was not met (i.e.
  // unsupported host kernel version), or if an error occurred.
  bool InitVmMemoryManagementService(MmServiceFactory mm_service_factory);

  // Helper function that is used by StartVm, StartPluginVm and StartArcVm
  //
  // Returns false if any preconditions are not met for Start*Vm.
  template <class StartXXRequest>
  bool CheckStartVmPreconditions(const StartXXRequest& request,
                                 StartVmResponse* response);
  // Checks if existing disk with same name is there before creating. true if
  // name is available, false if one already exists.
  template <class StartXXRequest>
  bool CheckExistingDisk(const StartXXRequest& request,
                         StartVmResponse* response);
  // Checks if existing VM with same name is there before creating. true if name
  // is available, false if one already exists.
  template <class StartXXRequest>
  bool CheckExistingVm(const StartXXRequest& request,
                       StartVmResponse* response);

  // Handles a request to start a VM. ARCVM and PITA has separate methods, this
  // handles crostini, bruschetta and borealis.
  StartVmResponse StartVmInternal(StartVmRequest request,
                                  VMImageSpec image_spec);
  void StartVm(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<StartVmResponse>>
          response_cb,
      const StartVmRequest& request,
      const std::vector<base::ScopedFD>& FileHandles) override;

  // Handles a request to start a plugin-based VM.
  void StartPluginVm(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<StartVmResponse>>
          response_cb,
      const StartPluginVmRequest& request) override;

  // Handles a request to start ARCVM.
  StartVmResponse StartArcVmInternal(StartArcVmRequest request,
                                     StartVmResponse& response);
  void StartArcVm(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<StartVmResponse>>
          response_cb,
      const StartArcVmRequest& request) override;

  // Handles a request to stop a VM.
  void StopVm(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                  SuccessFailureResponse>> response_cb,
              const StopVmRequest& request) override;

  // Handles a request to stop a VM, but ignores the owner_id in the request and
  // stops the given VM for all owners.
  // TODO(b/305120263): Remove owner_id from StopVmRequest and merge this method
  // into StopVm.
  void StopVmWithoutOwnerId(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          SuccessFailureResponse>> response_cb,
      const StopVmRequest& request) override;

  // Handles a request to stop a VM.
  bool StopVmInternal(const VmId& vm_id, VmStopReason reason);
  // Wrapper to post |StopVmInternal| as a task. Only difference is that we
  // ignore the return value here.
  void StopVmInternalAsTask(VmId vm_id, VmStopReason reason);

  // Handles a request to suspend a VM.
  void SuspendVm(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                     SuccessFailureResponse>> response_cb,
                 const SuspendVmRequest& request) override;

  // Handles a request to resume a VM.
  void ResumeVm(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                    SuccessFailureResponse>> response_cb,
                const ResumeVmRequest& request) override;

  // Handles a request to stop all running VMs.
  void StopAllVmsImpl(VmStopReason reason);
  void StopAllVms(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<>>
                      response_cb) override;

  // Handles a request to get VM info.
  void GetVmInfo(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<GetVmInfoResponse>>
          response_cb,
      const GetVmInfoRequest& request) override;

  // Handles a request to get balloon info.
  void GetBalloonInfo(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                          GetBalloonInfoResponse>> response_cb,
                      const GetBalloonInfoRequest& request) override;

  // Handles a request to get VM info specific to enterprise reporting.
  void GetVmEnterpriseReportingInfo(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          GetVmEnterpriseReportingInfoResponse>> response_cb,
      const GetVmEnterpriseReportingInfoRequest& request) override;

  // Handles a request to complete the boot of an ARC VM.
  void ArcVmCompleteBoot(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                             ArcVmCompleteBootResponse>> response_cb,
                         const ArcVmCompleteBootRequest& request) override;

  // Handles a request to update balloon timer.
  void SetBalloonTimer(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                           SuccessFailureResponse>> response_cb,
                       const SetBalloonTimerRequest& request) override;

  // Handles a request to update all VMs' times to the current host time.
  void SyncVmTimes(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          vm_tools::concierge::SyncVmTimesResponse>> response_cb) override;

  // Handles a request to create a disk image.
  void CreateDiskImage(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                           CreateDiskImageResponse>> response_cb,
                       const CreateDiskImageRequest& request,
                       const std::vector<base::ScopedFD>& FileHandles) override;
  CreateDiskImageResponse CreateDiskImageInternal(
      CreateDiskImageRequest request, base::ScopedFD in_fd);

  // Handles a request to destroy a disk image.
  void DestroyDiskImage(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                            DestroyDiskImageResponse>> response_cb,
                        const DestroyDiskImageRequest& request) override;

  // Handles a request to resize a disk image.
  void ResizeDiskImage(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                           ResizeDiskImageResponse>> response_cb,
                       const ResizeDiskImageRequest& request) override;

  // Handles a request to get disk resize status.
  std::unique_ptr<dbus::Response> GetDiskResizeStatus(
      dbus::MethodCall* method_call);

  // Handles a request to export a disk image.
  void ExportDiskImage(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                           ExportDiskImageResponse>> response_cb,
                       const ExportDiskImageRequest& request,
                       const std::vector<base::ScopedFD>& fds) override;
  ExportDiskImageResponse ExportDiskImageInternal(
      ExportDiskImageRequest request,
      base::ScopedFD storage_fd,
      base::ScopedFD digest_fd);

  // Handles a request to import a disk image.
  void ImportDiskImage(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                           ImportDiskImageResponse>> response_cb,
                       const ImportDiskImageRequest& request,
                       const base::ScopedFD& in_fd) override;

  // Handles a request to check status of a disk image operation.
  void DiskImageStatus(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                           DiskImageStatusResponse>> response_cb,
                       const DiskImageStatusRequest& request) override;

  // Handles a request to cancel a disk image operation.
  void CancelDiskImageOperation(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          SuccessFailureResponse>> response_cb,
      const CancelDiskImageRequest& request) override;

  // Run import/export disk image operation with given UUID.
  void RunDiskImageOperation(std::string uuid);

  // Handles a request to list existing disk images.
  void ListVmDisks(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                       ListVmDisksResponse>> response_cb,
                   const ListVmDisksRequest& request) override;

  void AttachUsbDevice(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                           AttachUsbDeviceResponse>> response_cb,
                       const AttachUsbDeviceRequest& request,
                       const base::ScopedFD& fd) override;
  void AttachKey(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<AttachKeyResponse>>
          response_cb,
      const AttachKeyRequest& request,
      const base::ScopedFD& hidraw) override;
  void DetachUsbDevice(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                           SuccessFailureResponse>> response_cb,
                       const DetachUsbDeviceRequest& request) override;
  void ListUsbDevices(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                          ListUsbDeviceResponse>> response_cb,
                      const ListUsbDeviceRequest& request) override;

  // Attaches a net tap device
  void AttachNetDevice(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                           AttachNetDeviceResponse>> response_cb,
                       const AttachNetDeviceRequest& request) override;

  // Detach a net tap device
  void DetachNetDevice(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                           SuccessFailureResponse>> response_cb,
                       const DetachNetDeviceRequest& request) override;

  void GetDnsSettings(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<DnsSettings>>
          response_cb) override;

  void SetVmCpuRestriction(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          SetVmCpuRestrictionResponse>> response_cb,
      const SetVmCpuRestrictionRequest& request) override;

  // Handles a request to set a VM's type.
  void SetCrostiniVmType(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                             SetCrostiniVmTypeResponse>> response_cb,
                         const SetCrostiniVmTypeRequest& request) override;

  // Handles a request to adjust parameters of a given VM.
  void AdjustVm(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                    SuccessFailureResponse>> response_cb,
                const AdjustVmRequest& request) override;

  // Handles a request to list all the VMs.
  void ListVms(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<ListVmsResponse>>
          response_cb,
      const ListVmsRequest& request) override;

  // Handles a request to get VM's GPU cache path.
  void GetVmGpuCachePath(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                             GetVmGpuCachePathResponse>> response_cb,
                         const GetVmGpuCachePathRequest& request) override;

  // Handles a request to add group permission to directories created by mesa
  // for a specified VM.
  void AddGroupPermissionMesa(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<>> response_cb,
      const AddGroupPermissionMesaRequest& request) override;

  // Handles a request to get if allowed to launch VM.
  void GetVmLaunchAllowed(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          GetVmLaunchAllowedResponse>> response_cb,
      const GetVmLaunchAllowedRequest& request) override;

  // Handles a request to get VM logs.
  void GetVmLogs(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<GetVmLogsResponse>>
          response_cb,
      const GetVmLogsRequest& request) override;

  // Handles a request to change VM swap state.
  void SwapVm(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                  SuccessFailureResponse>> response_sender,
              const SwapVmRequest& request) override;

  void NotifyVmSwapping(const VmId& vm_id, SwappingState swapping_state);

  // Handles a request to install the Pflash image associated with a VM.
  void InstallPflash(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                         SuccessFailureResponse>> response_cb,
                     const InstallPflashRequest& request,
                     const base::ScopedFD& pflash_src_fd) override;

  // Asynchronously handles a request to reclaim memory of a given VM.
  void ReclaimVmMemory(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          vm_tools::concierge::ReclaimVmMemoryResponse>> response_cb,
      const vm_tools::concierge::ReclaimVmMemoryRequest& request) override;

  // Inflate balloon in a vm until perceptible processes in the guest are tried
  // to kill.
  void AggressiveBalloon(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                             SuccessFailureResponse>> response_cb,
                         const AggressiveBalloonRequest& request) override;

  // Run when the aggressive balloon operation finishes.
  void OnAggressiveBalloonFinished(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          SuccessFailureResponse>> response_sender,
      int cid,
      bool success,
      const char* err_msg);

  using GetVmmmsKillsConnectionResponseSender =
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          GetVmMemoryManagementKillsConnectionResponse,
          std::vector<base::ScopedFD>>>;

  void SetUpVmUser(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                       SetUpVmUserResponse>> response_cb,
                   const SetUpVmUserRequest& request) override;

  // Returns an opened FD to the VM memory management kills server.
  void GetVmMemoryManagementKillsConnection(
      GetVmmmsKillsConnectionResponseSender response_sender,
      const vm_tools::concierge::GetVmMemoryManagementKillsConnectionRequest&
          in_request) override;

  // Handles a request to modify VM fake power configuration
  void ModifyFakePowerConfig(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          SuccessFailureResponse>> response_cb,
      const ModifyFakePowerConfigRequest& request) override;

  void MuteVmAudio(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
          SuccessFailureResponse>> response_cb,
      const vm_tools::concierge::MuteVmAudioRequest& request) override;

  // handles request to return the URL specified in baguette_version.h
  void GetBaguetteImageUrl(
      std::unique_ptr<
          brillo::dbus_utils::DBusMethodResponse<GetBaguetteImageUrlResponse>>
          response_cb) override;

  // Handles a request to mount a backup disk image read-only inside a running
  // VM.
  void MountBackup(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                       MountBackupResponse>> response_cb,
                   const MountBackupRequest& request,
                   const base::ScopedFD& fd) override;
  MountBackupResponse MountBackupInternal(const MountBackupRequest& request,
                                          const base::ScopedFD& fd);

  // Handles a request to unmount the currently mounted backup from a running
  // VM.
  void UnmountBackup(std::unique_ptr<brillo::dbus_utils::DBusMethodResponse<
                         SuccessFailureResponse>> response_cb,
                     const UnmountBackupRequest& request) override;
  SuccessFailureResponse UnmountBackupInternal(
      const UnmountBackupRequest& request);

  // Creates DnsSettings from current configuration.
  DnsSettings ComposeDnsResponse();

  // Handles DNS changes from shill.
  void OnResolvConfigChanged(std::vector<std::string> nameservers,
                             std::vector<std::string> search_domains);

  // Handles Default service changes from shill.
  void OnDefaultNetworkServiceChanged();

  // Helper for starting termina VMs, e.g. starting lxd.
  base::expected<
      std::pair<vm_tools::StartTerminaResponse::MountResult /*result*/,
                std::optional<int64_t> /*free_bytes*/>,
      std::string>
  StartTermina(TerminaVm& vm,
               const google::protobuf::RepeatedField<int>& features);

  // Helpers for notifying cicerone and sending signals of VM started/stopped
  // events, and generating container tokens.
  void NotifyCiceroneOfVmStarted(const VmId& vm_id,
                                 uint32_t vsock_cid,
                                 pid_t pid,
                                 std::string vm_token,
                                 vm_tools::apps::VmType vm_type);
  // Handles additional steps for VM startup after control socket is ready
  // asynchronously.
  void HandleControlSocketReady(const VmId& vm_id);
  void OnControlSocketChange(const VmId& vm_id,
                             const base::FilePath&,
                             bool error);
  void OnControlSocketReady(const VmId& vm_id);
  void SendVmStartedSignal(const VmId& vm_id, const VmBaseImpl::Info& vm_info);
  void SendVmStartingUpSignal(const VmId& vm_id,
                              apps::VmType vm_type,
                              uint64_t cid);
  void SendVmGuestUserlandReadySignal(
      const VmId& vm_id, const vm_tools::concierge::GuestUserlandReady ready);
  void NotifyVmStopping(const VmId& vm_id, const VmBaseImpl::Info& vm_info);
  void NotifyVmStopped(const VmId& vm_id,
                       const VmBaseImpl::Info& vm_info,
                       VmStopReason reason);

  std::string GetContainerToken(const VmId& vm_id,
                                const std::string& container_name);

  void OnTremplinStartedSignal(
      const vm_tools::cicerone::TremplinStartedSignal& tremplin_started_signal);
  void OnVmToolsStateChangedSignal(dbus::Signal* signal);

  void OnSignalConnected(const std::string& interface_name,
                         const std::string& signal_name,
                         bool is_connected);
  void OnSignalReadable();

  // Called by |power_manager_client_| when the device is about to suspend or
  // resumed from suspend.
  void HandleSuspendImminent();
  void HandleSuspendDone();

  // Send D-Bus message to check if a Feature is enabled.
  // If there was an error with the dbus message (ex. Feature not present),
  // |error_out| is set with the message.
  std::optional<bool> IsFeatureEnabled(const std::string& feature_name,
                                       std::string* error_out);

  using DiskImageStatusEnum = vm_tools::concierge::DiskImageStatus;

  // Initiate a disk resize request for the VM identified by |owner_id| and
  // |vm_name|.
  void ResizeDisk(const VmId& vm_id,
                  StorageLocation location,
                  uint64_t new_size,
                  DiskImageStatusEnum* status,
                  std::string* failure_reason);
  // Query the status of the most recent ResizeDisk request.
  // If this returns DISK_STATUS_FAILED, |failure_reason| will be filled with an
  // error message.
  void ProcessResize(const VmId& vm_id,
                     StorageLocation location,
                     uint64_t target_size,
                     DiskImageStatusEnum* status,
                     std::string* failure_reason);

  // Finalize the resize process after a success resize has completed.
  void FinishResize(const VmId& vm_id,
                    StorageLocation location,
                    DiskImageStatusEnum* status,
                    std::string* failure_reason);

  // Executes rename operation of a Plugin VM.
  bool RenamePluginVm(const VmId& old_id,
                      const VmId& new_id,
                      std::string* failure_reason);

  // Callback for when the localtime file is changed
  void OnLocaltimeFileChanged(const base::FilePath& path, bool error);

  // Get the host system time zone
  std::string GetHostTimeZone();

  using VmMap = std::map<VmId, std::unique_ptr<VmBaseImpl>>;

  // Returns an iterator to vm with key |vm_id|.
  VmMap::iterator FindVm(const VmId& vm_id);

  std::optional<int64_t> GetAvailableMemory();
  std::optional<uint64_t> GetCriticalMemoryMargin();
  void RunBalloonPolicy();
  void FinishBalloonPolicy(
      uint64_t critical_margin,
      std::vector<std::pair<uint32_t, BalloonStats>> stats);

  bool ListVmDisksInLocation(const std::string& cryptohome_id,
                             StorageLocation location,
                             const std::string& lookup_name,
                             ListVmDisksResponse* response);

  // Determine the path for a VM image based on |dlc_id| (or the component, if
  // the id is empty). Returns the empty path and sets failure_reason in the
  // event of a failure.
  std::optional<base::FilePath> GetVmImagePath(const std::string& dlc_id,
                                               std::string& failure_reason);

  // Get GPU cache path for the VM.
  base::FilePath GetVmGpuCachePathInternal(const VmId& vm_id);

  // Prepares the GPU shader disk cache directories and if necessary erases
  // old caches for all VMs. Returns the prepared paths.
  VMGpuCacheSpec PrepareVmGpuCachePaths(const VmId& vm_id,
                                        bool enable_render_server);

  // Checks the current Feature settings and returns the CPU quota value (e.g.
  // 50 meaning 50%) to be set as the cpu.cfs_quota_us cgroup. When the Feature
  // is not enabled, returns kCpuPercentUnlimited.
  int GetCpuQuota();

  // Handles StatefulDiskSpaceUpdate from spaced.
  void OnStatefulDiskSpaceUpdate(
      const spaced::StatefulDiskSpaceUpdate& update) override;

  // Returns true iff the balloon timer should be running.
  bool BalloonTimerShouldRun();

  // Helpers to handle (reject) requests which come in during shutdown.
  void RejectRequestDuringShutdown(
      std::unique_ptr<brillo::dbus_utils::DBusMethodResponseBase> response);

  // Initialize socket fds and parameters used by vhost user fs frontend and
  // backend device. And starts a vhost_user_fs backend device by sending the
  // StartVhostUserFsRequest to vhost_user_starter daemon.
  // Return a corresponding frontend parameter.
  std::optional<VhostUserFrontParam> InvokeVhostUserFsBackend(
      SharedDirParam param, std::string_view syslog_tag);

  // Destructor will need to run last after all metrics logging to allow
  // flushing of all metrics in AsynchronousMetricsWriter destructor.
  std::unique_ptr<MetricsLibraryInterface> metrics_
      GUARDED_BY_CONTEXT(sequence_checker_);

  // Resource allocators for VMs.
  VsockCidPool vsock_cid_pool_;

  // Current DNS resolution config.
  std::vector<std::string> nameservers_ GUARDED_BY_CONTEXT(sequence_checker_);
  std::vector<std::string> search_domains_
      GUARDED_BY_CONTEXT(sequence_checker_);

  // File descriptor for the SIGCHLD events.
  //
  // TODO(b/304896852): remove this, notify the service of child exits with a
  // top-down API rather than expecting the startup checker to monitor the
  // signal fd.
  int signal_fd_ GUARDED_BY_CONTEXT(sequence_checker_);

  // Connection to the system bus.
  scoped_refptr<dbus::Bus> bus_;
  dbus::ObjectProxy* seneschal_service_proxy_;         // Owned by |bus_|.
  dbus::ObjectProxy* vm_permission_service_proxy_;     // Owned by |bus_|.
  dbus::ObjectProxy* vmplugin_service_proxy_;          // Owned by |bus_|.
  dbus::ObjectProxy* resource_manager_service_proxy_;  // Owned by |bus_|.
  dbus::ObjectProxy* chrome_features_service_proxy_;   // Owned by |bus_|.
  dbus::ObjectProxy* vm_management_service_proxy_;     // Owned by |bus_|.

  std::unique_ptr<org::chromium::VmCiceroneProxy> cicerone_service_proxy_;

  // Handle to concierge's D-Bus API.
  std::unique_ptr<DbusAdaptor> concierge_adaptor_;

  // The port number to assign to the next shared directory server.
  uint32_t next_seneschal_server_port_;

  // Active VMs keyed by VmId which is (owner_id, vm_name).
  VmMap vms_ GUARDED_BY_CONTEXT(sequence_checker_);

  // The shill D-Bus client.
  std::unique_ptr<ShillClient> shill_client_
      GUARDED_BY_CONTEXT(sequence_checker_);

  // The power manager D-Bus client.
  std::unique_ptr<PowerManagerClient> power_manager_client_
      GUARDED_BY_CONTEXT(sequence_checker_);

  // The vhost_user_starter D-Bus client.
  std::unique_ptr<VhostUserStarterClient> vhost_user_starter_client_
      GUARDED_BY_CONTEXT(sequence_checker_);

  // The dlcservice helper D-Bus client.
  std::unique_ptr<DlcHelper> dlcservice_client_
      GUARDED_BY_CONTEXT(sequence_checker_);

  // The StartupListener service.
  StartupListenerImpl startup_listener_;

  // The server where the StartupListener service lives.
  std::shared_ptr<grpc::Server> grpc_server_vm_;

  // Ensure calls are made on the right thread.
  SEQUENCE_CHECKER(sequence_checker_);

  // Signal must be connected before we can call SetTremplinStarted in a VM.
  bool is_tremplin_started_signal_connected_ = false;

  // It is problematic for concierge to be acting on RPCs when it's meant to be
  // shutting down, this flag prevents that.
  bool is_shutting_down_ GUARDED_BY_CONTEXT(sequence_checker_) = false;

  // List of currently executing operations to import/export disk images.
  struct DiskOpInfo {
    std::unique_ptr<DiskImageOperation> op;
    bool canceled = false;
    std::optional<base::TimeTicks> last_report_time;

    explicit DiskOpInfo(std::unique_ptr<DiskImageOperation> disk_op)
        : op(std::move(disk_op)),

          last_report_time(std::nullopt) {}
  };
  std::list<DiskOpInfo> disk_image_ops_;

  // Used to check for, and possibly enable, the conditions required for
  // untrusted VMs.
  UntrustedVMUtils untrusted_vm_utils_;

  // The timer which invokes the balloon resizing logic.
  base::RepeatingTimer balloon_resizing_timer_;

  // The VM Memory Management service
  std::unique_ptr<mm::MmService> vm_memory_management_service_
      GUARDED_BY_CONTEXT(sequence_checker_);

  // Proxy for interacting with spaced.
  std::unique_ptr<spaced::DiskUsageProxy> disk_usage_proxy_;

  // Watcher to monitor changes to the system timezone file.
  base::FilePathWatcher localtime_watcher_;

  // Watchers to monitor for the vm socket becoming available.
  std::map<VmId, base::FilePathWatcher> vm_socket_ready_watchers_
      GUARDED_BY_CONTEXT(sequence_checker_);

  // The vmm swap TBW (total bytes written) policy managing TBW from each VM on
  // vmm-swap. This is instantiated by Service and shared with each VM.
  std::unique_ptr<VmmSwapTbwPolicy> vmm_swap_tbw_policy_
      GUARDED_BY_CONTEXT(sequence_checker_);

  void VmInstallStateSignal(VmInstallState state);

  FRIEND_TEST(ServiceTest, CreateDiskImageRejectsCustomMkfsOpts);
  FRIEND_TEST(ServiceTest, CreateDiskImageRejectsCustomTune2fsOpts);
  FRIEND_TEST(ServiceTest, CiceroneNotifications);
  FRIEND_TEST(ServiceTest, MountAndUnmountBackupPreconditions);

  // This should be the last member of the class.
  base::WeakPtrFactory<Service> weak_ptr_factory_;
};

}  // namespace vm_tools::concierge

#endif  // VM_TOOLS_CONCIERGE_SERVICE_H_
