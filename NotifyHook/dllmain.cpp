// dllmain.cpp : 定义 DLL 应用程序的入口点。
#include "stdafx.h"
#include "NotifyHook.h"

#define HMODULE_MODE_DLL2

#include "module.h"
#include "encoding.h"
#include "clrstr.h"
#include "utilities.h"
#include "pipe.h"
#include "shlapin.h"
#include "debug.h"
#include "debugni.h"

#define UNREG_SUBCLASSMSGSTR L"SidebarNotificationProcessSubClass"

#pragma data_seg(".SIDEBARNOTIFYHOOKSHARE")
HHOOK g_hHook = nullptr;
HWND g_hWndTray = nullptr;
bool g_bHasSubclass = false;
UINT g_uUnregSubclassMsg = 0;
#pragma data_seg()
#pragma comment(linker, "/section:.SIDEBARNOTIFYHOOKSHARE,rws")

// Shell32 会在发送 WM_COPYDATA 前把调用者的 NOTIFYICONDATA 规范化。
// 帧布局：[签名 0x34753423][dwMessage][规范化对象]，pNidRaw 指向规范化对象。
// 规范化对象固定使用 x86 Unicode 字段偏移：XP 为 V3（0x3B8），Vista 及以上为 V4（0x3BC）。
namespace
{
	const DWORD NOTIFY_SIGNATURE = 0x34753423;
	const DWORD CANONICAL_NOTIFY_MIN_SIZE = 0x3B8;
	const DWORD CANONICAL_NOTIFY_V4_SIZE = 0x3BC;
	const DWORD CANONICAL_NOTIFY_MAX_SIZE = 4096;
	const size_t OFF_NOTIFY_HWND = 0x04;
	const size_t OFF_NOTIFY_UID = 0x08;
	const size_t OFF_NOTIFY_FLAGS = 0x0C;
	const size_t OFF_NOTIFY_CALLBACK = 0x10;
	const size_t OFF_NOTIFY_HICON = 0x14;
	const size_t OFF_NOTIFY_TIP = 0x18;
	const size_t OFF_NOTIFY_STATE = 0x118;
	const size_t OFF_NOTIFY_STATE_MASK = 0x11C;
	const size_t OFF_NOTIFY_INFO = 0x120;
	const size_t OFF_NOTIFY_TIMEOUT_VERSION = 0x320;
	const size_t OFF_NOTIFY_INFO_TITLE = 0x324;
	const size_t OFF_NOTIFY_INFO_FLAGS = 0x3A4;
	const size_t OFF_NOTIFY_GUID = 0x3A8;
	const size_t MAX_NOTIFY_TIP_CHARS = 128;
	const size_t MAX_NOTIFY_INFO_CHARS = 256;
	const size_t MAX_NOTIFY_TITLE_CHARS = 64;
}
bool IsCanonicalNotifyIconDataSize (DWORD cbSize)
{
	return cbSize == CANONICAL_NOTIFY_MIN_SIZE || (cbSize >= CANONICAL_NOTIFY_V4_SIZE && cbSize <= CANONICAL_NOTIFY_MAX_SIZE);
}
template <typename T>
static T ReadNotifyField (const BYTE *pData, size_t offset, size_t cbData)
{
	T value = T ();
	if (pData && offset <= cbData && sizeof (T) <= cbData - offset)
		memcpy (&value, pData + offset, sizeof (T));
	return value;
}
static std::wstring ReadNotifyWString (const BYTE *pData, size_t offset, size_t maxChars, size_t cbData)
{
	std::wstring out;
	if (!pData || offset >= cbData) return out;
	const size_t availableChars = (cbData - offset) / sizeof (WCHAR);
	const size_t limit = maxChars < availableChars ? maxChars : availableChars;
	const WCHAR *p = (const WCHAR *)(pData + offset);
	size_t len = 0;
	while (len < limit && p [len] != L'\0') ++ len;
	if (len > 0) out.assign (p, len);
	return out;
}
// 从 WM_COPYDATA 中的规范化对象构造 STRAYICONDATA。
PSTRAYICONDATA BuildCommonNotifyData (DWORD dwMessage, const BYTE *pNidRaw, DWORD cbSize)
{
	if (!pNidRaw || !IsCanonicalNotifyIconDataSize (cbSize)) return nullptr;
	const UINT hWndValue = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_HWND, cbSize);
	const UINT uID = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_UID, cbSize);
	const UINT uFlags = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_FLAGS, cbSize);
	const UINT uCallback = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_CALLBACK, cbSize);
	const UINT hIconValue = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_HICON, cbSize);
	const HWND hWnd = (HWND)(UINT_PTR)hWndValue;
	const HICON hIcon = (HICON)(UINT_PTR)hIconValue;
	const DWORD dwState = ReadNotifyField <DWORD> (pNidRaw, OFF_NOTIFY_STATE, cbSize);
	const DWORD dwStateMask = ReadNotifyField <DWORD> (pNidRaw, OFF_NOTIFY_STATE_MASK, cbSize);
	const DWORD dwInfoFlags = ReadNotifyField <DWORD> (pNidRaw, OFF_NOTIFY_INFO_FLAGS, cbSize);
	const GUID guidItem = ReadNotifyField <GUID> (pNidRaw, OFF_NOTIFY_GUID, cbSize);
	const UINT timeoutOrVersion = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_TIMEOUT_VERSION, cbSize);
	const bool isSetVersion = dwMessage == NIM_SETVERSION;
	const UINT uTimeout = isSetVersion ? 0 : timeoutOrVersion;
	const UINT uVersion = isSetVersion ? timeoutOrVersion : 0;
	const std::wstring tip = ReadNotifyWString (pNidRaw, OFF_NOTIFY_TIP, MAX_NOTIFY_TIP_CHARS, cbSize);
	const std::wstring info = ReadNotifyWString (pNidRaw, OFF_NOTIFY_INFO, MAX_NOTIFY_INFO_CHARS, cbSize);
	const std::wstring infoTitle = ReadNotifyWString (pNidRaw, OFF_NOTIFY_INFO_TITLE, MAX_NOTIFY_TITLE_CHARS, cbSize);
	size_t totallen = offsetof (STRAYICONDATA, bBuffer) +
		sizeof (HWND) + sizeof (UINT) * 3 +
		sizeof (HICON) + sizeof (DWORD) * 2 +
		sizeof (UINT) * 2 + sizeof (DWORD) +
		sizeof (GUID);
	totallen += (tip.length () + info.length () + infoTitle.length () + 3) * sizeof (WCHAR);
	totallen += cbSize;
	auto ptid = (PSTRAYICONDATA)malloc (totallen);
	if (!ptid) return nullptr;
	ZeroMemory (ptid, totallen);
	ptid->dwSize = (DWORD)totallen;
	ptid->llTimeStampUtc = GetUtcTimestampSec ();
	ptid->bHWndSizeOf = sizeof (HWND);
	ptid->bUIntSizeOf = sizeof (UINT);
	ptid->bHIconSizeOf = sizeof (HICON);
	ptid->bNone = 'T';
	ptid->dwMessage = dwMessage;
	auto headptr = (BYTE *)&ptid->bBuffer;
	*(HWND *)headptr = hWnd;             headptr += sizeof (HWND);
	((UINT *)headptr) [0] = uID;
	((UINT *)headptr) [1] = uFlags;
	((UINT *)headptr) [2] = uCallback;   headptr += sizeof (UINT) * 3;
	*(HICON *)headptr = hIcon;           headptr += sizeof (HICON);
	((DWORD *)headptr) [0] = dwState;
	((DWORD *)headptr) [1] = dwStateMask; headptr += sizeof (DWORD) * 2;
	((UINT *)headptr) [0] = uTimeout;
	((UINT *)headptr) [1] = uVersion;    headptr += sizeof (UINT) * 2;
	*(DWORD *)headptr = dwInfoFlags;     headptr += sizeof (DWORD);
	*(GUID *)headptr = guidItem;         headptr += sizeof (GUID);
	auto wstrheader = (WCHAR *)headptr;
	wcscpy (wstrheader, tip.c_str ());       wstrheader += tip.length () + 1;
	wcscpy (wstrheader, info.c_str ());      wstrheader += info.length () + 1;
	wcscpy (wstrheader, infoTitle.c_str ());
	wstrheader += infoTitle.length () + 1;
	memcpy ((BYTE *)wstrheader, pNidRaw, cbSize);
	return ptid;
}
void DestroyCommonNotifyData (PSTRAYICONDATA lpData) { if (lpData) free (lpData); }
void DebugOutputNotifyDataInfo (PSTRAYICONDATA lpData)
{
	if (!lpData)
	{
		DebugOutputString (L"[NotifyData] <null>");
		return;
	}

	// 基本大小校验，防止越界
	if (lpData->dwSize < offsetof (STRAYICONDATA, bBuffer) + 4)
	{
		DebugOutputString (L"[NotifyData] <invalid size>");
		return;
	}

	const BYTE *p = (const BYTE *)&lpData->bBuffer;
	const BYTE *pEnd = (const BYTE *)lpData + lpData->dwSize;

	// 辅助：确保剩余字节足够
	auto ensure = [&] (size_t need) -> bool {
		return (size_t)(pEnd - p) >= need;
	};

	// ---- hWnd ----
	if (!ensure (lpData->bHWndSizeOf)) { DebugOutputString (L"[NotifyData] <truncated hWnd>"); return; }
	HWND hWnd = *(const HWND *)p;
	p += lpData->bHWndSizeOf;

	// ---- uID / uFlags / uCallbackMessage ----
	if (!ensure (lpData->bUIntSizeOf * 3)) { DebugOutputString (L"[NotifyData] <truncated UINTs>"); return; }
	UINT uID = ((const UINT *)p) [0];
	UINT uFlags = ((const UINT *)p) [1];
	UINT uCallbackMessage = ((const UINT *)p) [2];
	p += lpData->bUIntSizeOf * 3;

	// ---- hIcon ----
	if (!ensure (lpData->bHIconSizeOf)) { DebugOutputString (L"[NotifyData] <truncated hIcon>"); return; }
	HICON hIcon = *(const HICON *)p;
	p += lpData->bHIconSizeOf;

	// ---- dwState / dwStateMask ----
	if (!ensure (sizeof (DWORD) * 2)) { DebugOutputString (L"[NotifyData] <truncated DWORDs>"); return; }
	DWORD dwState = ((const DWORD *)p) [0];
	DWORD dwStateMask = ((const DWORD *)p) [1];
	p += sizeof (DWORD) * 2;

	// ---- uTimeout / uVersion ----
	if (!ensure (lpData->bUIntSizeOf * 2)) { DebugOutputString (L"[NotifyData] <truncated timeout>"); return; }
	UINT uTimeout = ((const UINT *)p) [0];
	UINT uVersion = ((const UINT *)p) [1];
	p += lpData->bUIntSizeOf * 2;

	// ---- dwInfoFlags ----
	if (!ensure (sizeof (DWORD))) { DebugOutputString (L"[NotifyData] <truncated infoFlags>"); return; }
	DWORD dwInfoFlags = *(const DWORD *)p;
	p += sizeof (DWORD);

	// ---- guidItem ----
	if (!ensure (sizeof (GUID))) { DebugOutputString (L"[NotifyData] <truncated guid>"); return; }
	GUID guidItem = *(const GUID *)p;
	p += sizeof (GUID);

	// ---- 字符串区域 ----
	// 安全读取以 null 结尾的宽字符串，并返回读取后的指针
	auto readWStr = [&] (LPCWSTR &outStr) -> bool {
		if ((size_t)(pEnd - p) < sizeof (WCHAR)) return false;
		const WCHAR *start = (const WCHAR *)p;
		const WCHAR *end = (const WCHAR *)pEnd;
		const WCHAR *q = start;
		while (q < end && *q != L'\0') ++ q;
		if (q >= end) return false; // 未找到结尾
		outStr = start;
		p = (const BYTE *)(q + 1);
		return true;
	};

	LPCWSTR szTip = L"";
	LPCWSTR szInfo = L"";
	LPCWSTR szInfoTitle = L"";
	if (!readWStr (szTip)) { DebugOutputString (L"[NotifyData] <truncated tip>"); return; }
	if (!readWStr (szInfo)) { DebugOutputString (L"[NotifyData] <truncated info>"); return; }
	if (!readWStr (szInfoTitle)) { DebugOutputString (L"[NotifyData] <truncated infoTitle>"); return; }

	// ---- 输出 ----
	WCHAR buf [2048] = { 0 };
	swprintf_s (buf, _countof (buf),
		L"[NotifyData] "
		L"size=%u ts=%lld msg=0x%08X "
		L"hwnd=0x%p uid=%u flags=0x%08X(%s) cbMsg=0x%08X "
		L"hIcon=0x%p state=0x%08X stateMask=0x%08X "
		L"timeout=%u version=%u infoFlags=0x%08X(%s) "
		L"guid={%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X} "
		L"tip={%s} info={%s} infoTitle={%s}",
		lpData->dwSize, lpData->llTimeStampUtc, lpData->dwMessage,
		(void *)hWnd, uID, uFlags, DbgNifName (uFlags), uCallbackMessage,
		(void *)hIcon, dwState, dwStateMask,
		uTimeout, uVersion, dwInfoFlags, DbgNiifName (dwInfoFlags),
		guidItem.Data1, guidItem.Data2, guidItem.Data3,
		guidItem.Data4 [0], guidItem.Data4 [1], guidItem.Data4 [2], guidItem.Data4 [3],
		guidItem.Data4 [4], guidItem.Data4 [5], guidItem.Data4 [6], guidItem.Data4 [7],
		DbgSafeStr (szTip).c_str (), DbgSafeStr (szInfo).c_str (), DbgSafeStr (szInfoTitle).c_str ());
	DebugOutputString (buf);
}
void DebugOutputBytes (const void *data, size_t size)
{
	if (!data && size != 0)
	{
		DebugOutputString (L"(null)");
		return;
	}
	if (size == 0)
	{
		DebugOutputString (L"{}");
		return;
	}
	const BYTE *p = (const BYTE *)data;
	const LPCWSTR HEX = L"0123456789ABCDEF";
	const size_t BATCH = 512;
	std::wstring line;
	line.reserve (BATCH * 3 + 2);
	for (size_t i = 0; i < size; ++ i)
	{
		if (i % BATCH == 0)
		{
			if (i != 0)
			{
				DebugOutputString (line.c_str ());
			}
			line.clear ();
			line.push_back (L'{');
		}
		else
		{
			line.push_back (L' ');
		}
		line.push_back (HEX [(p [i] >> 4) & 0x0F]);
		line.push_back (HEX [p [i] & 0x0F]);
	}
	line.push_back (L'}');
	DebugOutputString (line.c_str ());
}
LRESULT CALLBACK SubclassWndProc (HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR)
{
	if (hwnd == g_hWndTray && msg == WM_COPYDATA)
	{
		const COPYDATASTRUCT *cds = reinterpret_cast <const COPYDATASTRUCT *> (lParam);
		if (cds && cds->dwData == 1 && cds->lpData && cds->cbData >= sizeof (DWORD) * 2)
		{
			const BYTE *base = (const BYTE *)cds->lpData;
			const DWORD signature = *(const DWORD *)base;
			if (signature == NOTIFY_SIGNATURE)
			{
				const DWORD dwMessage = *(const DWORD *)(base + sizeof (DWORD));
				const BYTE *pNid = base + sizeof (DWORD) * 2;
				if (cds->cbData - sizeof (DWORD) * 2 >= sizeof (DWORD))
				{
					const DWORD cbSize = *(const DWORD *)pNid;
					if (IsCanonicalNotifyIconDataSize (cbSize) && cbSize <= cds->cbData - sizeof (DWORD) * 2)
					{
						const UINT uFlags = ReadNotifyField <UINT> (pNid, OFF_NOTIFY_FLAGS, cbSize);
						if (uFlags & NIF_INFO)
						{
							PSTRAYICONDATA data = BuildCommonNotifyData (dwMessage, pNid, cbSize);
							if (data) SendPipeData (data, data->dwSize);
							DestroyCommonNotifyData (data);
							*(UINT *)((BYTE *)pNid + OFF_NOTIFY_FLAGS) &= ~NIF_INFO;
						}
					}
				}
			}
		}
	}
	return DefSubclassProc (hwnd, msg, wParam, lParam);
}
LRESULT CALLBACK CallWndProc (INT iCode, WPARAM wParam, LPARAM lParam)
{
	auto cpw = reinterpret_cast <CWPSTRUCT *> (lParam);
	if (iCode >= 0 && cpw && cpw->hwnd == g_hWndTray)
	{
		if (cpw->message == g_uUnregSubclassMsg)
		{
			if (g_bHasSubclass)
			{
				g_bHasSubclass = RemoveWindowSubclass (g_hWndTray, SubclassWndProc, 1);
			}
		}
		else if (!g_bHasSubclass)
		{
			g_bHasSubclass = SetWindowSubclass (g_hWndTray, SubclassWndProc, 1, NULL);
		}
	}
	return CallNextHookEx (g_hHook, iCode, wParam, lParam);
}
HRESULT NhInstallHook ()
{
	DebugOutputString ("[NhInstallHook] Entered");
	auto newTrayWnd = FindWindowW (L"Shell_TrayWnd", nullptr);
	if (newTrayWnd != g_hWndTray)
	{
		g_hWndTray = newTrayWnd;
		g_hHook = nullptr;
	}
	if (g_hHook) return S_OK;
	if (!g_hWndTray) return HRESULT_FROM_WIN32 (ERROR_INVALID_WINDOW_HANDLE);
	DWORD dwProcessId = 0;
	auto dwThreadId = GetWindowThreadProcessId (g_hWndTray, &dwProcessId);
	HANDLE hCurrentProcess = GetCurrentProcess ();
	HANDLE hTrayProcess = OpenProcess (PROCESS_QUERY_INFORMATION, FALSE, dwProcessId);
	if (hTrayProcess)
	{
		bool bCurrentIs64 = IsProcess64Bit (hCurrentProcess);
		bool bTrayIs64 = IsProcess64Bit (hTrayProcess);
		CloseHandle (hTrayProcess);
		if (bCurrentIs64 != bTrayIs64)
		{
			return HRESULT_FROM_WIN32 (ERROR_BAD_EXE_FORMAT);
		}
	}
	g_uUnregSubclassMsg = RegisterWindowMessageW (UNREG_SUBCLASSMSGSTR);
	g_hHook = SetWindowsHookExW (WH_CALLWNDPROC, &CallWndProc, DEFAULT_HMODULE, dwThreadId);
	if (!g_hHook) return HRESULT_FROM_WIN32 (GetLastError ());
	DebugOutputString ("[NhInstallHook] Succeeded!");
	return S_OK;
}
HRESULT NhUninstallHook ()
{
	DebugOutputString ("[NhInstallHook] NhUninstallHook");
	if (!g_hHook) return S_OK;
	auto newTrayWnd = FindWindowW (L"Shell_TrayWnd", nullptr);
	if (g_hWndTray != newTrayWnd)
	{
		g_hHook = nullptr;
		return S_OK;
	}
	SendMessageW (g_hWndTray, g_uUnregSubclassMsg, 0, 0);
	g_uUnregSubclassMsg = 0;
	auto bResult = UnhookWindowsHookEx (g_hHook);
	if (bResult)
	{
		g_hHook = nullptr;
		return S_OK;
	}
	DebugOutputString ("[NhInstallHook] Failed!");
	return HRESULT_FROM_WIN32 (GetLastError ());
}
BOOL NhHookExists () { return g_hHook != nullptr; }
void NhForceReset ()
{
	g_hHook = nullptr;
	g_hWndTray = nullptr;
	g_bHasSubclass = false;
	g_uUnregSubclassMsg = 0;
	DebugOutputString ("[NhForceReset] Hook state forcibly reset");
}
BOOL NhIsHookAlive ()
{
	if (!g_hHook) return false;
	auto newTrayWnd = FindWindowW (L"Shell_TrayWnd", nullptr);
	if (g_hWndTray != newTrayWnd) return false;
	if (!newTrayWnd) return false;
	return true;
}

BOOL APIENTRY DllMain( HMODULE hModule,
                       DWORD  ul_reason_for_call,
                       LPVOID lpReserved
					 )
{
	switch (ul_reason_for_call)
	{
	case DLL_PROCESS_ATTACH:
		DisableThreadLibraryCalls (hModule);
		PipeWriterInitialize ();
		break;
	case DLL_PROCESS_DETACH:
		PipeWriterShutdown (lpReserved != NULL);
		break;
	}
	return TRUE;
}

