// SPDX-License-Identifier: GPL-3.0-or-later
// P8 core partition (see cores.h). Runs on the session's writer thread only:
// no state here is shared with the game's threads.
#include "cores.h"

#include <windows.h>
#include <winternl.h>

#include <cwchar>

#include "hooks.h"
#include "log.h"

namespace tessera {
namespace {
constexpr ULONG kMaxCpus = 256;
constexpr int kMaxThreads = 1024;
constexpr int kMaxReserved = 3;
constexpr int kMinPerfCores = 6;  // physical performance cores needed to give some away
constexpr int kHotPct = 35, kKeepPct = 15;
constexpr int kSwapPct = 20;  // a candidate this much busier takes the weakest reserved core

struct Cpu {
    ULONG id;
    BYTE core;   // physical core (CoreIndex: its first logical processor)
    BYTE eff;    // EfficiencyClass: higher = faster
    BYTE sched;  // SchedulingClass: higher = favoured (highest boost)
};
Cpu g_cpus[kMaxCpus];
ULONG g_ncpus = 0;
BYTE g_perf_eff = 0;
int g_perf_cores = 0;
int g_max_res = 0;  // reserved cores at most: a third of the performance cores, up to kMaxReserved

struct Thread {
    DWORD tid;
    uint64_t busy;  // kernel + user time, 100 ns
    int pct;        // busy share of one CPU over the last sample
    uint8_t hot;    // consecutive samples at kHotPct or more
    bool game;      // started in the game's exe, its engine module or the C runtime
    bool refused;   // could not be given a core (the game manages it): never tried again
    bool seen;
    bool pinned;    // a game thread with an affinity of its own when first seen
};
Thread g_threads[kMaxThreads];
int g_nthreads = 0;
uint64_t g_last_sample = 0;  // GetTickCount64 of the previous sample
DWORD g_prev_present = 0;    // presenting thread at the previous sample

// A reserved thread runs on its core and, when that one is taken by work
// from outside the game, on any CPU not reserved for another thread (never
// stuck behind it); the game's other threads keep off its core.
struct Reserved {
    DWORD tid;
    HANDLE h;
    BYTE core;
    ULONG sets[kMaxCpus];  // as last applied
    ULONG nsets;
};
Reserved g_res[kMaxReserved];
int g_nres = 0;
ULONG g_default[kMaxCpus], g_ndefault = 0;  // the process default CPU sets as last written (0 = none)

enum class State { kProbe, kOn, kOff };
State g_state = State::kProbe;

using NtQit = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
NtQit g_nt_qit = nullptr;
using NtQsi = LONG(NTAPI*)(ULONG, void*, ULONG, ULONG*);
NtQsi g_nt_qsi = nullptr;
BYTE* g_sys = nullptr;  // SystemProcessInformation buffer, grown only when too small
ULONG g_sys_size = 0;

// This process's entry in SystemProcessInformation (threads follow it), or null.
const SYSTEM_PROCESS_INFORMATION* own_process(DWORD pid) {
    if (!g_nt_qsi) return nullptr;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (!g_sys) {
            g_sys_size = g_sys_size ? g_sys_size : 1u << 20;
            g_sys = static_cast<BYTE*>(VirtualAlloc(nullptr, g_sys_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!g_sys) return nullptr;
        }
        ULONG need = 0;
        const LONG st = g_nt_qsi(5 /* SystemProcessInformation */, g_sys, g_sys_size, &need);
        if (st == static_cast<LONG>(0xC0000004) /* STATUS_INFO_LENGTH_MISMATCH */) {
            VirtualFree(g_sys, 0, MEM_RELEASE);
            g_sys = nullptr;
            g_sys_size = need > g_sys_size && need < (64u << 20) ? need + (256u << 10) : g_sys_size * 2;
            if (g_sys_size > (64u << 20)) return nullptr;
            continue;
        }
        if (st < 0) return nullptr;
        for (ULONG off = 0;;) {
            const auto* p = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(g_sys + off);
            if (static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(p->UniqueProcessId)) == pid) return p;
            if (!p->NextEntryOffset) return nullptr;
            off += p->NextEntryOffset;
        }
    }
    return nullptr;
}

// False (with the reason logged) when the partition cannot work here.
bool probe() {
    ULONG size = 0;
    GetSystemCpuSetInformation(nullptr, 0, &size, GetCurrentProcess(), 0);
    if (!size || size > 1024 * 1024) return logf("core partition: no CPU set information, off"), false;
    auto* buf = static_cast<BYTE*>(HeapAlloc(GetProcessHeap(), 0, size));
    if (!buf) return false;
    bool groups = false, llcs = false;
    int llc = -1;
    if (!GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf), size, &size,
                                    GetCurrentProcess(), 0))
        size = 0;
    if (size) {
        for (ULONG off = 0; size - off >= sizeof(SYSTEM_CPU_SET_INFORMATION);) {
            const auto& it = *reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf + off);
            if (it.Size < sizeof it || it.Size > size - off) break;
            if (it.Type == CpuSetInformation) {
                groups |= it.CpuSet.Group != 0;
                if (it.CpuSet.Group == 0 && g_ncpus < kMaxCpus &&
                    (!it.CpuSet.Allocated || it.CpuSet.AllocatedToTargetProcess))
                    g_cpus[g_ncpus++] = {it.CpuSet.Id, it.CpuSet.CoreIndex, it.CpuSet.EfficiencyClass,
                                         it.CpuSet.SchedulingClass};
            }
            off += it.Size;
        }
    }
    // Performance class and its cores; every one of them under one last-level
    // cache (a CPU with two dies, such as a dual-CCD X3D, has its own policy
    // for which die a game should use: not ours to override).
    for (ULONG i = 0; i < g_ncpus; ++i)
        if (g_cpus[i].eff > g_perf_eff) g_perf_eff = g_cpus[i].eff;
    bool counted[256] = {};
    for (ULONG off = 0; size - off >= sizeof(SYSTEM_CPU_SET_INFORMATION);) {
        const auto& it = *reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf + off);
        if (it.Size < sizeof it || it.Size > size - off) break;
        off += it.Size;
        if (it.Type != CpuSetInformation || it.CpuSet.Group != 0 || it.CpuSet.EfficiencyClass != g_perf_eff) continue;
        if (llc < 0) llc = it.CpuSet.LastLevelCacheIndex;
        llcs |= it.CpuSet.LastLevelCacheIndex != llc;
        if (!counted[it.CpuSet.CoreIndex]) {
            counted[it.CpuSet.CoreIndex] = true;
            ++g_perf_cores;
        }
    }
    HeapFree(GetProcessHeap(), 0, buf);
    if (groups) return logf("core partition: more than one processor group, off"), false;
    if (llcs) return logf("core partition: performance cores under more than one last-level cache, off"), false;
    if (g_perf_cores < kMinPerfCores)
        return logf("core partition: %d physical performance cores (needs %d), off", g_perf_cores, kMinPerfCores),
               false;
    g_max_res = g_perf_cores / 3 < kMaxReserved ? g_perf_cores / 3 : kMaxReserved;
    return true;
}

bool name_is(const wchar_t* file, const wchar_t* prefix) { return _wcsnicmp(file, prefix, wcslen(prefix)) == 0; }

// The game's own code: the exe, its engine module, or a thread the C runtime
// started (std::thread, _beginthreadex: their start address is the CRT's).
// Not middleware in the game's folder (frame generation, audio, translation
// layers), not system thread pools, not ours.
bool game_thread(HANDLE h) {
    void* start = nullptr;
    // ThreadQuerySetWin32StartAddress
    if (!g_nt_qit || g_nt_qit(h, 9, &start, sizeof start, nullptr) < 0 || !start) return false;
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(start), &m))
        return false;
    if (m == GetModuleHandleW(nullptr)) return true;
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(m, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    const wchar_t* file = wcsrchr(path, L'\\');
    file = file ? file + 1 : path;
    return _wcsicmp(file, L"UnityPlayer.dll") == 0 || _wcsicmp(file, L"GameAssembly.dll") == 0 ||
           _wcsicmp(file, L"ucrtbase.dll") == 0 || (name_is(file, L"msvcr") && _wcsicmp(file, L"msvcrt.dll") != 0) ||
           name_is(file, L"vcruntime");
}

Thread* find(DWORD tid) {
    for (int i = 0; i < g_nthreads; ++i)
        if (g_threads[i].tid == tid) return &g_threads[i];
    return nullptr;
}

int reserved_index(DWORD tid) {
    for (int i = 0; i < g_nres; ++i)
        if (g_res[i].tid == tid) return i;
    return -1;
}

bool core_taken(BYTE core) {
    for (int i = 0; i < g_nres; ++i)
        if (g_res[i].core == core) return true;
    return false;
}

// A free performance core: the most favoured (highest boost),
// then the highest index (core 0 takes most interrupts). 255 = none.
BYTE pick_core() {
    int best = -1;
    for (ULONG i = 0; i < g_ncpus; ++i) {
        const Cpu& c = g_cpus[i];
        if (c.eff != g_perf_eff || core_taken(c.core)) continue;
        if (best < 0 || c.sched > g_cpus[best].sched || (c.sched == g_cpus[best].sched && c.core > g_cpus[best].core))
            best = static_cast<int>(i);
    }
    return best < 0 ? 255 : g_cpus[best].core;
}

// The sets currently selected on `h` are exactly `sets`.
bool selected_is(HANDLE h, const ULONG* sets, ULONG n) {
    ULONG cur[kMaxCpus], count = 0;
    if (!GetThreadSelectedCpuSets(h, cur, kMaxCpus, &count) || count != n) return false;
    for (ULONG i = 0; i < n; ++i)
        if (cur[i] != sets[i]) return false;
    return true;
}

// The process default is still what we last wrote (nobody else changed it).
bool default_is_ours() {
    ULONG cur[kMaxCpus], count = 0;
    if (!GetProcessDefaultCpuSets(GetCurrentProcess(), cur, kMaxCpus, &count) || count != g_ndefault) return false;
    for (ULONG i = 0; i < count; ++i)
        if (cur[i] != g_default[i]) return false;
    return true;
}

// Every CPU set except the reserved cores, as the process default (none
// while nothing is reserved).
bool apply_default() {
    ULONG ids[kMaxCpus], n = 0;
    if (g_nres)
        for (ULONG i = 0; i < g_ncpus; ++i)
            if (!core_taken(g_cpus[i].core)) ids[n++] = g_cpus[i].id;
    if (!SetProcessDefaultCpuSets(GetCurrentProcess(), n ? ids : nullptr, n)) return false;
    for (ULONG i = 0; i < n; ++i) g_default[i] = ids[i];
    g_ndefault = n;
    return true;
}

// The sets of a thread reserved on `core`: that core and every CPU not
// reserved for another thread.
ULONG thread_sets(BYTE core, ULONG* out) {
    ULONG n = 0;
    for (ULONG i = 0; i < g_ncpus; ++i)
        if (g_cpus[i].core == core || !core_taken(g_cpus[i].core)) out[n++] = g_cpus[i].id;
    return n;
}

// After reservations changed: each reserved thread's sets follow (only
// where they are still what we applied).
void reapply() {
    for (int i = 0; i < g_nres; ++i) {
        Reserved& r = g_res[i];
        ULONG sets[kMaxCpus];
        const ULONG n = thread_sets(r.core, sets);
        if (!selected_is(r.h, r.sets, r.nsets) || !SetThreadSelectedCpuSets(r.h, sets, n)) continue;
        for (ULONG k = 0; k < n; ++k) r.sets[k] = sets[k];
        r.nsets = n;
    }
}

// Gives back a reserved core; the thread's sets are cleared only if still ours.
void release(int i, const char* why) {
    if (selected_is(g_res[i].h, g_res[i].sets, g_res[i].nsets)) SetThreadSelectedCpuSets(g_res[i].h, nullptr, 0);
    CloseHandle(g_res[i].h);
    logf("core partition: thread %lu released (%s)", g_res[i].tid, why);
    g_res[i] = g_res[--g_nres];
}

// Stops for good, giving back what is still ours.
void stop(const char* why) {
    logf("core partition: %s, off", why);
    while (g_nres) release(g_nres - 1, "partition off");
    if (g_ndefault && default_is_ours()) SetProcessDefaultCpuSets(GetCurrentProcess(), nullptr, 0);
    g_ndefault = 0;
    g_state = State::kOff;
}

// The game set CPU sets or an affinity of its own on this thread.
bool managed_by_game(HANDLE h, DWORD_PTR proc_mask) {
    ULONG n = 0;
    if (!GetThreadSelectedCpuSets(h, nullptr, 0, &n) || n) return true;
    GROUP_AFFINITY ga = {};
    return !GetThreadGroupAffinity(h, &ga) || ga.Mask != proc_mask;
}

bool reserve(Thread& t, bool present, DWORD_PTR proc_mask) {
    const BYTE core = pick_core();
    if (core == 255) return false;
    const HANDLE h = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_LIMITED_INFORMATION, FALSE, t.tid);
    Reserved& r = g_res[g_nres];
    r.nsets = thread_sets(core, r.sets);
    if (!h || managed_by_game(h, proc_mask) || !r.nsets || !SetThreadSelectedCpuSets(h, r.sets, r.nsets)) {
        if (h) CloseHandle(h);
        t.refused = true;
        logf("core partition: thread %lu left alone (CPU sets or affinity of its own)", t.tid);
        return false;
    }
    r.tid = t.tid;
    r.h = h;
    r.core = core;
    ++g_nres;
    logf("core partition: thread %lu (%s, %d%%) has core %u to itself", t.tid, present ? "present" : "game", t.pct,
         core);
    return true;
}

// Whether `t` could take a core (checked before another reservation gives
// way for it); marks it refused when the game manages it.
bool can_reserve(Thread& t, DWORD_PTR proc_mask) {
    const HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, t.tid);
    const bool ok = h && !managed_by_game(h, proc_mask);
    if (h) CloseHandle(h);
    if (!ok) {
        t.refused = true;
        logf("core partition: thread %lu left alone (CPU sets or affinity of its own)", t.tid);
    }
    return ok;
}

// The reserved non-presenter with the least load, -1 none.
int weakest(DWORD present) {
    int w = -1;
    for (int i = 0; i < g_nres; ++i) {
        if (g_res[i].tid == present) continue;
        const Thread* t = find(g_res[i].tid);
        const int pct = t ? t->pct : 0;
        if (w < 0 || pct < (find(g_res[w].tid) ? find(g_res[w].tid)->pct : 0)) w = i;
    }
    return w;
}
}  // namespace

void core_partition_tick() {
    if (g_state == State::kOff) return;
    if (g_state == State::kProbe) {
        ULONG defaults = 0;
        if (!GetProcessDefaultCpuSets(GetCurrentProcess(), nullptr, 0, &defaults) || defaults) {
            logf("core partition: the game sets its own CPU sets, left alone");
            g_state = State::kOff;
            return;
        }
        if (!probe()) {
            g_state = State::kOff;
            return;
        }
        if (HMODULE nt = GetModuleHandleW(L"ntdll.dll")) {
            g_nt_qit = reinterpret_cast<NtQit>(GetProcAddress(nt, "NtQueryInformationThread"));
            g_nt_qsi = reinterpret_cast<NtQsi>(GetProcAddress(nt, "NtQuerySystemInformation"));
        }
        if (!g_nt_qsi) {
            logf("core partition: no NtQuerySystemInformation, off");
            g_state = State::kOff;
            return;
        }
        logf("core partition: %d physical performance cores, up to %d reserved", g_perf_cores, g_max_res);
        g_state = State::kOn;
    }
    // Someone else changed the process default since we wrote it: theirs.
    if (!default_is_ours()) {
        g_ndefault = 0;  // not ours to restore
        return stop("the process default CPU sets were changed by someone else");
    }
    DWORD_PTR proc_mask = 0, sys_mask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask) || !proc_mask)
        return stop("no process affinity mask");

    const uint64_t now = GetTickCount64();
    const uint64_t elapsed = g_last_sample ? (now - g_last_sample) * 10000 : 0;  // 100 ns
    g_last_sample = now;
    const DWORD present = last_present_thread();
    const DWORD pid = GetCurrentProcessId();
    for (int i = 0; i < g_nthreads; ++i) g_threads[i].seen = false;

    // This process's threads and their CPU times in one system call (a
    // Toolhelp snapshot maps a view per thread of the whole system: ~25 ms of
    // kernel time a second with a game running, measured in an ETW trace).
    const auto* proc = own_process(pid);
    if (!proc) return;
    const auto* threads = reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(proc + 1);
    int pinned = 0;  // game threads with an affinity of their own (checked when first seen)
    for (ULONG n = 0; n < proc->NumberOfThreads; ++n) {
        const SYSTEM_THREAD_INFORMATION& st = threads[n];
        const DWORD tid = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(st.ClientId.UniqueThread));
        const uint64_t busy = static_cast<uint64_t>(st.Reserved1[0].QuadPart) +  // kernel time
                              static_cast<uint64_t>(st.Reserved1[1].QuadPart);   // user time
        Thread* t = find(tid);
        if (!t && g_nthreads < kMaxThreads) {
            t = &g_threads[g_nthreads++];
            *t = {tid, busy, 0, 0, false, false, true, false};
            if (const HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid)) {
                t->game = game_thread(h);
                GROUP_AFFINITY ga = {};
                t->pinned = t->game && GetThreadGroupAffinity(h, &ga) && ga.Mask != proc_mask;
                CloseHandle(h);
            }
        } else if (t) {
            t->pct = elapsed && busy >= t->busy ? static_cast<int>((busy - t->busy) * 100 / elapsed) : 0;
            t->busy = busy;
            t->seen = true;
            t->hot = t->pct >= kHotPct ? static_cast<uint8_t>(t->hot < 255 ? t->hot + 1 : 255) : 0;
        }
        if (t && t->pinned && reserved_index(t->tid) < 0) ++pinned;
    }
    for (int i = 0; i < g_nthreads; ++i)
        if (!g_threads[i].seen) g_threads[i--] = g_threads[--g_nthreads];
    // An engine that pins its own threads to CPUs keeps them there whatever
    // the CPU sets say: the reserved cores would not stay free.
    if (pinned >= 2) return stop("the game pins its threads to CPUs itself");

    bool changed = false;
    // Ended, or cooled down (the presenter keeps its core while it presents).
    for (int i = 0; i < g_nres; ++i) {
        const Thread* t = find(g_res[i].tid);
        if (!t) {
            release(i--, "ended");
            changed = true;
        } else if (g_res[i].tid != present && t->pct < kKeepPct) {
            release(i--, "cooled down");
            changed = true;
        }
    }
    // The presenter always has a core: the weakest other reservation gives
    // way when none is free.
    // (The same presenter on two samples in a row, as P4: a game presenting
    // from alternating threads would otherwise move the process every second.)
    const bool present_stable = present && present == g_prev_present;
    g_prev_present = present;
    if (Thread* p = present_stable ? find(present) : nullptr) {
        if (reserved_index(present) < 0 && !p->refused && can_reserve(*p, proc_mask)) {
            if (g_nres == g_max_res) {
                const int w = weakest(present);
                if (w >= 0) {
                    release(w, "the presenter's turn");
                    changed = true;
                }
            }
            changed |= g_nres < g_max_res && reserve(*p, true, proc_mask);
        }
    }
    // Then the busiest game threads: a free core, or one swap a second with a
    // reservation clearly less busy.
    for (int round = 0; round < kMaxReserved; ++round) {
        Thread* best = nullptr;
        for (int i = 0; i < g_nthreads; ++i) {
            Thread& t = g_threads[i];
            if (!t.game || t.refused || t.hot < 2 || reserved_index(t.tid) >= 0) continue;
            if (!best || t.pct > best->pct) best = &t;
        }
        if (!best) break;
        if (g_nres == g_max_res) {
            const int w = weakest(present);
            const Thread* wt = w >= 0 ? find(g_res[w].tid) : nullptr;
            if (w < 0 || (wt && wt->pct + kSwapPct > best->pct)) break;
            if (!can_reserve(*best, proc_mask)) continue;  // refused: never a candidate again
            release(w, "a busier thread");
            changed = true;
        }
        if (reserve(*best, false, proc_mask)) changed = true;
        if (g_nres == g_max_res) break;
    }
    if (changed) {
        reapply();
        if (!apply_default()) return stop("process default CPU sets refused");
        logf("core partition: %d cores reserved, the rest of the process on the other CPUs", g_nres);
    }
}
}  // namespace tessera
