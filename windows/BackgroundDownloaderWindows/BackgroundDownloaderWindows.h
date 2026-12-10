#pragma once

#include "pch.h"
#include "resource.h"

#include "NativeModules.h"

#include <memory>
#include <string>

namespace winrt::BackgroundDownloaderWindows
{

// Native side of @kesha-antonov/react-native-background-downloader on Windows.
//
// The package's JavaScript is used unchanged: outside iOS it looks the module up as
// NativeModules.RNBackgroundDownloader and listens on RCTDeviceEventEmitter, so this module
// registers under that name and emits the four events its JS subscribes to. There is no codegen
// spec, because the contract is the package's own `Spec` (src/NativeRNBackgroundDownloader.ts),
// not one of ours; the README records it.
//
// Transfers run on BITS, the Background Intelligent Transfer Service, which keeps transferring
// while the app is closed and hands the job back on the next launch. Not
// Windows.Networking.BackgroundTransfer: that one is for app containers and fails here with "This
// operation is only valid in the context of an app container", because Layla is a packaged
// full-trust desktop app. BITS is the mirror image -- unavailable to app containers, available to
// desktop apps -- and it is what Windows Update itself uses.
//
// BITS stores nothing of ours, so each job's description carries the JS task id, the destination as
// JavaScript spelled it and the metadata; that is how a job is recognised again after a restart.
REACT_MODULE(BackgroundDownloaderWindows, L"RNBackgroundDownloader")
struct BackgroundDownloaderWindows
{
  REACT_INIT(Initialize)
  void Initialize(React::ReactContext const &reactContext) noexcept;

  // No constants, deliberately. RNW's native module object is a JSI host object: it does not
  // surface constants as properties, and the package's fallback (`Object.assign(module,
  // module.getConstants())`) throws "Cannot assign to property on HostObject with default setter".
  // Declaring a constant provider also makes RNW expose a getConstants method, which is what sends
  // the package down that path -- and declaring a getConstants method as well crashes the app
  // inside AddSyncMethod, because the provider already claimed the name. Without either, the
  // package skips the whole block; see the README for what that costs.

  // Fire-and-forget, like the Android and iOS modules: failures are reported as a downloadFailed
  // event, never as a rejected call.
  REACT_METHOD(download)
  void download(React::JSValueObject options) noexcept;

  REACT_METHOD(pauseTask)
  void pauseTask(std::string id, React::ReactPromise<void> &&result) noexcept;

  REACT_METHOD(resumeTask)
  void resumeTask(std::string id, React::ReactPromise<void> &&result) noexcept;

  REACT_METHOD(stopTask)
  void stopTask(std::string id, React::ReactPromise<void> &&result) noexcept;

  REACT_METHOD(updateTaskHeaders)
  void updateTaskHeaders(std::string id, React::JSValueObject headers, React::ReactPromise<bool> &&result) noexcept;

  REACT_METHOD(completeHandler)
  void completeHandler(std::string jobId, React::ReactPromise<void> &&result) noexcept;

  REACT_METHOD(getExistingDownloadTasks)
  void getExistingDownloadTasks(React::ReactPromise<React::JSValue> &&result) noexcept;

  REACT_METHOD(setLogsEnabled)
  void setLogsEnabled(bool enabled) noexcept;

  REACT_METHOD(setMaxParallelDownloads)
  void setMaxParallelDownloads(double max) noexcept;

  REACT_METHOD(setAllowsCellularAccess)
  void setAllowsCellularAccess(bool allows) noexcept;

  REACT_METHOD(setNotificationGroupingConfig)
  void setNotificationGroupingConfig(React::JSValueObject config) noexcept;

  // NativeEventEmitter calls these on the module it is given; without them it warns on every
  // listener. The transfer service needs no subscription count.
  REACT_METHOD(addListener)
  void addListener(std::string eventName) noexcept;

  REACT_METHOD(removeListeners)
  void removeListeners(double count) noexcept;

private:
  std::shared_ptr<struct Downloader> m_downloader;
};

} // namespace winrt::BackgroundDownloaderWindows
