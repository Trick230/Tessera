// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal Windows shim for the limiter simulator: the limiter core compiled
// unchanged against a virtual clock (sim.cpp implements these functions).
#pragma once
#include <cstdint>

typedef void* HANDLE;
typedef int BOOL;
typedef unsigned long DWORD;
typedef union { struct { uint32_t LowPart; int32_t HighPart; }; int64_t QuadPart; } LARGE_INTEGER;
typedef struct { void* Ptr; } SRWLOCK;
#define SRWLOCK_INIT {nullptr}
#define FALSE 0
#define TRUE 1
#define INFINITE 0xFFFFFFFFul
#define WAIT_OBJECT_0 0ul
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#define TIMER_ALL_ACCESS 0x1F0003

BOOL QueryPerformanceFrequency(LARGE_INTEGER* f);
BOOL QueryPerformanceCounter(LARGE_INTEGER* t);
HANDLE CreateWaitableTimerExW(void*, const wchar_t*, DWORD, DWORD);
BOOL SetWaitableTimer(HANDLE, const LARGE_INTEGER* due, long, void*, void*, BOOL);
DWORD WaitForSingleObject(HANDLE, DWORD);
void YieldProcessor();
inline BOOL TryAcquireSRWLockExclusive(SRWLOCK*) { return TRUE; }
inline void AcquireSRWLockExclusive(SRWLOCK*) {}
inline void ReleaseSRWLockExclusive(SRWLOCK*) {}
inline void AcquireSRWLockShared(SRWLOCK*) {}
inline BOOL TryAcquireSRWLockShared(SRWLOCK*) { return TRUE; }
inline void ReleaseSRWLockShared(SRWLOCK*) {}
