// 下列 ifdef 块是创建使从 DLL 导出更简单的
// 宏的标准方法。此 DLL 中的所有文件都是用命令行上定义的 NOTIFYHOOK_EXPORTS
// 符号编译的。在使用此 DLL 的
// 任何其他项目上不应定义此符号。这样，源文件中包含此文件的任何其他项目都会将
// NOTIFYHOOK_API 函数视为是从 DLL 导入的，而此 DLL 则将用此宏定义的
// 符号视为是被导出的。
#ifdef NOTIFYHOOK_EXPORTS
#define NOTIFYHOOK_API __declspec(dllexport)
#else
#define NOTIFYHOOK_API __declspec(dllimport)
#endif

#define NHAPI NOTIFYHOOK_API

#ifndef EXTERN_C
#define EXTERN_C extern "C"
#endif

EXTERN_C NHAPI HRESULT NhInstallHook ();
EXTERN_C NHAPI HRESULT NhUninstallHook ();
EXTERN_C NHAPI BOOL NhHookExists ();
EXTERN_C NHAPI void NhForceReset ();
EXTERN_C NHAPI BOOL NhIsHookAlive ();

#ifndef DEFAULT_VALUE
#if __cplusplus && defined (_MSC_VER) && _MSC_VER >= 1800
#define DEFAULT_VALUE(_dflt_value_) = (_dflt_value_)
#else
#define DEFAULT_VALUE(_dflt_value_)
#endif
#endif
typedef struct _STRAYICONDATA
{
	INT64 llTimeStampUtc DEFAULT_VALUE (0);
	DWORD dwSize DEFAULT_VALUE (sizeof (_STRAYICONDATA));
	BYTE bHWndSizeOf DEFAULT_VALUE (sizeof (HWND));
	BYTE bUIntSizeOf DEFAULT_VALUE (sizeof (UINT));
	BYTE bHIconSizeOf DEFAULT_VALUE (sizeof (HICON));
	BYTE bNone DEFAULT_VALUE ('N');
	DWORD dwMessage DEFAULT_VALUE (0);
	/*
	hWnd | uId | uFlags | uCallbackMsg |
	hIcon | dwState | dwStateMask | 
	uTimeout | uVersion | dwInfoFlags | guidItem |
	szTip | szInfo | szInfoTitle | bytesNotifyIconData
	bytesNotifyIconData 为紧跟在 szInfoTitle 终止符之后的原始字节，内容为 Shell32 传入的规范化内部对象（hook 观察到的 Unicode 布局，不是调用方原始 A/W 结构）。
	图标扩展紧跟在规范化对象之后：[DWORD magic=0x31494253 "SBI1"][DWORD payloadLength][payload bytes]，可能不存在或为两种格式之一：
	- bNone == 'C'：payload 是发送方应用的原始多尺寸 ICO（RT_GROUP_ICON/RT_ICON，优先）。仅当它的某一帧与缓存的托盘 HICON（同一 hWnd+uID 的 NIF_ICON）渲染结果一致时才缓存。
	- bNone == 'I'：payload 是由单个 HICON 渲染的 PNG（回退）。优先渲染缓存的托盘 HICON；仅缓存不可用时才回退 NIIF_USER 的 hBalloonIcon/hIcon 或标准系统图标。
	未附加图标时 bNone 为 'T'。托管侧应优先使用 ICO，再使用 PNG。
	uTimeout 与 uVersion 共用原始联合字段：仅 NIM_SETVERSION 时将原值写入 uVersion，其余消息写入 uTimeout。
	*/
	BYTE bBuffer [4];
} STRAYICONDATA, *PSTRAYICONDATA;
#define SidebarNotifyInfoGetDataSize(_PSTRAYICONDATA_) ((_PSTRAYICONDATA_) ? (_PSTRAYICONDATA_)->dwSize : 0)
#define SidebarNotifyInfoGetTimeStampUtc(_PSTRAYICONDATA_) ((_PSTRAYICONDATA_) ? (_PSTRAYICONDATA_)->llTimeStampUtc : 0)
#define SidebarNotifyInfoGetMessage(_PSTRAYICONDATA_) ((_PSTRAYICONDATA_) ? (_PSTRAYICONDATA_)->dwMessage : 0)
#ifdef DEFAULT_VALUE
#undef DEFAULT_VALUE
#endif
