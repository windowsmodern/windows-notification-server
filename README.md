# Windows Notification Server
First, I would like to express my gratitude and apologies to the author of the Glass Toasts project (https://github.com/AndreasVerhoeven/GlassToasts); this project enables the interception and suppression of Windows balloon notifications in favor of displaying custom notifications.

Second, I intend to implement a notification center-like feature based on this project for use in my "Sidebar" project (https://github.com/WindowsModern/sidebar), and I have designed a generalized data model and notification retrieval mechanism for this purpose.

This project was developed with AI assistance and complies with the licensing requirements and scope of the Glass Toasts project.

This project can serve as a reference for sharing and learning purposes.

However, it cannot intercept Toast Notifications used in Windows 8 and later versions; it is intended for intercepting notifications on older systems.

## Windows XP support

`NotifyServer.exe` is meant to run on Windows XP as well, which imposes two build
constraints:

1. **No static imports of Vista+ APIs.** `CancelIoEx` only exists on Vista and later;
   importing it directly makes the XP loader reject the whole executable with
   `无法定位程序输入点 CancelIoEx 于动态链接库 KERNEL32.dll 上`. `CancelPendingIo()` in
   `NotifyClient/main.cpp` therefore resolves `CancelIoEx` with `GetProcAddress` and falls
   back to `CancelIo` on XP, which is sufficient because the pending `ConnectNamedPipe`
   was issued by the same thread. Do not call `CancelIoEx` directly anywhere else.
2. **Link the CRT statically.** The `Win32` and `x64` configurations use
   `<RuntimeLibrary>MultiThreaded</RuntimeLibrary>` / `MultiThreadedDebug` (`/MT`, `/MTd`)
   together with the `v140_xp` toolset. Universal CRT redistributables released after
   VS 2015 Update 3 (16.7) no longer support Windows XP, so depending on `MSVCP140.dll`,
   `VCRUNTIME140.dll` or the `api-ms-win-crt-*.dll` forwarders would make the binaries
   fail to start there.

## Timed registration (`-register-timeout`)

NotifyServer can keep the hook registered with an expiring lease. Timeouts are in milliseconds.

```
NotifyServer.exe -register-timeout [<timeout=30000>] [-add-ref] [-un-exit | -un-ref-exit]
```

- Plain (no `-add-ref`): first call registers and starts one countdown; each later plain `-register-timeout` renews it and resets that countdown to the newly supplied timeout. Default is **30000 ms**. On expiry the hook is force-unregistered and the ref count is reset; NotifyServer stays alive.
- `-add-ref`: each call adds one reference-counted lease with its own independent countdown. When a lease expires it decrements the ref count by exactly one; reaching zero unregisters the hook. Repeated calls with `-add-ref` are additional counted leases, not renewals of an old one.
- `-un-exit`: if this lease expires, shut down NotifyServer regardless of remaining references. This has priority when both exit flags are present.
- `-un-ref-exit`: on a counted lease expiry, shut down only when that decrement reached zero and unregistered the hook; if another reference remains, stay alive. It has no exit effect on a plain lease (plain expiry still performs the default unregister and stays alive).
- Manual `unregister` / `unregister-count` reaching zero cancels pending timed leases. Unknown flags, zero/negative/out-of-range timeouts are rejected with `TIMED_ERR`.

## Managed C# pipe client

`NotifyServer.Client/NotifyServerClient.cs` is a .NET Framework 4.0 class library. It talks to the existing local message-mode pipe `\\.\pipe\NotifyHookInjectorPipe` (UTF-16LE text) without spawning a NotifyServer process on each request.

```csharp
using NotifyServer.Client;

var client = new NotifyServerPipeClient ();
TimedRegistrationReply r = client.RegisterWithTimeout (3000);          // plain lease
if (!r.Success) Console.WriteLine (r.ErrorCode);
// Call Renew(3000), or RegisterWithTimeout(3000), again within 3 seconds to reset the countdown.
TimedRegistrationReply c = client.RegisterWithTimeout (
    3000,
    TimedRegistrationOptions.AddReference | TimedRegistrationOptions.ExitOnUnreferencedTimeout);
string state = client.GetState ();                                     // reply from "show"
```

Replies for timed requests start with `TIMED_OK` or `TIMED_ERR` followed by `key=value` fields (`mode`, `action`, `timeout_ms`, `ref_count`, `active_refs`, optional `lease_id`, `exit_mode`, or error `code`).

## Automated tests

`NotifyServer.TimeoutTests` is a .NET 4.0 console program that launches a fresh NotifyServer (place `NotifyServer.exe` and `NotifyHook.dll` together), drives timed requests through the managed pipe client, forwards real secondary CLI invocations, measures expiry/renewal, and checks process exit behavior. Run:

```
NotifyServer.TimeoutTests.exe <folder>\NotifyServer.exe [<result.log>]
```

It prints `ALL PASS n` and leaves no NotifyServer running. The optional second argument also writes the UTF-8 transcript to a log file (used to retrieve results from the XP VM). Stop any other NotifyServer instance first.

Validation performed for this change:

- x64 Windows host with real x64 NotifyHook: 48 checks passed.
- Windows Vista VM (x86 build, real NotifyHook): 48 checks passed.
- Windows XP Professional VM (x86 build, real NotifyHook.dll): **ALL PASS 48**, test process exit code 0. Screenshot evidence: [NotifyServer.TimeoutTests/artifacts/xp-all-pass.png](NotifyServer.TimeoutTests/artifacts/xp-all-pass.png).
