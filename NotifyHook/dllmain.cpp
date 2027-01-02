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
#include <objbase.h>
#include <gdiplus.h>
#include <vector>
// GDI+ renders a fallback HICON (including its mask) to a process-independent PNG.
// PSAPI resolves the sending process executable so its original multi-resolution icon can be cached.
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "psapi.lib")
// PSAPI header conflicts with the precompiled GDI+ headers in this XP toolchain; declare the one import used.
extern "C" __declspec (dllimport) DWORD WINAPI GetModuleFileNameExW (HANDLE hProcess, HMODULE hModule, LPWSTR lpFilename, DWORD nSize);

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
	// Optional icon extension appended after the normalized object. It carries rendered pixels
	// only: HICON values are process-local and must never be treated as cross-process handles.
	const size_t OFF_NOTIFY_HBALLOON_ICON_V4 = 0x3B8;
	const BYTE NOTIFY_PAYLOAD_ICON_PNG = 'I';
	const BYTE NOTIFY_PAYLOAD_ICON_ICO = 'C';
	const DWORD NOTIFY_ICON_PAYLOAD_MAGIC = 0x31494253; // "SBI1"
	const size_t MAX_NOTIFY_ICON_PNG_SIZE = 256 * 1024;
	const size_t MAX_NOTIFY_ICON_PAYLOAD_SIZE = 512 * 1024;
	// Tray icons registered by NIF_ICON calls, keyed like the Shell keys a tray icon (hWnd + uID).
	// The HICON is observed in the tray process and only rendered to PNG when a balloon arrives.
	const size_t MAX_TRAY_ICON_CACHE_ENTRIES = 128;
	struct TRAY_ICON_CACHE_ENTRY
	{
		HWND hWnd;
		UINT uID;
		HICON hIcon;
		std::vector <BYTE> icoData;
		std::vector <BYTE> pngData;
		bool payloadResolved;
	};
	std::vector <TRAY_ICON_CACHE_ENTRY> g_trayIcons;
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
// Remembers the persistent tray icon while the application adds, updates, or deletes it.
// A WinForms NotifyIcon sets this icon through NIM_ADD/NIM_MODIFY (NIF_ICON), then sends a
// separate balloon call whose own hIcon/hBalloonIcon members are zero.
static void RememberTrayIcon (DWORD dwMessage, const BYTE *pNidRaw, DWORD cbSize)
{
	if (dwMessage != NIM_ADD && dwMessage != NIM_MODIFY && dwMessage != NIM_DELETE) return;
	const UINT hWndValue = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_HWND, cbSize);
	const UINT uID = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_UID, cbSize);
	const HWND hWnd = (HWND)(UINT_PTR)hWndValue;
	if (dwMessage == NIM_DELETE)
	{
		for (size_t i = 0; i < g_trayIcons.size ();)
		{
			if (g_trayIcons [i].hWnd == hWnd && g_trayIcons [i].uID == uID) g_trayIcons.erase (g_trayIcons.begin () + i);
			else ++ i;
		}
		return;
	}
	const UINT uFlags = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_FLAGS, cbSize);
	if (!(uFlags & NIF_ICON)) return;
	const UINT hIconValue = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_HICON, cbSize);
	if (!hIconValue) return;
	const HICON hIcon = (HICON)(UINT_PTR)hIconValue;
	for (size_t i = 0; i < g_trayIcons.size (); ++ i)
	{
		if (g_trayIcons [i].hWnd == hWnd && g_trayIcons [i].uID == uID)
		{
			if (g_trayIcons [i].hIcon != hIcon)
			{
				g_trayIcons [i].hIcon = hIcon;
				g_trayIcons [i].icoData.clear ();
				g_trayIcons [i].pngData.clear ();
				g_trayIcons [i].payloadResolved = false;
			}
			return;
		}
	}
	if (g_trayIcons.size () >= MAX_TRAY_ICON_CACHE_ENTRIES) g_trayIcons.erase (g_trayIcons.begin ());
	TRAY_ICON_CACHE_ENTRY entry = { hWnd, uID, hIcon, std::vector <BYTE> (), std::vector <BYTE> (), false };
	g_trayIcons.push_back (entry);
}

static TRAY_ICON_CACHE_ENTRY *FindTrayIcon (HWND hWnd, UINT uID)
{
	for (size_t i = g_trayIcons.size (); i > 0; -- i)
	{
		TRAY_ICON_CACHE_ENTRY &entry = g_trayIcons [i - 1];
		if (entry.hWnd == hWnd && entry.uID == uID) return &entry;
	}
	return nullptr;
}

// Converts one HICON to a PNG using GDI+. GetIconInfo validates the handle first; a foreign
// or invalid handle simply yields no payload so callers can use a standard icon instead.
static bool EncodeNotifyIconToPng (HICON hIcon, std::vector <BYTE> &png)
{
	png.clear ();
	if (!hIcon) return false;
	ICONINFO iconInfo = {};
	if (!GetIconInfo (hIcon, &iconInfo)) return false;
	if (iconInfo.hbmColor) DeleteObject (iconInfo.hbmColor);
	if (iconInfo.hbmMask) DeleteObject (iconInfo.hbmMask);

	Gdiplus::GdiplusStartupInput startupInput;
	ULONG_PTR startupToken = 0;
	if (Gdiplus::GdiplusStartup (&startupToken, &startupInput, nullptr) != Gdiplus::Ok) return false;
	bool ok = false;
	Gdiplus::Bitmap *bitmap = nullptr;
	IStream *stream = nullptr;
	if (SUCCEEDED (CreateStreamOnHGlobal (nullptr, TRUE, &stream)) && stream)
	{
		bitmap = Gdiplus::Bitmap::FromHICON (hIcon);
		if (bitmap && bitmap->GetLastStatus () == Gdiplus::Ok)
		{
			static const CLSID pngEncoder = { 0x557cf406, 0x1a04, 0x11d3, { 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };
			if (bitmap->Save (stream, &pngEncoder, nullptr) == Gdiplus::Ok)
			{
				STATSTG stat = {};
				if (SUCCEEDED (stream->Stat (&stat, STATFLAG_NONAME)) && stat.cbSize.HighPart == 0 &&
					stat.cbSize.LowPart > 0 && stat.cbSize.LowPart <= MAX_NOTIFY_ICON_PNG_SIZE)
				{
					HGLOBAL hGlobal = nullptr;
					if (SUCCEEDED (GetHGlobalFromStream (stream, &hGlobal)) && hGlobal)
					{
						const void *pData = GlobalLock (hGlobal);
						if (pData)
						{
							png.assign ((const BYTE *)pData, (const BYTE *)pData + stat.cbSize.LowPart);
							ok = true;
							GlobalUnlock (hGlobal);
						}
					}
				}
			}
		}
	}
	if (bitmap) delete bitmap;
	if (stream) stream->Release ();
	Gdiplus::GdiplusShutdown (startupToken);
	return ok;
}

// ---- Original multi-resolution ICO extraction -------------------------------------------------
// An HICON is already reduced to one image. To keep the application's original icon intact, read
// the RT_GROUP_ICON/RT_ICON resources from the sending process executable and accept the group only
// when one of its frames renders pixel-for-pixel like the tray HICON. If it does not match, the caller
// falls back to rendering that HICON as PNG.
static WORD ReadLittleUInt16 (const BYTE *p) { WORD v = 0; memcpy (&v, p, sizeof (v)); return v; }
static DWORD ReadLittleUInt32 (const BYTE *p) { DWORD v = 0; memcpy (&v, p, sizeof (v)); return v; }
static DWORD ReadBigUInt32 (const BYTE *p) { return ((DWORD)p [0] << 24) | ((DWORD)p [1] << 16) | ((DWORD)p [2] << 8) | (DWORD)p [3]; }

static BOOL CALLBACK CollectNumericIconGroups (HMODULE, LPCWSTR, LPWSTR lpName, LONG_PTR lParam)
{
	if (IS_INTRESOURCE (lpName)) reinterpret_cast <std::vector <WORD> *> (lParam)->push_back ((WORD)(UINT_PTR)lpName);
	return TRUE;
}

static LPCWSTR IconResourceName (WORD id) { return reinterpret_cast <LPCWSTR> ((UINT_PTR)id); }

static bool BuildIcoFromGroup (HMODULE module, WORD groupId, std::vector <BYTE> &ico)
{
	HRSRC groupResource = FindResourceW (module, IconResourceName (groupId), RT_GROUP_ICON);
	if (!groupResource) return false;
	DWORD groupSize = SizeofResource (module, groupResource);
	const BYTE *group = (const BYTE *)LockResource (LoadResource (module, groupResource));
	if (!group || groupSize < 6) return false;
	const WORD count = ReadLittleUInt16 (group + 4);
	if (count == 0 || groupSize < 6 + (DWORD)count * 14) return false;
	if (6 + (size_t)count * 16 > MAX_NOTIFY_ICON_PAYLOAD_SIZE) return false;

	struct IcoPart
	{
		BYTE width, height, colors, reserved;
		WORD planes, bits;
		DWORD size;
		const BYTE *data;
	};
	std::vector <IcoPart> parts;
	size_t total = 6 + (size_t)count * 16;
	for (WORD i = 0; i < count; ++ i)
	{
		const BYTE *entry = group + 6 + (size_t)i * 14;
		IcoPart part = {};
		part.width = entry [0]; part.height = entry [1]; part.colors = entry [2]; part.reserved = entry [3];
		part.planes = ReadLittleUInt16 (entry + 4); part.bits = ReadLittleUInt16 (entry + 6);
		const WORD iconId = ReadLittleUInt16 (entry + 12);
		HRSRC iconResource = FindResourceW (module, IconResourceName (iconId), RT_ICON);
		if (!iconResource) return false;
		part.size = SizeofResource (module, iconResource);
		part.data = (const BYTE *)LockResource (LoadResource (module, iconResource));
		if (!part.data || part.size == 0 || total + part.size > MAX_NOTIFY_ICON_PAYLOAD_SIZE) return false;
		total += part.size;
		parts.push_back (part);
	}

	ico.assign (total, 0);
	ico [2] = 1; ico [4] = (BYTE)(count & 0xFF); ico [5] = (BYTE)(count >> 8);
	size_t offset = 6 + (size_t)count * 16;
	for (WORD i = 0; i < count; ++ i)
	{
		BYTE *entry = &ico [6 + (size_t)i * 16];
		const IcoPart &part = parts [i];
		entry [0] = part.width; entry [1] = part.height; entry [2] = part.colors; entry [3] = part.reserved;
		memcpy (entry + 4, &part.planes, sizeof (WORD)); memcpy (entry + 6, &part.bits, sizeof (WORD));
		memcpy (entry + 8, &part.size, sizeof (DWORD));
		const DWORD dataOffset = (DWORD)offset;
		memcpy (entry + 12, &dataOffset, sizeof (DWORD));
		memcpy (&ico [offset], part.data, part.size);
		offset += part.size;
	}
	return true;
}

static bool TryGetOriginalIconFromProcess (HWND ownerWindow, HICON trayIcon, std::vector <BYTE> &ico)
{
	ico.clear ();
	if (!ownerWindow) return false;
	// When a usable tray HICON is available, it selects the matching exe icon group by pixels.
	// On Windows XP the hook may not observe the earlier NIM_ADD/NIF_ICON at all, or the sender HICON
	// may not be usable here. In that case fall back to the executable's primary icon group.
	bool haveReference = false;
	DWORD wantedWidth = 0, wantedHeight = 0;
	std::vector <BYTE> referencePng;
	if (trayIcon && EncodeNotifyIconToPng (trayIcon, referencePng) && referencePng.size () >= 24 &&
		referencePng [0] == 0x89 && referencePng [1] == 0x50 && referencePng [2] == 0x4E && referencePng [3] == 0x47)
	{
		wantedWidth = ReadBigUInt32 (&referencePng [16]);
		wantedHeight = ReadBigUInt32 (&referencePng [20]);
		haveReference = wantedWidth > 0 && wantedWidth <= 256 && wantedHeight > 0 && wantedHeight <= 256;
	}

	DWORD processId = 0;
	GetWindowThreadProcessId (ownerWindow, &processId);
	if (!processId) return false;
	HANDLE process = OpenProcess (PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, processId);
	if (!process) return false;
	WCHAR path [1024] = {};
	DWORD pathLength = GetModuleFileNameExW (process, nullptr, path, _countof (path));
	CloseHandle (process);
	if (pathLength == 0 || pathLength >= _countof (path)) return false;

	HMODULE module = LoadLibraryExW (path, nullptr, LOAD_LIBRARY_AS_DATAFILE);
	if (!module) return false;
	bool found = false;
	std::vector <WORD> groups;
	EnumResourceNamesW (module, RT_GROUP_ICON, CollectNumericIconGroups, (LONG_PTR)&groups);
	for (size_t i = 1; i < groups.size (); ++ i)
	{
		WORD value = groups [i];
		size_t j = i;
		while (j > 0 && groups [j - 1] > value) { groups [j] = groups [j - 1]; -- j; }
		groups [j] = value;
	}
	if (!haveReference)
	{
		// Prefer the conventional application icon resource ID, otherwise use the lowest icon group.
		for (size_t i = 0; i < groups.size (); ++ i)
		{
			if (groups [i] == 32512) { WORD v = groups [i]; groups.erase (groups.begin () + i); groups.insert (groups.begin (), v); break; }
		}
	}
	for (size_t g = 0; g < groups.size () && !found; ++ g)
	{
		HRSRC groupResource = FindResourceW (module, IconResourceName (groups [g]), RT_GROUP_ICON);
		if (!groupResource) continue;
		DWORD groupSize = SizeofResource (module, groupResource);
		const BYTE *group = (const BYTE *)LockResource (LoadResource (module, groupResource));
		if (!group || groupSize < 6) continue;
		const WORD count = ReadLittleUInt16 (group + 4);
		if (count == 0 || groupSize < 6 + (DWORD)count * 14) continue;
		bool groupMatches = !haveReference;
		for (WORD i = 0; i < count && !groupMatches; ++ i)
		{
			const BYTE *entry = group + 6 + (size_t)i * 14;
			const DWORD frameWidth = entry [0] == 0 ? 256 : entry [0];
			const DWORD frameHeight = entry [1] == 0 ? 256 : entry [1];
			if (frameWidth != wantedWidth || frameHeight != wantedHeight) continue;
			const WORD iconId = ReadLittleUInt16 (entry + 12);
			HRSRC iconResource = FindResourceW (module, IconResourceName (iconId), RT_ICON);
			if (!iconResource) continue;
			DWORD iconSize = SizeofResource (module, iconResource);
			void *iconData = LockResource (LoadResource (module, iconResource));
			if (!iconData || iconSize == 0) continue;
			HICON candidate = CreateIconFromResourceEx ((PBYTE)iconData, iconSize, TRUE, 0x00030000, (int)wantedWidth, (int)wantedHeight, LR_DEFAULTCOLOR);
			if (!candidate) continue;
			std::vector <BYTE> candidatePng;
			const bool same = EncodeNotifyIconToPng (candidate, candidatePng) && candidatePng == referencePng;
			DestroyIcon (candidate);
			if (same) groupMatches = true;
		}
		if (groupMatches && BuildIcoFromGroup (module, groups [g], ico)) found = true;
	}
	FreeLibrary (module);
	if (!found) ico.clear ();
	return found;
}

// Native-style fallback icons used only when no usable tray icon is cached or its rendering fails:
// NIIF_INFO/WARNING/ERROR use stock glyphs; NIIF_USER uses hBalloonIcon (V4) or legacy hIcon.
static bool TryEncodeNotifyIconPng (const BYTE *pNidRaw, DWORD cbSize, UINT uFlags, DWORD dwInfoFlags, HICON capturedIcon, std::vector <BYTE> &png)
{
	png.clear ();
	if (!(uFlags & NIF_INFO)) return false;
	const DWORD infoType = dwInfoFlags & 0x0F;
	if (infoType == NIIF_NONE) return false;

	HICON preferred = nullptr;
	HICON fallback = nullptr;
	if (infoType == NIIF_USER)
	{
		// Shell32's canonical object uses the same trailing V4 field on both hook architectures.
		// V3 (Windows XP, cbSize 0x3B8) has no hBalloonIcon member and uses hIcon directly.
		if (cbSize >= OFF_NOTIFY_HBALLOON_ICON_V4 + sizeof (UINT))
		{
			const UINT hBalloonValue = ReadNotifyField <UINT> (pNidRaw, OFF_NOTIFY_HBALLOON_ICON_V4, cbSize);
			if (hBalloonValue) preferred = (HICON)(UINT_PTR)hBalloonValue;
		}
		if (!preferred) preferred = capturedIcon;
		fallback = LoadIconW (nullptr, IDI_INFORMATION);
	}
	else
	{
		switch (infoType)
		{
		case NIIF_INFO: preferred = LoadIconW (nullptr, IDI_INFORMATION); break;
		case NIIF_WARNING: preferred = LoadIconW (nullptr, IDI_WARNING); break;
		case NIIF_ERROR: preferred = LoadIconW (nullptr, IDI_ERROR); break;
		}
	}
	if (preferred && EncodeNotifyIconToPng (preferred, png)) return true;
	if (fallback && fallback != preferred && EncodeNotifyIconToPng (fallback, png)) return true;
	return false;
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
	std::vector <BYTE> iconPayload;
	BYTE iconPayloadKind = 0;
	TRAY_ICON_CACHE_ENTRY *trayEntry = FindTrayIcon (hWnd, uID);
	if (trayEntry)
	{
		// Resolve once per registered HICON and keep the encoded payload in the cache. ICO (all original
		// size frames) is preferred; PNG rendered from the cached tray HICON is only the fallback.
		if (!trayEntry->payloadResolved)
		{
			trayEntry->icoData.clear ();
			trayEntry->pngData.clear ();
			bool haveIco = TryGetOriginalIconFromProcess (hWnd, trayEntry->hIcon, trayEntry->icoData);
			if (!haveIco) trayEntry->icoData.clear ();
			bool havePng = !haveIco && EncodeNotifyIconToPng (trayEntry->hIcon, trayEntry->pngData);
			if (!havePng) trayEntry->pngData.clear ();
			trayEntry->payloadResolved = haveIco || havePng;
		}
		if (!trayEntry->icoData.empty ()) { iconPayload = trayEntry->icoData; iconPayloadKind = NOTIFY_PAYLOAD_ICON_ICO; }
		else if (!trayEntry->pngData.empty ()) { iconPayload = trayEntry->pngData; iconPayloadKind = NOTIFY_PAYLOAD_ICON_PNG; }
	}
	else if (TryGetOriginalIconFromProcess (hWnd, nullptr, iconPayload))
	{
		// WinXP may not deliver a usable NIF_ICON observation before the balloon. The notification
		// still identifies its owner window, so recover the sender executable's original icon directly.
		iconPayloadKind = NOTIFY_PAYLOAD_ICON_ICO;
	}
	if (iconPayloadKind == 0 && TryEncodeNotifyIconPng (pNidRaw, cbSize, uFlags, dwInfoFlags, hIcon, iconPayload)) iconPayloadKind = NOTIFY_PAYLOAD_ICON_PNG;
	const bool hasIconPayload = iconPayloadKind != 0;
	size_t totallen = offsetof (STRAYICONDATA, bBuffer) +
		sizeof (HWND) + sizeof (UINT) * 3 +
		sizeof (HICON) + sizeof (DWORD) * 2 +
		sizeof (UINT) * 2 + sizeof (DWORD) +
		sizeof (GUID);
	totallen += (tip.length () + info.length () + infoTitle.length () + 3) * sizeof (WCHAR);
	totallen += cbSize;
	if (hasIconPayload) totallen += sizeof (DWORD) * 2 + iconPayload.size ();
	auto ptid = (PSTRAYICONDATA)malloc (totallen);
	if (!ptid) return nullptr;
	ZeroMemory (ptid, totallen);
	ptid->dwSize = (DWORD)totallen;
	ptid->llTimeStampUtc = GetUtcTimestampSec ();
	ptid->bHWndSizeOf = sizeof (HWND);
	ptid->bUIntSizeOf = sizeof (UINT);
	ptid->bHIconSizeOf = sizeof (HICON);
	ptid->bNone = hasIconPayload ? iconPayloadKind : 'T';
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
	if (hasIconPayload)
	{
		// Extension: [DWORD magic "SBI1"][DWORD payloadLength][ICO or PNG bytes]; bNone selects the format.
		BYTE *tail = (BYTE *)wstrheader + cbSize;
		const DWORD magic = NOTIFY_ICON_PAYLOAD_MAGIC;
		const DWORD payloadLength = (DWORD)iconPayload.size ();
		memcpy (tail, &magic, sizeof (magic));
		memcpy (tail + sizeof (magic), &payloadLength, sizeof (payloadLength));
		memcpy (tail + sizeof (magic) + sizeof (payloadLength), &iconPayload [0], payloadLength);
	}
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
						RememberTrayIcon (dwMessage, pNid, cbSize);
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
