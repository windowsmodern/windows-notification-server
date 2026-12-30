// Injector.cpp : NotifyHook 注入器主程序
//
#define HMODULE_MODE_EXE

#include <Windows.h>
#include <iostream>
#include <string>
#include <vector>
#include <sstream>
#include <locale>
#include <cwctype>
#include <stdint.h>
#include "crisect.h"

template <typename T>
static std::wstring CompatToWString (T value)
{
	std::wostringstream stream;
	stream << value;
	return stream.str ();
}

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "kernel32.lib")

// ============================================================
// 常量
// ============================================================
#define PIPE_NAME       L"\\\\.\\pipe\\NotifyHookInjectorPipe"
#define MUTEX_NAME      L"Local\\NotifyHookInjectorMutex"
#define PIPE_BUF_SIZE   4096
#define DEFAULT_REGISTER_TIMEOUT_MS 30000
#define MAX_COUNTED_TIMEOUT_LEASES 4096

// ============================================================
// 导出函数类型
// ============================================================
typedef HRESULT (*PFN_NhInstallHook) ();
typedef HRESULT (*PFN_NhUninstallHook) ();
typedef BOOL (*PFN_NhHookExists) ();
typedef void (*PFN_NhForceReset) ();
typedef BOOL (*PFN_NhIsHookAlive) ();

// ============================================================
// 全局状态
// ============================================================
static HANDLE g_hMutex = NULL;
static HANDLE g_hStopEvent = NULL;
static HANDLE g_hServerThread = NULL;

static HMODULE g_hDll = NULL;
static PFN_NhInstallHook   g_pfnInstallHook = NULL;
static PFN_NhUninstallHook g_pfnUninstallHook = NULL;
static PFN_NhHookExists    g_pfnHookExists = NULL;
static PFN_NhForceReset g_pfnForceReset = NULL;
static PFN_NhIsHookAlive g_pfnIsHookAlive = NULL;

static bool g_quiet = false;
static bool g_hookState = false;
static int64_t g_hookRefCount = 0;

static HANDLE g_hExplorerWatchThread = NULL;

static CriticalSection g_hookLock;
static bool g_hookLockInit = false;

// Timed registrations (millisecond lease timers, XP-compatible waitable timer + worker thread)
struct CountedTimeoutLease
{
	unsigned long long Id;
	DWORD DeadlineTick;
	DWORD TimeoutMs;
	bool UnExit;
	bool UnRefExit;
};

static bool g_plainTimeoutActive = false;
static DWORD g_plainTimeoutDeadline = 0;
static DWORD g_plainTimeoutMs = 0;
static bool g_plainTimeoutUnExit = false;
static bool g_plainTimeoutUnRefExit = false;
static std::vector<CountedTimeoutLease> g_countedTimeoutLeases;
static unsigned long long g_nextTimeoutLeaseId = 0;
static HANDLE g_hTimeoutTimer = NULL;
static HANDLE g_hTimeoutWake = NULL;
static HANDLE g_hTimeoutThread = NULL;

struct RegisterTimeoutRequest
{
	DWORD TimeoutMs;
	bool AddRef;
	bool UnExit;
	bool UnRefExit;
};

static void WakeTimeoutScheduler ();
static void CancelAllTimedRegistrationsLocked ();
static std::wstring TimeoutExitModeName (bool unExit, bool unRefExit);

// ============================================================
// 输出辅助
// ============================================================
static std::wstring GetLocalTimeString ()
{
	SYSTEMTIME st;
	GetLocalTime (&st);
	WCHAR buf [64] = { 0 };
	swprintf_s (buf, _countof (buf),
		L"%04u-%02u-%02u %02u:%02u:%02u.%03u",
		st.wYear, st.wMonth, st.wDay,
		st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
	return buf;
}

static void Output (const std::wstring &msg)
{
	if (g_quiet) return;
	if (msg.empty ()) return;
	std::wcout << L"[" << GetLocalTimeString () << L"] " << msg << L"\r\n";
	std::wcout.flush ();
}

static void OutputError (const std::wstring &msg)
{
	if (g_quiet) return;
	if (msg.empty ()) return;
	std::wcerr << L"[" << GetLocalTimeString () << L"] ERROR: " << msg << L"\r\n";
	std::wcerr.flush ();
}

// ============================================================
// 清屏
// ============================================================
static void ClearConsole ()
{
	HANDLE hOut = GetStdHandle (STD_OUTPUT_HANDLE);
	if (hOut == INVALID_HANDLE_VALUE || hOut == NULL) return;
	CONSOLE_SCREEN_BUFFER_INFO csbi;
	if (!GetConsoleScreenBufferInfo (hOut, &csbi)) return;
	DWORD cellCount = csbi.dwSize.X * csbi.dwSize.Y;
	COORD home = { 0, 0 };
	DWORD written = 0;
	FillConsoleOutputCharacterW (hOut, L' ', cellCount, home, &written);
	FillConsoleOutputAttribute (hOut, csbi.wAttributes, cellCount, home, &written);
	SetConsoleCursorPosition (hOut, home);
}

// ============================================================
// 路径辅助
// ============================================================
static std::wstring GetExeDirectory ()
{
	WCHAR path [MAX_PATH] = { 0 };
	DWORD len = GetModuleFileNameW (NULL, path, MAX_PATH);
	if (len == 0) return L".";
	std::wstring s (path, len);
	size_t pos = s.find_last_of (L"\\/");
	return (pos == std::wstring::npos) ? s : s.substr (0, pos);
}

static std::wstring GetHookDllPath ()
{
	return GetExeDirectory () + L"\\NotifyHook.dll";
}

// ============================================================
// 十六进制格式化
// ============================================================
static std::wstring ToHex (HRESULT hr)
{
	WCHAR buf [16] = { 0 };
	swprintf_s (buf, L"%08X", (unsigned)hr);
	return buf;
}

// ============================================================
// DLL 加载
// ============================================================
static bool LoadHookDll ()
{
	if (g_hDll) return true;

	std::wstring dllPath = GetHookDllPath ();
	g_hDll = LoadLibraryW (dllPath.c_str ());
	if (!g_hDll)
	{
		OutputError (L"Failed to load NotifyHook.dll (err=" +
			CompatToWString (GetLastError ()) + L", path=" + dllPath + L")");
		return false;
	}

	g_pfnInstallHook = (PFN_NhInstallHook)GetProcAddress (g_hDll, "NhInstallHook");
	g_pfnUninstallHook = (PFN_NhUninstallHook)GetProcAddress (g_hDll, "NhUninstallHook");
	g_pfnHookExists = (PFN_NhHookExists)GetProcAddress (g_hDll, "NhHookExists");
	g_pfnForceReset = (PFN_NhForceReset)GetProcAddress (g_hDll, "NhForceReset");
	g_pfnIsHookAlive = (PFN_NhIsHookAlive)GetProcAddress (g_hDll, "NhIsHookAlive");
	if (!g_pfnInstallHook || !g_pfnUninstallHook || !g_pfnHookExists || !g_pfnForceReset || !g_pfnIsHookAlive)
	{
		OutputError (L"Failed to resolve exports in NotifyHook.dll");
		FreeLibrary (g_hDll);
		g_hDll = NULL;
		return false;
	}
	return true;
}

// 打开承载 Shell_TrayWnd 的进程同步句柄
static HANDLE OpenExplorerSyncHandle ()
{
	HWND hTray = FindWindowW (L"Shell_TrayWnd", nullptr);
	if (!hTray) return NULL;

	DWORD pid = 0;
	GetWindowThreadProcessId (hTray, &pid);
	if (!pid) return NULL;

	return OpenProcess (SYNCHRONIZE, FALSE, pid);
}

// 等待新的托盘窗口出现（带超时 / 停止事件响应）
static bool WaitForNewTrayWindow (DWORD timeoutMs)
{
	DWORD start = GetTickCount ();
	while (WaitForSingleObject (g_hStopEvent, 0) != WAIT_OBJECT_0)
	{
		HWND hTray = FindWindowW (L"Shell_TrayWnd", nullptr);
		if (hTray && IsWindowVisible (hTray)) return true;
		if (GetTickCount () - start > timeoutMs) return false;
		Sleep (200);
	}
	return false;
}

static DWORD WINAPI ExplorerWatchThread (LPVOID)
{
	Output (L"[Watch] Explorer watch thread started.");
	bool pendingReinstall = false;

	while (WaitForSingleObject (g_hStopEvent, 0) != WAIT_OBJECT_0)
	{
		HANDLE hExplorer = OpenExplorerSyncHandle ();

		if (hExplorer)
		{
			HANDLE handles [2] = { hExplorer, g_hStopEvent };
			DWORD wr = WaitForMultipleObjects (2, handles, FALSE, INFINITE);
			CloseHandle (hExplorer);
			if (wr == WAIT_OBJECT_0 + 1) break;      // 停止事件
			if (wr != WAIT_OBJECT_0) continue;

			Output (L"[Watch] explorer.exe terminated. Resetting hook state...");
			if (g_pfnForceReset) g_pfnForceReset ();
			{
				CreateScopedLock (g_hookLock);
				g_hookState = false;
				// 只有计数值 > 0 才标记"待重装"
				pendingReinstall = (g_hookRefCount > 0);
			}
			WaitForNewTrayWindow (15000);
		}
		else
		{
			Sleep (500);
		}

		// 周期性尝试重装（含首次进入和失败重试）
		if (pendingReinstall && WaitForSingleObject (g_hStopEvent, 0) != WAIT_OBJECT_0)
		{
			Sleep (800);   // 给 explorer 一点初始化时间
			if (g_pfnInstallHook)
			{
				HRESULT hr = g_pfnInstallHook ();
				if (SUCCEEDED (hr))
				{
					CreateScopedLock (g_hookLock);
					g_hookState = true;
					int64_t rc = g_hookRefCount;
					Output (L"[Watch] Hook reinstalled on new explorer. RefCount=" + CompatToWString (rc));
					pendingReinstall = false;
				}
				else
				{
					Output (L"[Watch] Reinstall failed, will retry. HRESULT=0x" + ToHex (hr));
					Sleep (2000);   // 重试节流
				}
			}
		}
	}

	Output (L"[Watch] Explorer watch thread exiting.");
	return 0;
}

// ============================================================
// 命令实现
// ============================================================
static std::wstring CommandRegister ()
{
	CreateScopedLock (g_hookLock);
	if (!LoadHookDll ()) return L"Failed to load NotifyHook.dll";

	if (!g_pfnIsHookAlive || !g_pfnIsHookAlive ())
	{
		HRESULT hr = g_pfnInstallHook ();
		if (FAILED (hr))
			return L"Failed to register hook. HRESULT=0x" + ToHex (hr);
		g_hookState = true;
	}
	else return L"Hook is already registered";

	HRESULT hr = g_pfnInstallHook ();
	if (SUCCEEDED (hr))
	{
		g_hookState = true;
		if (g_hookRefCount <= 0) g_hookRefCount = 1;
		return L"Hook registered successfully. HRESULT=0x" + ToHex (hr);
	}
	return L"Failed to register hook. HRESULT=0x" + ToHex (hr);
}

static std::wstring CommandUnregister ()
{
	CreateScopedLock (g_hookLock);
	if (!g_hDll)
		return L"DLL not loaded; hook is not registered";

	if (!g_pfnHookExists ())
		return L"Hook is not registered";

	HRESULT hr = g_pfnUninstallHook ();
	if (SUCCEEDED (hr))
	{
		g_hookState = false;
		g_hookRefCount = 0;
		CancelAllTimedRegistrationsLocked ();
		WakeTimeoutScheduler ();
		return L"Hook unregistered successfully. HRESULT=0x" + ToHex (hr);
	}
	return L"Failed to unregister hook. HRESULT=0x" + ToHex (hr);
}
// 计次注册：+1；钩子未安装时才真正安装
static std::wstring CommandRegisterCounted ()
{
	CreateScopedLock (g_hookLock);
	if (!LoadHookDll ()) return L"Failed to load NotifyHook.dll";

	if (!g_pfnIsHookAlive || !g_pfnIsHookAlive ())
	{
		HRESULT hr = g_pfnInstallHook ();
		if (FAILED (hr))
			return L"Failed to register hook. HRESULT=0x" + ToHex (hr);
		g_hookState = true;
	}

	++ g_hookRefCount;
	return L"Hook ref-count registered. RefCount=" + CompatToWString (g_hookRefCount);
}

// 计次反注册：-1；计数降到 0 时才真正卸载
static std::wstring CommandUnregisterCounted ()
{
	CreateScopedLock (g_hookLock);
	if (!g_hDll)
		return L"DLL not loaded; hook is not registered";

	if (g_hookRefCount <= 0)
	{
		g_hookRefCount = 0;
		// 若钩子不知为何仍存在，一并清掉
		if (g_pfnHookExists && g_pfnHookExists ())
		{
			g_pfnUninstallHook ();
			g_hookState = false;
		}
		CancelAllTimedRegistrationsLocked ();
		WakeTimeoutScheduler ();
		return L"Hook ref count is already 0; nothing to unregister";
	}

	-- g_hookRefCount;

	if (g_hookRefCount == 0)
	{
		if (g_pfnHookExists && g_pfnHookExists ())
		{
			HRESULT hr = g_pfnUninstallHook ();
			if (FAILED (hr))
			{
				++ g_hookRefCount;  // 回滚
				return L"Failed to unregister hook. HRESULT=0x" + ToHex (hr);
			}
		}
		g_hookState = false;
		CancelAllTimedRegistrationsLocked ();
		WakeTimeoutScheduler ();
		return L"Hook ref count reached 0; hook unregistered";
	}

	return L"Hook ref-count unregistered. RefCount=" + CompatToWString (g_hookRefCount);
}

static std::wstring CommandShow ()
{
	CreateScopedLock (g_hookLock);
	std::wstringstream ss;
	ss << L"Instance PID: " << GetCurrentProcessId () << L"\r\n";
	ss << L"DLL path: " << GetHookDllPath () << L"\r\n";
	if (g_hDll && g_pfnHookExists)
	{
		BOOL exists = g_pfnHookExists ();
		ss << L"Hook state: " << (exists ? L"REGISTERED" : L"NOT REGISTERED") << L"\r\n";
		ss << L"Hook ref count: " << g_hookRefCount;
	}
	else
	{
		ss << L"Hook state: DLL NOT LOADED" << L"\r\n";
		ss << L"Hook ref count: " << g_hookRefCount;
	}
	DWORD now = GetTickCount ();
	if (g_plainTimeoutActive)
	{
		LONG remaining = (LONG)(g_plainTimeoutDeadline - now);
		if (remaining < 0) remaining = 0;
		ss << L"\r\nTimed plain registration: ACTIVE timeout_ms=" << g_plainTimeoutMs << L" remaining_ms=" << remaining << L" exit_mode=" << TimeoutExitModeName (g_plainTimeoutUnExit, g_plainTimeoutUnRefExit);
	}
	else ss << L"\r\nTimed plain registration: INACTIVE";
	ss << L"\r\nTimed counted leases: " << g_countedTimeoutLeases.size ();
	for (size_t i = 0; i < g_countedTimeoutLeases.size (); ++ i)
	{
		const CountedTimeoutLease &lease = g_countedTimeoutLeases [i];
		LONG remaining = (LONG)(lease.DeadlineTick - now);
		if (remaining < 0) remaining = 0;
		ss << L"\r\n  lease_id=" << lease.Id << L" timeout_ms=" << lease.TimeoutMs << L" remaining_ms=" << remaining << L" exit_mode=" << TimeoutExitModeName (lease.UnExit, lease.UnRefExit);
	}
	return ss.str ();
}

static std::wstring CommandHelp ()
{
	return
		L"Available commands (prefix '/' or '-', case-insensitive):\r\n"
		L"  register              - Register the Shell_NotifyIcon hook (non-counted)\r\n"
		L"  unregister            - Unregister the hook (force uninstall, reset ref count)\r\n"
		L"  unregister-exit       - Unregister the hook (force uninstall, reset ref count), and shut down the injector if the hook is gone\r\n"
		L"  register-count        - Register the hook with reference counting (+1)\r\n"
		L"  unregister-count      - Unregister the hook with reference counting (-1)\r\n"
		L"  unregister-count-exit - Same as unregister-count, and shut down the injector when ref count reaches 0\r\n"
		L"  show                  - Show current hook state and ref count\r\n"
		L"  help                  - Show this help\r\n"
		L"  clear                 - Clear the console screen\r\n"
		L"  quiet                 - Disable output (differentiated)\r\n"
		L"  verbose               - Enable output (default, differentiated)\r\n"
		L"  exit                  - Shut down the primary instance (aliases: quit, shutdown)\r\n"
		L"\r\n"
		L"Timed registration (CLI or pipe text command; timeout in milliseconds, default 30000):\r\n"
		L"  register-timeout [<ms>] [-add-ref] [-un-exit | -un-ref-exit]\r\n"
		L"    plain: renewed by each new plain request; expiry force-unregisters.\r\n"
		L"    -add-ref: adds one counted lease; its expiry decrements by one.\r\n"
		L"    -un-exit: on expiry shut down regardless of other references.\r\n"
		L"    -un-ref-exit: on counted expiry shut down only if the count became zero and unregistered.\r\n"
		L"    -un-exit has priority if both exit flags are supplied.\r\n"
		L"  Pipe replies for timed commands start with TIMED_OK or TIMED_ERR key=value tokens.\r\n"
		L"\r\n"
		L"No argument:  Become primary instance if none exists, otherwise query state.";
}

// clear：清屏后输出一句
static std::wstring CommandClear ()
{
	ClearConsole ();
	Output (L"Console cleared.");
	return L"";
}

// quiet：差异化，已经是 quiet 则什么都不做
static std::wstring CommandQuiet ()
{
	if (g_quiet) return L"";
	Output (L"Output disabled (quiet mode).");
	g_quiet = true;
	return L"";
}

// verbose：差异化，已经是 verbose 则什么都不做
static std::wstring CommandVerbose ()
{
	if (!g_quiet) return L"";
	g_quiet = false;
	Output (L"Output enabled (verbose mode).");
	return L"";
}

// exit：请求主实例退出
static std::wstring CommandExit ()
{
	if (g_hStopEvent)
		SetEvent (g_hStopEvent);
	return L"Injector shutdown requested. Goodbye!";
}

static std::wstring CommandUnregisterExit ()
{
	auto ret = CommandUnregister ();
	{
		CreateScopedLock (g_hookLock);
		if (g_hDll && g_pfnHookExists && !g_pfnHookExists ())
		{
			ret += L"\n" + CommandExit ();
		}
	}
	return ret;

}
static std::wstring CommandUnregisterCountedExit ()
{
	auto ret = CommandUnregisterCounted ();
	{
		CreateScopedLock (g_hookLock);
		if (g_hookRefCount <= 0)
		{
			ret += L"\n" + CommandExit ();
		}
	}
	return ret;
}

// ============================================================
// 命令归一化与分发
// ============================================================
// ============================================================
// Timed registration scheduler (Windows XP compatible)
// ============================================================
static bool TimeDeadlineReached (DWORD now, DWORD deadline)
{
	return (LONG)(now - deadline) >= 0;
}

static void WakeTimeoutScheduler ()
{
	if (g_hTimeoutWake) SetEvent (g_hTimeoutWake);
}

static void CancelAllTimedRegistrationsLocked ()
{
	g_plainTimeoutActive = false;
	g_plainTimeoutDeadline = 0;
	g_plainTimeoutMs = 0;
	g_plainTimeoutUnExit = false;
	g_plainTimeoutUnRefExit = false;
	g_countedTimeoutLeases.clear ();
}

static bool ProcessExpiredTimeoutsLocked (DWORD now, std::vector<std::wstring> &messages, bool &exitRequested)
{
	// Plain timed registration: each renewal resets this single deadline.
	if (g_plainTimeoutActive && TimeDeadlineReached (now, g_plainTimeoutDeadline))
	{
		DWORD expiredMs = g_plainTimeoutMs;
		bool unExit = g_plainTimeoutUnExit;
		g_plainTimeoutActive = false;
		g_plainTimeoutDeadline = 0;
		g_plainTimeoutMs = 0;
		g_plainTimeoutUnExit = false;
		g_plainTimeoutUnRefExit = false;
		// Default plain timeout is the existing forced unregister, which also owns all counted refs.
		g_countedTimeoutLeases.clear ();

		if (unExit)
		{
			g_hookRefCount = 0;
			messages.push_back (L"Timed registration expired after " + CompatToWString (expiredMs) + L" ms; shutting down (-un-exit).");
			exitRequested = true;
			return true;
		}

		std::wstring msg = L"Timed registration expired after " + CompatToWString (expiredMs) + L" ms; ";
		if (g_hDll && g_pfnHookExists && g_pfnHookExists ())
		{
			HRESULT hr = g_pfnUninstallHook ();
			if (SUCCEEDED (hr))
			{
				g_hookState = false;
				g_hookRefCount = 0;
				msg += L"hook unregistered. HRESULT=0x" + ToHex (hr);
			}
			else
			{
				msg += L"failed to unregister hook. HRESULT=0x" + ToHex (hr);
			}
		}
		else
		{
			g_hookState = false;
			g_hookRefCount = 0;
			msg += L"hook is not registered.";
		}
		messages.push_back (msg);
	}

	// Counted leases are independent: each request owns one reference and one expiry.
	std::vector<CountedTimeoutLease> expired;
	std::vector<CountedTimeoutLease> remaining;
	for (size_t i = 0; i < g_countedTimeoutLeases.size (); ++ i)
	{
		const CountedTimeoutLease &lease = g_countedTimeoutLeases [i];
		if (TimeDeadlineReached (now, lease.DeadlineTick)) expired.push_back (lease);
		else remaining.push_back (lease);
	}
	if (!expired.empty ()) g_countedTimeoutLeases.swap (remaining);

	for (size_t i = 0; i < expired.size (); ++ i)
	{
		const CountedTimeoutLease &lease = expired [i];
		bool unregistered = false;
		std::wstring msg = L"Timed counted lease expired. LeaseId=" + CompatToWString (lease.Id) +
			L" TimeoutMs=" + CompatToWString (lease.TimeoutMs);

		if (g_hookRefCount > 0) -- g_hookRefCount;
		// A still-active plain timed registration owns the baseline reference.
		if (g_plainTimeoutActive && g_hookRefCount <= 0) g_hookRefCount = 1;

		if (g_hookRefCount == 0)
		{
			if (g_hDll && g_pfnHookExists && g_pfnHookExists ())
			{
				HRESULT hr = g_pfnUninstallHook ();
				if (SUCCEEDED (hr))
				{
					g_hookState = false;
					unregistered = true;
					msg += L"; RefCount=0; hook unregistered. HRESULT=0x" + ToHex (hr);
				}
				else
				{
					++ g_hookRefCount; // preserve ownership if uninstall failed
					msg += L"; failed to unregister hook. HRESULT=0x" + ToHex (hr);
				}
			}
			else
			{
				g_hookState = false;
				unregistered = true;
				msg += L"; RefCount=0; hook is not registered.";
			}
		}
		else
		{
			msg += L"; RefCount=" + CompatToWString (g_hookRefCount) + L"; hook remains registered.";
		}

		// -un-exit has priority over -un-ref-exit.
		bool shouldExit = lease.UnExit || (lease.UnRefExit && unregistered);
		if (shouldExit)
		{
			if (lease.UnExit) msg += L" Shutting down (-un-exit).";
			else msg += L" Shutting down (-un-ref-exit: ref count reached zero).";
			exitRequested = true;
		}
		messages.push_back (msg);
		if (exitRequested) break;
	}
	return exitRequested;
}

static bool GetNextTimeoutDelayLocked (DWORD now, DWORD &delayMs)
{
	bool found = false;
	LONG best = 0;
	if (g_plainTimeoutActive)
	{
		LONG rem = (LONG)(g_plainTimeoutDeadline - now);
		if (rem < 0) rem = 0;
		best = rem;
		found = true;
	}
	for (size_t i = 0; i < g_countedTimeoutLeases.size (); ++ i)
	{
		LONG rem = (LONG)(g_countedTimeoutLeases [i].DeadlineTick - now);
		if (rem < 0) rem = 0;
		if (!found || rem < best) { best = rem; found = true; }
	}
	if (found) delayMs = (DWORD)best;
	return found;
}

static DWORD WINAPI TimeoutSchedulerThread (LPVOID)
{
	for (;;)
	{
		if (WaitForSingleObject (g_hStopEvent, 0) == WAIT_OBJECT_0) break;

		std::vector<std::wstring> messages;
		bool exitRequested = false;
		bool hasDeadline = false;
		DWORD waitMs = 0;
		{
			CreateScopedLock (g_hookLock);
			DWORD now = GetTickCount ();
			ProcessExpiredTimeoutsLocked (now, messages, exitRequested);
			if (!exitRequested) hasDeadline = GetNextTimeoutDelayLocked (now, waitMs);
		}
		for (size_t i = 0; i < messages.size (); ++ i) Output (messages [i]);

		if (exitRequested)
		{
			if (g_hStopEvent) SetEvent (g_hStopEvent);
			break;
		}

		HANDLE handles [3] = { g_hStopEvent, g_hTimeoutWake, g_hTimeoutTimer };
		DWORD count = hasDeadline ? 3 : 2;
		if (hasDeadline)
		{
			// Relative due time is negative in 100 ns units. Minimum one millisecond.
			LARGE_INTEGER due;
			LONGLONG ms = waitMs < 1 ? 1 : (LONGLONG)waitMs;
			due.QuadPart = -(ms * 10000LL);
			if (!SetWaitableTimer (g_hTimeoutTimer, &due, 0, NULL, NULL, FALSE))
				Sleep (10);
		}
		DWORD wr = WaitForMultipleObjects (count, handles, FALSE, INFINITE);
		if (wr == WAIT_OBJECT_0 || wr == WAIT_FAILED) break;
		// Wake event -> recompute deadlines. Timer -> loop and expire.
	}
	return 0;
}

static bool StartTimeoutScheduler ()
{
	g_hTimeoutTimer = CreateWaitableTimerW (NULL, FALSE, NULL);
	g_hTimeoutWake = CreateEventW (NULL, FALSE, FALSE, NULL);
	if (!g_hTimeoutTimer || !g_hTimeoutWake)
	{
		if (g_hTimeoutTimer) { CloseHandle (g_hTimeoutTimer); g_hTimeoutTimer = NULL; }
		if (g_hTimeoutWake) { CloseHandle (g_hTimeoutWake); g_hTimeoutWake = NULL; }
		return false;
	}
	g_hTimeoutThread = CreateThread (NULL, 0, TimeoutSchedulerThread, NULL, 0, NULL);
	if (!g_hTimeoutThread)
	{
		CloseHandle (g_hTimeoutTimer); g_hTimeoutTimer = NULL;
		CloseHandle (g_hTimeoutWake); g_hTimeoutWake = NULL;
		return false;
	}
	return true;
}

static void CleanupTimeoutScheduler ()
{
	if (g_hTimeoutThread)
	{
		WaitForSingleObject (g_hTimeoutThread, 3000);
		CloseHandle (g_hTimeoutThread);
		g_hTimeoutThread = NULL;
	}
	if (g_hTimeoutTimer) { CloseHandle (g_hTimeoutTimer); g_hTimeoutTimer = NULL; }
	if (g_hTimeoutWake) { CloseHandle (g_hTimeoutWake); g_hTimeoutWake = NULL; }
}

static std::wstring NormalizeCommand (const std::wstring &arg)
{
	std::wstring s = arg;
	if (!s.empty () && (s [0] == L'/' || s [0] == L'-'))
		s = s.substr (1);
	for (std::wstring::iterator it = s.begin (); it != s.end (); ++ it)
		*it = (wchar_t)towlower (*it);
	while (!s.empty () && (s.back () == L' ' || s.back () == L'\t' ||
		s.back () == L'\r' || s.back () == L'\n'))
		s.pop_back ();
	return s;
}

static std::vector<std::wstring> SplitTimeoutTokens (const std::wstring &text)
{
	std::vector<std::wstring> tokens;
	std::wstring cur;
	for (size_t i = 0; i < text.size (); ++ i)
	{
		wchar_t c = text [i];
		if (iswspace (c))
		{
			if (!cur.empty ()) { tokens.push_back (cur); cur.clear (); }
		}
		else cur.push_back ((wchar_t)towlower (c));
	}
	if (!cur.empty ()) tokens.push_back (cur);
	return tokens;
}

static bool ParseTimeoutMs (const std::wstring &token, DWORD &timeoutMs)
{
	if (token.empty () || token.size () > 10) return false;
	unsigned long long value = 0;
	for (size_t i = 0; i < token.size (); ++ i)
	{
		wchar_t c = token [i];
		if (c < L'0' || c > L'9') return false;
		value = value * 10 + (unsigned long long)(c - L'0');
	}
	if (value < 1 || value > 0x7FFFFFFFULL) return false;
	timeoutMs = (DWORD)value;
	return true;
}

static std::wstring TimeoutExitModeName (bool unExit, bool unRefExit)
{
	if (unExit) return L"un-exit";
	if (unRefExit) return L"un-ref-exit";
	return L"none";
}

static std::wstring CommandRegisterTimeout (const std::wstring &normalizedCmd)
{
	std::vector<std::wstring> tokens = SplitTimeoutTokens (normalizedCmd);
	RegisterTimeoutRequest req;
	req.TimeoutMs = DEFAULT_REGISTER_TIMEOUT_MS;
	req.AddRef = false;
	req.UnExit = false;
	req.UnRefExit = false;
	bool haveTimeout = false;
	for (size_t i = 1; i < tokens.size (); ++ i)
	{
		std::wstring token = tokens [i];
		bool prefixed = !token.empty () && (token [0] == L'-' || token [0] == L'/');
		std::wstring option = prefixed ? token.substr (1) : token;
		if (option == L"add-ref") { req.AddRef = true; continue; }
		if (option == L"un-exit") { req.UnExit = true; continue; }
		if (option == L"un-ref-exit") { req.UnRefExit = true; continue; }
		if (prefixed) return L"TIMED_ERR code=invalid_argument value=" + token;
		DWORD parsed = 0;
		if (!haveTimeout && ParseTimeoutMs (token, parsed)) { req.TimeoutMs = parsed; haveTimeout = true; continue; }
		return L"TIMED_ERR code=invalid_argument value=" + token;
	}

	CreateScopedLock (g_hookLock);
	if (req.AddRef && g_countedTimeoutLeases.size () >= MAX_COUNTED_TIMEOUT_LEASES)
		return L"TIMED_ERR code=too_many_leases";
	if (!LoadHookDll ()) return L"TIMED_ERR code=load_failed";
	if (!g_pfnIsHookAlive || !g_pfnIsHookAlive ())
	{
		HRESULT hr = g_pfnInstallHook ();
		if (FAILED (hr)) return L"TIMED_ERR code=register_failed hresult=0x" + ToHex (hr);
		g_hookState = true;
	}

	DWORD now = GetTickCount ();
	std::wstringstream ss;
	if (req.AddRef)
	{
		++ g_hookRefCount;
		CountedTimeoutLease lease;
		lease.Id = ++ g_nextTimeoutLeaseId;
		lease.TimeoutMs = req.TimeoutMs;
		lease.DeadlineTick = now + req.TimeoutMs;
		lease.UnExit = req.UnExit;
		lease.UnRefExit = req.UnRefExit;
		g_countedTimeoutLeases.push_back (lease);
		ss << L"TIMED_OK mode=counted action=add-ref timeout_ms=" << req.TimeoutMs
			<< L" ref_count=" << g_hookRefCount << L" active_refs=" << g_countedTimeoutLeases.size ()
			<< L" lease_id=" << lease.Id << L" exit_mode=" << TimeoutExitModeName (req.UnExit, req.UnRefExit);
	}
	else
	{
		bool renewed = g_plainTimeoutActive;
		if (g_hookRefCount <= 0) g_hookRefCount = 1;
		g_plainTimeoutActive = true;
		g_plainTimeoutMs = req.TimeoutMs;
		g_plainTimeoutDeadline = now + req.TimeoutMs;
		g_plainTimeoutUnExit = req.UnExit;
		g_plainTimeoutUnRefExit = req.UnRefExit;
		ss << L"TIMED_OK mode=plain action=" << (renewed ? L"renew" : L"start") << L" timeout_ms=" << req.TimeoutMs
			<< L" ref_count=" << g_hookRefCount << L" active_refs=" << g_countedTimeoutLeases.size ()
			<< L" exit_mode=" << TimeoutExitModeName (req.UnExit, req.UnRefExit);
	}
	WakeTimeoutScheduler ();
	return ss.str ();
}

static std::wstring ProcessCommand (const std::wstring &rawCmd)
{
	std::wstring cmd = NormalizeCommand (rawCmd);
	if (cmd.size () >= 16 && cmd.compare (0, 16, L"register-timeout") == 0 && (cmd.size () == 16 || iswspace (cmd [16])))
		return CommandRegisterTimeout (cmd);
	if (cmd == L"register" || cmd == L"reg")                     return CommandRegister ();
	if (cmd == L"unregister" || cmd == L"unreg")                   return CommandUnregister ();
	if (cmd == L"unregister-exit" 
		|| cmd == L"unregex" 
		|| cmd == L"unregexit")                   return CommandUnregisterExit ();
	if (cmd == L"register-count"
		|| cmd == L"regcount"
		|| cmd == L"rreg"
		|| cmd == L"register-ref")                 return CommandRegisterCounted ();
	if (cmd == L"unregister-count"
		|| cmd == L"unregcount"
		|| cmd == L"runreg"
		|| cmd == L"rureg"
		|| cmd == L"unregister-ref")               return CommandUnregisterCounted ();
	if (cmd == L"unregister-count-exit"
		|| cmd == L"unregcountexit"
		|| cmd == L"runregexit"
		|| cmd == L"ruregex"
		|| cmd == L"unregister-ref-exit")               return CommandUnregisterCountedExit ();
	if (cmd == L"show")                         return CommandShow ();
	if (cmd == L"help")                         return CommandHelp ();
	if (cmd == L"clear")                        return CommandClear ();
	if (cmd == L"quiet")                        return CommandQuiet ();
	if (cmd == L"verbose")                      return CommandVerbose ();
	if (cmd == L"exit" || cmd == L"quit" || cmd == L"shutdown")
		return CommandExit ();
	return L"Unknown command: " + rawCmd + L"\r\n" + CommandHelp ();
}

static bool IsExitCommand (const std::wstring &rawCmd)
{
	std::wstring cmd = NormalizeCommand (rawCmd);
	return cmd == L"exit" || cmd == L"quit" || cmd == L"shutdown";
}

// ============================================================
// 管道 IPC：客户端
// ============================================================
static bool SendCommandToInstance (const std::wstring &cmd, std::wstring &outReply)
{
	HANDLE hPipe = INVALID_HANDLE_VALUE;
	for (int i = 0; i < 5; ++ i)
	{
		hPipe = CreateFileW (PIPE_NAME, GENERIC_READ | GENERIC_WRITE,
			0, NULL, OPEN_EXISTING, 0, NULL);
		if (hPipe != INVALID_HANDLE_VALUE) break;

		DWORD err = GetLastError ();
		if (err == ERROR_PIPE_BUSY)
		{
			if (!WaitNamedPipeW (PIPE_NAME, 1000))
				return false;
		}
		else
		{
			return false;
		}
	}
	if (hPipe == INVALID_HANDLE_VALUE) return false;

	DWORD mode = PIPE_READMODE_MESSAGE;
	SetNamedPipeHandleState (hPipe, &mode, NULL, NULL);

	DWORD written = 0;
	if (!WriteFile (hPipe, cmd.c_str (),
		(DWORD)(cmd.length () * sizeof (WCHAR)), &written, NULL))
	{
		CloseHandle (hPipe);
		return false;
	}

	WCHAR buf [PIPE_BUF_SIZE / sizeof (WCHAR)] = { 0 };
	DWORD read = 0;
	if (!ReadFile (hPipe, buf, sizeof (buf) - sizeof (WCHAR), &read, NULL))
	{
		CloseHandle (hPipe);
		return false;
	}
	buf [read / sizeof (WCHAR)] = L'\0';
	outReply = buf;

	CloseHandle (hPipe);
	return true;
}

// ============================================================
// 兼容 Windows XP：CancelIoEx 是 Vista 之后才提供的 API
// ============================================================
typedef BOOL (WINAPI *PFN_CancelIoEx) (HANDLE hFile, LPOVERLAPPED lpOverlapped);

// 运行时解析 CancelIoEx，不要在导入表里留下 Vista 及以上系统的入口点，
// 否则 Windows XP 的加载器会直接报“无法定位程序输入点”。
static PFN_CancelIoEx GetCancelIoExProc ()
{
	static PFN_CancelIoEx s_pfnCancelIoEx = NULL;
	static bool s_resolved = false;
	if (!s_resolved)
	{
		HMODULE hKernel32 = GetModuleHandleW (L"kernel32.dll");
		if (hKernel32)
			s_pfnCancelIoEx = (PFN_CancelIoEx)GetProcAddress (hKernel32, "CancelIoEx");
		s_resolved = true;
	}
	return s_pfnCancelIoEx;
}

// 取消句柄上挂起的重叠 IO。
// Windows XP / Server 2003 没有 CancelIoEx，退化为 CancelIo：此处挂起的
// ConnectNamedPipe 正是由本线程自己发起的，CancelIo 足以把它取消。
static void CancelPendingIo (HANDLE hFile, LPOVERLAPPED lpOverlapped)
{
	PFN_CancelIoEx pfnCancelIoEx = GetCancelIoExProc ();
	if (pfnCancelIoEx)
		pfnCancelIoEx (hFile, lpOverlapped);
	else
		::CancelIo (hFile);

	// 等取消真正完成再返回，避免 IO 仍挂起时就关闭句柄
	if (lpOverlapped && lpOverlapped->hEvent)
		WaitForSingleObject (lpOverlapped->hEvent, 1000);
}


// ============================================================
// 管道 IPC：服务器线程
// ============================================================
static DWORD WINAPI PipeServerThread (LPVOID)
{
	while (WaitForSingleObject (g_hStopEvent, 0) != WAIT_OBJECT_0)
	{
		HANDLE hPipe = CreateNamedPipeW (
			PIPE_NAME,
			PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
			PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
			1, PIPE_BUF_SIZE, PIPE_BUF_SIZE, 0, NULL);

		if (hPipe == INVALID_HANDLE_VALUE)
		{
			Sleep (500);
			continue;
		}

		OVERLAPPED ov = { 0 };
		ov.hEvent = CreateEventW (NULL, TRUE, FALSE, NULL);

		BOOL ok = ConnectNamedPipe (hPipe, &ov);
		DWORD err = GetLastError ();
		if (!ok && err == ERROR_IO_PENDING)
		{
			HANDLE handles [2] = { ov.hEvent, g_hStopEvent };
			DWORD w = WaitForMultipleObjects (2, handles, FALSE, INFINITE);
			if (w == WAIT_OBJECT_0 + 1)
			{
				CancelPendingIo (hPipe, &ov);
				CloseHandle (ov.hEvent);
				CloseHandle (hPipe);
				break;
			}
		}
		else if (!ok && err != ERROR_PIPE_CONNECTED)
		{
			CloseHandle (ov.hEvent);
			CloseHandle (hPipe);
			continue;
		}
		CloseHandle (ov.hEvent);

		WCHAR buf [PIPE_BUF_SIZE / sizeof (WCHAR)] = { 0 };
		DWORD read = 0;
		if (ReadFile (hPipe, buf, sizeof (buf) - sizeof (WCHAR), &read, NULL) && read > 0)
		{
			buf [read / sizeof (WCHAR)] = L'\0';
			std::wstring rawCmd = buf;

			std::wstring reply = ProcessCommand (rawCmd);
			if (!reply.empty ())
				Output (reply);

			// 先把回复发给对方，再决定是否退出，避免丢回复
			DWORD written = 0;
			WriteFile (hPipe, reply.c_str (),
				(DWORD)(reply.length () * sizeof (WCHAR)), &written, NULL);
			FlushFileBuffers (hPipe);

			if (IsExitCommand (rawCmd))
			{
				// 回复已送达，主线程会在 WaitForSingleObject 醒来并清理
				SetEvent (g_hStopEvent);
			}
		}

		DisconnectNamedPipe (hPipe);
		CloseHandle (hPipe);
	}
	return 0;
}

// ============================================================
// Ctrl+C 处理器
// ============================================================
static BOOL WINAPI ConsoleCtrlHandler (DWORD ctrlType)
{
	switch (ctrlType)
	{
		case CTRL_C_EVENT:
		case CTRL_BREAK_EVENT:
		case CTRL_CLOSE_EVENT:
		case CTRL_LOGOFF_EVENT:
		case CTRL_SHUTDOWN_EVENT:
			if (g_hStopEvent) SetEvent (g_hStopEvent);
			return TRUE;
	}
	return FALSE;
}

// ============================================================
// 主实例
// ============================================================
static int RunAsPrimary (const std::vector<std::wstring> &commands)
{
	g_hookLockInit = true;

	Output (L"NotifyHook injector started as PRIMARY instance (PID=" +
		CompatToWString (GetCurrentProcessId ()) + L")");

	// 加载 DLL 并检查当前状态
	LoadHookDll ();
	if (g_hDll && g_pfnIsHookAlive && g_pfnIsHookAlive ())
	{
		g_hookState = true;
		g_hookRefCount = 1;   // 保守假设：至少有一个旧引用，符合"已注册状态"
		Output (L"Hook is currently REGISTERED (assumed RefCount=1)");
	}
	if (g_hDll && g_pfnHookExists && g_pfnHookExists ())
	{
		g_hookState = true;
		Output (L"Hook is currently REGISTERED");
	}
	else
	{
		Output (L"Hook is currently NOT REGISTERED");
	}

	// 启动管道服务器线程
	g_hStopEvent = CreateEventW (NULL, TRUE, FALSE, NULL);
	if (!StartTimeoutScheduler ())
	{
		OutputError (L"Failed to start timeout scheduler");
		return 1;
	}
	g_hServerThread = CreateThread (NULL, 0, PipeServerThread, NULL, 0, NULL);
	if (!g_hServerThread)
	{
		OutputError (L"Failed to start pipe server thread");
		return 1;
	}

	g_hExplorerWatchThread = CreateThread (NULL, 0, ExplorerWatchThread, NULL, 0, NULL);
	if (!g_hExplorerWatchThread)
	{
		OutputError (L"Failed to start explorer watch thread");   // 非致命，继续
	}

	SetConsoleCtrlHandler (ConsoleCtrlHandler, TRUE);

	// 唯一实例启动时有参数，直接执行这些命令
	bool exitRequested = false;
	for (std::vector<std::wstring>::const_iterator it = commands.begin (); it != commands.end (); ++ it)
	{
		const std::wstring &c = *it;
		std::wstring reply = ProcessCommand (c);
		if (!reply.empty ())
			Output (reply);
		if (IsExitCommand (c))
		{
			exitRequested = true;
			break;
		}
	}

	if (!exitRequested)
		Output (L"Waiting for commands from other instances... Press Ctrl+C to exit.");

	// 阻塞等待停止事件
	WaitForSingleObject (g_hStopEvent, INFINITE);

	Output (L"Shutting down...");

	CleanupTimeoutScheduler ();

	if (g_hExplorerWatchThread)
	{
		WaitForSingleObject (g_hExplorerWatchThread, 3000);
		CloseHandle (g_hExplorerWatchThread);
		g_hExplorerWatchThread = NULL;
	}

	// 退出时取消注册
	if (g_hookState && g_pfnUninstallHook)
	{
		Output (L"Unregistering hook on exit...");
		HRESULT hr = g_pfnUninstallHook ();
		if (SUCCEEDED (hr))
			Output (L"Hook unregistered on exit. HRESULT=0x" + ToHex (hr));
		else
			Output (L"Failed to unregister hook on exit. HRESULT=0x" + ToHex (hr));
		g_hookState = false;
	}
	g_hookRefCount = 0;

	// 收尾
	SetEvent (g_hStopEvent);
	if (g_hServerThread)
	{
		WaitForSingleObject (g_hServerThread, 3000);
		CloseHandle (g_hServerThread);
		g_hServerThread = NULL;
	}
	if (g_hStopEvent) { CloseHandle (g_hStopEvent); g_hStopEvent = NULL; }
	if (g_hDll) { FreeLibrary (g_hDll);       g_hDll = NULL; }

	Output (L"Injector terminated.");

	if (g_hookLockInit) { g_hookLockInit = false; }

	return 0;
}

// ============================================================
// 辅助实例
// ============================================================
static int RunAsSecondary (const std::vector<std::wstring> &commands)
{
	Output (L"Another instance is already running. Forwarding request...");

	if (commands.empty ())
	{
		std::wstring reply;
		if (SendCommandToInstance (L"show", reply))
		{
			Output (L"--- Remote instance state ---");
			Output (reply);
			Output (L"-----------------------------");
		}
		else
		{
			OutputError (L"Failed to contact the running instance.");
		}
		return 0;
	}

	for (std::vector<std::wstring>::const_iterator it = commands.begin (); it != commands.end (); ++ it)
	{
		const std::wstring &c = *it;
		std::wstring reply;
		if (SendCommandToInstance (c, reply))
		{
			if (!reply.empty ())
				Output (reply);
		}
		else
		{
			OutputError (L"Failed to forward command: " + c);
		}
	}
	return 0;
}

// ============================================================
// 入口
// ============================================================
int wmain (int argc, wchar_t **argv)
{
	setlocale (LC_ALL, "");
	std::wcout.imbue (std::locale ("", LC_CTYPE));

	std::vector<std::wstring> commands;

	for (int i = 1; i < argc; ++ i)
	{
		std::wstring arg = argv [i];
		if (arg.empty ()) continue;
		if (arg [0] != L'/' && arg [0] != L'-') continue;

		std::wstring norm = NormalizeCommand (arg);
		if (norm.empty ()) continue;

		if (norm == L"register-timeout")
		{
			DWORD timeoutMs = DEFAULT_REGISTER_TIMEOUT_MS;
			bool timeoutValid = true;
			bool addRef = false;
			bool unExit = false;
			bool unRefExit = false;

			// Optional first non-option operand is the timeout in milliseconds.
			if (i + 1 < argc)
			{
				std::wstring candidate = argv [i + 1];
				bool negativeDigits = candidate.size () > 1 && candidate [0] == L'-';
				if (negativeDigits) for (size_t d = 1; d < candidate.size (); ++ d) if (candidate [d] < L'0' || candidate [d] > L'9') { negativeDigits = false; break; }
				if (!candidate.empty () && ((candidate [0] != L'-' && candidate [0] != L'/') || negativeDigits))
				{
					++ i;
					if (!ParseTimeoutMs (candidate, timeoutMs))
					{
						timeoutMs = 0;
						timeoutValid = false;
					}
				}
			}

			// Modifiers may follow in any order. Unknown options are handled by the normal parser.
			while (i + 1 < argc)
			{
				std::wstring next = argv [i + 1];
				if (next.empty ()) { ++ i; continue; }
				if (next [0] != L'-' && next [0] != L'/') break;
				std::wstring option = NormalizeCommand (next);
				if (option == L"add-ref") { addRef = true; ++ i; continue; }
				if (option == L"un-exit") { unExit = true; ++ i; continue; }
				if (option == L"un-ref-exit") { unRefExit = true; ++ i; continue; }
				break;
			}

			std::wstringstream wire;
			wire << L"register-timeout";
			if (!timeoutValid) wire << L" invalid-timeout";
			else
			{
				wire << L" " << timeoutMs;
				if (addRef) wire << L" add-ref";
				if (unExit) wire << L" un-exit";
				if (unRefExit) wire << L" un-ref-exit";
			}
			commands.push_back (wire.str ());
			continue;
		}

		commands.push_back (norm);
	}

	g_hMutex = CreateMutexW (NULL, FALSE, MUTEX_NAME);
	if (!g_hMutex)
	{
		OutputError (L"Failed to create mutex. err=" + CompatToWString (GetLastError ()));
		return 1;
	}
	bool isFirst = (GetLastError () != ERROR_ALREADY_EXISTS);

	int ret;
	if (isFirst)
		ret = RunAsPrimary (commands);
	else
		ret = RunAsSecondary (commands);

	if (g_hMutex) { CloseHandle (g_hMutex); g_hMutex = NULL; }
	return ret;
}