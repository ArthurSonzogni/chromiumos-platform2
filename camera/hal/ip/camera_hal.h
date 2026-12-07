/* Copyright 2019 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifndef CAMERA_HAL_IP_CAMERA_HAL_H_
#define CAMERA_HAL_IP_CAMERA_HAL_H_

#include <stdint.h>
#include <sys/types.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include <base/memory/weak_ptr.h>
#include <base/synchronization/atomic_flag.h>
#include <base/synchronization/lock.h>
#include <base/synchronization/waitable_event.h>
#include <base/task/single_thread_task_runner.h>
#include <base/time/time.h>
#include <base/timer/timer.h>
#include <brillo/dbus/dbus_connection.h>
#include <brillo/errors/error.h>
#include <mojo/public/cpp/bindings/pending_remote.h>
#include <mojo/public/cpp/bindings/receiver.h>
#include <mojo/public/cpp/bindings/remote.h>
#include <mojo/public/cpp/platform/platform_channel.h>

#include "camera/camera_metadata.h"
#include "camera/mojo/ip/ip_camera.mojom.h"
#include "cros-camera/camera_mojo_channel_manager_token.h"
#include "cros-camera/future.h"
#include "dbus_proxies/dbus-proxies.h"
#include "hal/ip/camera_device.h"

namespace cros {

class CameraHal : public mojom::IpCameraConnectionListener {
 public:
  CameraHal();
  CameraHal(const CameraHal&) = delete;
  CameraHal& operator=(const CameraHal&) = delete;

  ~CameraHal();

  static CameraHal& GetInstance();

  CameraMojoChannelManagerToken* GetMojoManagerToken();

  // Implementations of camera_module_t
  int OpenDevice(int id, const hw_module_t* module, hw_device_t** hw_device);
  int GetNumberOfCameras() const;
  int GetCameraInfo(int id, camera_info* info);
  int SetCallbacks(const camera_module_callbacks_t* callbacks);
  int Init();

  int CloseDevice(int id);

  // Implementations for cros_camera_hal_t.
  void SetUp(CameraMojoChannelManagerToken* token);
  void TearDown();

 private:
  friend class CameraHalTest;

  // IpCameraConnectionListener interface
  void OnDeviceConnected(
      const std::string& ip,
      const std::string& name,
      mojo::PendingRemote<mojom::IpCameraDevice> device_remote,
      std::vector<mojom::IpCameraStreamPtr> streams) override;
  void OnDeviceDisconnected(const std::string& ip) override;

  void InitOnIpcThread(scoped_refptr<Future<int>> return_val);
  void InitWithProxyOnIpcThread(
      std::unique_ptr<
          org::chromium::IpPeripheralService::CameraDetectorProxyInterface>
          proxy);
  void OnServiceAvailable(bool is_available);
  void OnNameOwnerChanged(const std::string& old_owner,
                          const std::string& new_owner);
  void BootstrapMojoOnIpcThread();
  void OnBootstrapMojoSuccess(uint64_t generation,
                              mojo::PlatformChannel channel);
  void OnBootstrapMojoError(uint64_t generation, brillo::Error* error);
  void ScheduleBootstrapRetryOnIpcThread();
  void DisconnectOnIpcThread();
  void Shutdown();
  void DestroyOnIpcThread(scoped_refptr<Future<void>> return_val);
  void OnConnectionError();

  static constexpr base::TimeDelta kInitialBootstrapRetryDelay =
      base::Seconds(1);
  static constexpr base::TimeDelta kMaxBootstrapRetryDelay = base::Seconds(30);

  base::AtomicFlag initialized_;
  base::AtomicFlag torn_down_;
  std::unique_ptr<brillo::DBusConnection> dbus_connection_;
  std::unique_ptr<
      org::chromium::IpPeripheralService::CameraDetectorProxyInterface>
      proxy_;
  bool service_available_ = false;
  bool bootstrap_in_progress_ = false;
  uint64_t bootstrap_generation_ = 0;
  base::OneShotTimer bootstrap_retry_timer_;
  base::TimeDelta bootstrap_retry_delay_ = kInitialBootstrapRetryDelay;
  mojo::Remote<mojom::IpCameraDetector> detector_;
  mojo::Receiver<IpCameraConnectionListener> receiver_;

  // The maps, as well as |next_camera_id_| are protected by this lock
  base::Lock camera_map_lock_;
  // Maps from IP to HAL camera id
  std::map<const std::string, int> ip_to_id_;
  std::map<int, std::shared_ptr<CameraDevice>> cameras_;
  std::map<int, std::shared_ptr<CameraDevice>> open_cameras_;
  int next_camera_id_;

  // Any calls to OnDeviceConnected/OnDeviceDisconnected will block until
  // SetCallbacks has been called
  base::WaitableEvent callbacks_set_;
  const camera_module_callbacks_t* callbacks_;

  // Mojo manager token which is used for Mojo communication.
  CameraMojoChannelManagerToken* mojo_manager_token_;
  scoped_refptr<base::SingleThreadTaskRunner> ipc_task_runner_;

  // WeakPtrFactory bound to ipc_task_runner_.
  base::WeakPtrFactory<CameraHal> weak_ptr_factory_{this};
};

}  // namespace cros

extern camera_module_t HAL_MODULE_INFO_SYM;

#endif  // CAMERA_HAL_IP_CAMERA_HAL_H_
