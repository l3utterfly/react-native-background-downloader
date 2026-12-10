# Background downloads on Windows

The Windows platform of this fork, beside `android/` and `ios/`: the native side of the package on
React Native Windows. The package's own JavaScript (its task objects, state machine and event
plumbing) runs unchanged; this folder supplies the native module it looks up.

Layla downloads every model, voice and mini-app through `src/services/download-manager-service.ts`,
which is built on this package, so Windows needs a real implementation rather than a stub: without
it the app cannot install a model at all.

## How the JavaScript finds it

Upstream ships `android/` and `ios/` only. No Metro override is involved, because outside iOS the
package's JS finds the module by name:

```js
RNBackgroundDownloader = NativeModules.RNBackgroundDownloader      // src/index.ts
const eventEmitter = new NativeEventEmitter(RNBackgroundDownloader)
```

So this module registers as `RNBackgroundDownloader` (`REACT_MODULE(BackgroundDownloaderWindows,
L"RNBackgroundDownloader")`) and emits the package's four events on `RCTDeviceEventEmitter`, which is
what `NativeEventEmitter` listens on outside iOS. The project is named apart from the JS name, as the
dependency guide asks. There is deliberately no codegen spec: the contract is the package's own
`src/NativeRNBackgroundDownloader.ts`, not one of ours, so `RunCodegenWindows` is off and the
contract is recorded here instead.

## Why BITS and not Windows.Networking.BackgroundTransfer

`BackgroundTransfer` is the obvious candidate and it does not work here. Every transfer fails
immediately with **"This operation is only valid in the context of an app container"**: that API is
for UWP apps, and Layla is a *packaged full-trust desktop* app (`runFullTrust`), which has package
identity but is not an app container. Package identity is not enough — do not reach for that API
again in this port.

BITS (`IBackgroundCopyManager`) is the mirror image: unavailable to app containers, available to
desktop apps, and it is the service Windows Update itself transfers with. It gives us the semantics
the package promises on mobile — transfers that keep running while the app is closed, resume,
pause and progress — without us writing a download engine.

| JS | Windows |
|---|---|
| `download(options)` | Creates a BITS download job at foreground priority. `headers` become custom HTTP headers, `isAllowedOverMetered` picks the job's cost policy, `progressInterval`/`progressMinBytes` throttle the progress event. Fire-and-forget: failures arrive as `downloadFailed`, never as a rejected call |
| `pauseTask` / `resumeTask` | `IBackgroundCopyJob::Suspend()` / `Resume()`; for an in-app download (see below), pause keeps the partial file and resume continues it with a Range request |
| `stopTask` | Cancels the job and removes the destination file. No event follows, as on mobile |
| `getExistingDownloadTasks()` | Re-adopts the jobs BITS still has from earlier runs (see below), then reports every live task |
| `completeHandler(id)` | Resolves; it tells an iOS background session the app is done with a download and has no Windows counterpart |
| `updateTaskHeaders` | Resolves `false`; changing a running job's headers is not worth the restart it would cost |
| `setMaxParallelDownloads`, `setAllowsCellularAccess`, `setNotificationGroupingConfig` | No-ops. BITS schedules the queue itself, metering is per download, and download notifications are an Android foreground-service feature |
| `addListener` / `removeListeners` | No-ops, so `NativeEventEmitter` does not warn |
| `downloadBegin`, `downloadProgress`, `downloadComplete`, `downloadFailed` | Emitted on `RCTDeviceEventEmitter` with the package's payloads; progress is an array, as the mobile modules batch it. `downloadBegin` carries no headers: BITS does not hand the response back, and nothing reads them |

Uploads (`upload`, `getExistingUploadTasks`, …) are not implemented. They are optional in the
package's spec, its JS checks for them before calling, and the app never uploads.

## No constants, and what that costs

The module exposes **no constants**, and this is deliberate — changing it will crash the app or
break downloads:

- RNW's native module object is a JSI host object. It does not surface constants as properties, so
  `RNBackgroundDownloader.documents` is always `undefined` whatever we register.
- Declaring a constant provider makes RNW expose a `getConstants` method, which sends the package
  down its fallback path: `Object.assign(module, module.getConstants())`. That throws
  *"Cannot assign to property … on HostObject with default setter"* against a host object.
- Declaring a `getConstants` method as well **crashes the app** the moment JS first touches the
  module: RNW's `AddSyncMethod` fails because the constant provider already claimed that name, and
  the failure comes out as an unhandled exception during module registration.

With neither, the package skips the whole block. The cost is that JS cannot map a task's numeric
state, so every task from `getExistingDownloadTasks()` stays at the package's own `'PENDING'`. The
module is written around that:

- an in-flight task reported as `'PENDING'` is exactly what the app's download manager treats as
  "still transferring" — it attaches its handlers and the job is driven by the events;
- a job that **finished** while the app was closed is completed here and *not* reported, because JS
  could not be told `'DONE'`; the download manager's own path for a job with no native task and a
  staged archive present then installs it;
- a job the user **paused** is reported like any other, so it is not resumed automatically after a
  restart. Resuming it from the Download Manager screen works.

## Behaviour worth knowing

**The destination only exists when the download is complete.** BITS transfers into a temporary file
of its own and only moves the bytes to the destination when the job is completed, which is what the
Android and iOS modules do and what the app depends on: `download-manager-service` installs any
staged archive it finds after a restart, so a partial file under the real name would be installed as
a corrupt model. BITS does leave a zero-length placeholder at the destination while a job runs, and
a cancelled job does not always remove it in time, so failures and `stopTask` delete it explicitly.

**Transfers outlive the app.** BITS keeps going while Layla is closed. On the first
`getExistingDownloadTasks()` the module enumerates the user's BITS jobs, recognises ours by a marker
in the job description, and re-adopts them with their byte counts; a job that finished meanwhile is
completed and its file put in place. The description also carries the JS task id, the destination as
JavaScript spelled it and the metadata, because BITS stores none of that; it is capped at 1024
characters, so metadata is dropped rather than truncated when it does not fit (the app keeps its own
copy and never reads this one back).

Everything that touches BITS runs on one worker thread that owns the COM apartment and the copy
manager; the module's methods only post work to it, and that thread polls the live jobs every 400 ms
and turns their state into the package's events. One downloader per process, not per module
instance, so a JS reload keeps the running transfers.

Transient errors retry at a minimum interval of 60 seconds, with a five-minute no-progress
timeout, on both new and restored jobs. BITS then changes the job to an error and the module emits
`downloadFailed` with the underlying error. This replaces BITS's default 14-day retry period.
Queued, connecting and transient-error jobs do not emit begin/progress events; those events start
when BITS reports that it is transferring.

## When BITS will not run a job: the in-app download

BITS applies the owner package's **background-access settings** to every job a packaged app creates,
and it does not treat a full-trust desktop app as being in the foreground -- so these hold a job at
zero bytes even while the user is looking at Layla:

| Code | Cause |
|---|---|
| `0x8020006E` `BG_E_BLOCKED_BY_BACKGROUND_ACCESS_POLICY` | Settings → Apps → Installed apps → Layla → Advanced options → *Background apps permissions* is **Never** (or the old global "let apps run in the background" switch is off, or the `LetAppsRunInBackground` policy forces deny) |
| `0x80200070` `BG_E_BLOCKED_BY_SYSTEM_POLICY` | system policy |
| `0x8020003E` `BG_E_BLOCKED_BY_POLICY` | Group Policy |
| `0x80200067` / `0x80200068` | battery policy / battery (energy) saver |
| `0x8020006F` `BG_E_BLOCKED_BY_GAME_MODE` | another app holds Game Mode |

Before this fallback existed, the job sat there until the five-minute no-progress timeout and the
user saw *"The background access settings of the job's owner app prevent the job from transferring
at this time. (BITS 0x8020006E, context 2)"*.

Now the poll loop checks a queued, transient-error or error job's error code, and on one of these
cancels the BITS job and continues the task as an in-process WinHTTP download
(`DirectDownload.cpp`). JS sees nothing change: the same task id, begin/progress/complete/failed
events, and `pauseTask`/`resumeTask`/`stopTask`. The log records the switch as
`BITS will not run <id>: <reason>. Downloading in the app instead.`

What the in-app download keeps and what it gives up:

- The destination still only appears when the file is complete: bytes go to
  `<destination>.<pid>-<n>.partial` and are moved onto it at the end. A partial file left by a crash
  sits in the download manager's staging folder, which it purges on the next start.
- Custom headers carry over (read back from the BITS job, so re-adopted jobs keep them too). It uses
  the system proxy settings (`WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY`).
- Network errors, timeouts (30 s), 408/429/5xx and a body cut short are retried with a Range request
  every 5 s; five attempts in a row without progress fail the task. Certificate and URL errors fail
  at once. HTTP errors are reported as `BG_E_HTTP_ERROR_xxx` (`0x80190000 + status`), as BITS does.
- **It does not survive the app closing.** The transfer runs on a thread of the app's process. On the
  next launch there is no BITS job to re-adopt, so the download manager treats it like any download
  with no native task.
- Metered-network policy is not applied; the app always passes `isAllowedOverMetered: true`.

`DirectDownload` takes no React or BITS types, so it can be tested on its own: build it next to a
stub `pch.h` that includes `<windows.h>`, link `winhttp.lib`, and point it at a local server that
honours Range. A run like that checked full downloads, pause/resume with Range, a server that
ignores Range, a connection dropped mid-body, stop (also while paused) and a 404. The BITS-to-in-app
switch itself has not been checked in the app, because that needs the background-apps setting at
Never.

## Logging

Logging is **on by default** (`setConfig({isLogsEnabled})` still controls it) and writes to
`%LOCALAPPDATA%\Packages\<package>\LocalState\background-downloads.log`. A packaged app has no
console and its debug output is invisible without a debugger, so this file is usually the only
record of why a download failed — it carries the BITS error description and HTTP status, e.g.
`failed model-x: Forbidden (403).` The app's own first `getExistingDownloadTasks()` runs before
`setConfig` may have enabled logging, and that is the call that restores jobs, which is why the
default is on.

Error descriptions fall back to US English when BITS has no resources for the user's UI language
(for example, en-GB), and include the HRESULT and BITS error context. An unchanged transient error
is logged once instead of every 400 ms.

If downloads stay at zero bytes with `0x80200010` (`BG_E_NETWORK_DISCONNECTED`), BITS believes
there is no connected network. A browser or direct HTTPS request can still work in this state.
Check `Get-NetConnectionProfile` and an independent BITS transfer before changing the app's URLs
or event wiring. Restarting BITS from an elevated PowerShell (`Restart-Service BITS`) can refresh
its network state; this requires administrator rights and affects all BITS jobs on the machine.

## Building and checking

Layla lists the package in `windows/package.json`
(`"@kesha-antonov/react-native-background-downloader": "file:../modules/react-native-background-downloader"`),
so `npx react-native run-windows` builds this project with the app. Check `windows/windows/Layla/AutolinkedNativeModules.g.cpp` lists it after adding
the dependency; one `run-windows` has been known to report "No auto-linking changes necessary" for a
new package, in which case run `npx react-native autolink-windows --no-telemetry` by hand.

Building this project on its own needs `/restore` first, or MIDL fails on `ReactPackageProvider.idl`
with MIDL2025:

```powershell
msbuild windows/BackgroundDownloaderWindows.sln /restore /p:Configuration=Debug /p:Platform=x64
```

`bitsadmin /list` and `Get-BitsTransfer` from an ordinary shell do **not** show the app's jobs — a
packaged app's BITS jobs are not visible to a plain user session — so check the module's own log and
`getExistingDownloadTasks()` instead. The BITS service's own view of a job's life is in the
**Microsoft-Windows-Bits-Client/Operational** event log, which is readable without elevation and was
what proved transfers continue after the app exits.

To inspect jobs with the app's package identity, `Invoke-CommandInDesktopPackage` can launch a
hidden PowerShell with `-PackageFamilyName <package-family> -AppId App`; run `Get-BitsTransfer`
there and write its output to a diagnostic file. This exposes the native job state and
`InternalErrorCode` even when the app's currently deployed module has older logging.

### Verified in the app

Driven through `nativeModuleProxy.RNBackgroundDownloader` over Metro's CDP inspector:

- a small file and a 50 MB file download to the exact destination given, and complete;
- `getExistingDownloadTasks()` lists a running task with live byte counts, its metadata and its
  destination;
- `pauseTask` suspends it;
- with the app **killed** mid-transfer, BITS kept transferring (a 4 GB model went from ~150 MB to
  ~500 MB while Layla was not running) and the next launch re-adopted the task with its id,
  metadata and progress intact;
- a transfer that finished while the app was closed was completed on the next launch and the file
  was in place at full size;
- `stopTask` cancels and leaves no file behind;
- a rejected URL fails with a readable message (`Forbidden (403).`) and no leftover file.
