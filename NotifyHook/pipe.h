#pragma once
#include <Windows.h>
#include <string.h>

#define PIPENAME L"\\\\.\\pipe\\SidebarNotifyIconPipe"

namespace
{
	const DWORD PIPE_MAX_FRAME_SIZE = 1024 * 1024;
	const DWORD PIPE_MAX_QUEUE_MESSAGES = 256;
	const DWORD PIPE_MAX_QUEUE_BYTES = 4 * 1024 * 1024;
	const DWORD PIPE_CONNECT_TIMEOUT_MS = 1500;
	const DWORD PIPE_BUSY_WAIT_SLICE_MS = 50;

	struct PIPE_MESSAGE
	{
		PIPE_MESSAGE *pNext;
		DWORD dwSize;
		BYTE data [1];
	};

	CRITICAL_SECTION g_pipeQueueLock;
	bool g_bPipeQueueLockInitialized = false;
	HANDLE g_hPipeWakeEvent = NULL;
	HANDLE g_hPipeThread = NULL;
	PIPE_MESSAGE *g_pPipeHead = NULL;
	PIPE_MESSAGE *g_pPipeTail = NULL;
	DWORD g_dwPipeQueuedMessages = 0;
	DWORD g_dwPipeQueuedBytes = 0;
	volatile LONG g_lPipeStopping = 0;
	volatile LONG g_lPipeThreadState = 0;
	volatile LONG g_lPipeDroppedMessages = 0;

	bool PipeIsStopping ()
	{
		return InterlockedCompareExchange (&g_lPipeStopping, 0, 0) != 0;
	}
	bool PipeWriteAll (HANDLE hPipe, const BYTE *pData, DWORD dwSize)
	{
		DWORD dwWrittenTotal = 0;
		while (dwWrittenTotal < dwSize)
		{
			DWORD dwWritten = 0;
			if (!WriteFile (hPipe, pData + dwWrittenTotal, dwSize - dwWrittenTotal, &dwWritten, NULL)) return false;
			if (dwWritten == 0) return false;
			dwWrittenTotal += dwWritten;
		}
		return true;
	}
	bool PipeSendOneFrame (const BYTE *pData, DWORD dwSize, bool bServerKnownActive)
	{
		HANDLE hPipe = INVALID_HANDLE_VALUE;
		DWORD dwStart = GetTickCount ();
		for (;;)
		{
			if (PipeIsStopping ()) return false;
			hPipe = CreateFileW (PIPENAME, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
			if (hPipe != INVALID_HANDLE_VALUE) break;
			DWORD dwError = GetLastError ();
			if (dwError != ERROR_PIPE_BUSY && !(dwError == ERROR_FILE_NOT_FOUND && bServerKnownActive))
			{
				InterlockedIncrement (&g_lPipeDroppedMessages);
				return false;
			}
			DWORD dwElapsed = GetTickCount () - dwStart;
			if (dwElapsed >= PIPE_CONNECT_TIMEOUT_MS)
			{
				InterlockedIncrement (&g_lPipeDroppedMessages);
				return false;
			}
			DWORD dwRemaining = PIPE_CONNECT_TIMEOUT_MS - dwElapsed;
			DWORD dwWait = dwRemaining < PIPE_BUSY_WAIT_SLICE_MS ? dwRemaining : PIPE_BUSY_WAIT_SLICE_MS;
			if (dwError == ERROR_PIPE_BUSY)
			{
				if (!WaitNamedPipeW (PIPENAME, dwWait))
				{
					DWORD dwWaitError = GetLastError ();
					if (dwWaitError != ERROR_SEM_TIMEOUT && dwWaitError != ERROR_PIPE_BUSY && !(dwWaitError == ERROR_FILE_NOT_FOUND && bServerKnownActive))
					{
						InterlockedIncrement (&g_lPipeDroppedMessages);
						return false;
					}
				}
			}
			else
			{
				Sleep (1);
			}
		}
		bool bOk = PipeWriteAll (hPipe, pData, dwSize);
		CloseHandle (hPipe);
		if (!bOk) InterlockedIncrement (&g_lPipeDroppedMessages);
		return bOk;
	}
	DWORD WINAPI PipeWriterThread (LPVOID)
	{
		bool bServerKnownActive = false;
		for (;;)
		{
			DWORD dwWait = WaitForSingleObject (g_hPipeWakeEvent, INFINITE);
			if (dwWait != WAIT_OBJECT_0) break;
			for (;;)
			{
				if (PipeIsStopping ()) return 0;
				PIPE_MESSAGE *pMsg = NULL;
				EnterCriticalSection (&g_pipeQueueLock);
				pMsg = g_pPipeHead;
				if (pMsg)
				{
					g_pPipeHead = pMsg->pNext;
					if (!g_pPipeHead) g_pPipeTail = NULL;
					--g_dwPipeQueuedMessages;
					g_dwPipeQueuedBytes -= pMsg->dwSize;
				}
				LeaveCriticalSection (&g_pipeQueueLock);
				if (!pMsg) break;
				bool bSent = PipeSendOneFrame (pMsg->data, pMsg->dwSize, bServerKnownActive);
				bServerKnownActive = bSent;
				HeapFree (GetProcessHeap (), 0, pMsg);
			}
			if (PipeIsStopping ()) break;
		}
		return 0;
	}
	bool PipeEnsureWriterThread ()
	{
		if (InterlockedCompareExchange (&g_lPipeThreadState, 1, 0) == 0)
		{
			HANDLE hThread = CreateThread (NULL, 0, PipeWriterThread, NULL, 0, NULL);
			if (!hThread)
			{
				InterlockedExchange (&g_lPipeThreadState, 0);
				return false;
			}
			g_hPipeThread = hThread;
			InterlockedExchange (&g_lPipeThreadState, 2);
			return true;
		}
		while (InterlockedCompareExchange (&g_lPipeThreadState, 0, 0) == 1) Sleep (0);
		return InterlockedCompareExchange (&g_lPipeThreadState, 0, 0) == 2;
	}
	bool PipeWriterInitialize ()
	{
		if (g_bPipeQueueLockInitialized) return true;
		InitializeCriticalSection (&g_pipeQueueLock);
		g_hPipeWakeEvent = CreateEventW (NULL, FALSE, FALSE, NULL);
		if (!g_hPipeWakeEvent)
		{
			DeleteCriticalSection (&g_pipeQueueLock);
			return false;
		}
		g_bPipeQueueLockInitialized = true;
		return true;
	}
	void PipeWriterShutdown (bool bProcessTerminating)
	{
		if (!g_bPipeQueueLockInitialized) return;
		InterlockedExchange (&g_lPipeStopping, 1);
		if (g_hPipeWakeEvent) SetEvent (g_hPipeWakeEvent);
		if (bProcessTerminating) return;
		HANDLE hThread = g_hPipeThread;
		if (hThread)
		{
			WaitForSingleObject (hThread, INFINITE);
			CloseHandle (hThread);
			g_hPipeThread = NULL;
		}
		PIPE_MESSAGE *pMsg = NULL;
		EnterCriticalSection (&g_pipeQueueLock);
		pMsg = g_pPipeHead;
		g_pPipeHead = NULL;
		g_pPipeTail = NULL;
		g_dwPipeQueuedMessages = 0;
		g_dwPipeQueuedBytes = 0;
		LeaveCriticalSection (&g_pipeQueueLock);
		while (pMsg)
		{
			PIPE_MESSAGE *pNext = pMsg->pNext;
			HeapFree (GetProcessHeap (), 0, pMsg);
			pMsg = pNext;
		}
		if (g_hPipeWakeEvent)
		{
			CloseHandle (g_hPipeWakeEvent);
			g_hPipeWakeEvent = NULL;
		}
		DeleteCriticalSection (&g_pipeQueueLock);
		g_bPipeQueueLockInitialized = false;
		InterlockedExchange (&g_lPipeThreadState, 0);
	}
}
bool SendPipeData (const void *data, size_t size)
{
	if (!data || size == 0 || size > PIPE_MAX_FRAME_SIZE || !g_bPipeQueueLockInitialized || PipeIsStopping ())
	{
		InterlockedIncrement (&g_lPipeDroppedMessages);
		return false;
	}
	if (!PipeEnsureWriterThread ()) return false;
	PIPE_MESSAGE *pMsg = (PIPE_MESSAGE *)HeapAlloc (GetProcessHeap (), 0, sizeof (PIPE_MESSAGE) + size);
	if (!pMsg)
	{
		InterlockedIncrement (&g_lPipeDroppedMessages);
		return false;
	}
	pMsg->pNext = NULL;
	pMsg->dwSize = (DWORD)size;
	memcpy (pMsg->data, data, size);
	bool bQueued = false;
	EnterCriticalSection (&g_pipeQueueLock);
	if (!PipeIsStopping () && g_dwPipeQueuedMessages < PIPE_MAX_QUEUE_MESSAGES && g_dwPipeQueuedBytes + pMsg->dwSize <= PIPE_MAX_QUEUE_BYTES)
	{
		if (g_pPipeTail) g_pPipeTail->pNext = pMsg;
		else g_pPipeHead = pMsg;
		g_pPipeTail = pMsg;
		++g_dwPipeQueuedMessages;
		g_dwPipeQueuedBytes += pMsg->dwSize;
		bQueued = true;
	}
	LeaveCriticalSection (&g_pipeQueueLock);
	if (!bQueued)
	{
		HeapFree (GetProcessHeap (), 0, pMsg);
		InterlockedIncrement (&g_lPipeDroppedMessages);
		return false;
	}
	SetEvent (g_hPipeWakeEvent);
	return true;
}