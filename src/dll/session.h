// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "tessera/session_format.h"

namespace tessera {
// First call (from a hooked export, never DllMain): safe-mode check, data
// dirs, log, session file, writer thread. Returns false when hooks must stay
// off (safe mode tripped or setup failed). Thread-safe, idempotent.
bool session_init();

// Safe mode tripped for this exe (the counter session_init checks), without
// opening the log or creating anything: for DllMain, before any patch.
bool session_safe_mode();

// Vulkan layer in a child process of a host game (it inherited the layer's
// variables): the layer stays off and changes nothing it creates.
bool session_vk_foreign_child();

// Lock-free; callable from any thread. Never blocks, never allocates.
void session_push(TesseraRecord& r);
// wait_us: time the frame limiter waited before this Present; start_wait_us:
// time it held the start of this frame, after the previous Present;
// frame_flags: TESSERA_FRAME_* bits; traced: the chain frame tracing follows
// (pacing_trace_chain). Call right before the real Present. Returns the
// frame's trace index (from 1), 0 when not traced.
uint64_t session_frame(uint32_t wait_us, uint32_t start_wait_us, uint32_t frame_flags, bool traced);
// The traced chain's presenting thread starts its next frame (after the Present returned and
// the limiter's start hold).
void session_frame_start();

// Frame tracing (frame_trace=1): the GPU finishing frame `index`. Returns an
// event to pass to the fence's SetEventOnCompletion, or null (off, or the
// waiter is behind); then exactly one of trace_gpu_commit / trace_gpu_cancel.
// A waiter thread timestamps the event and writes TESSERA_REC_FRAME_GPU.
void* trace_gpu_begin(uint64_t index);
void trace_gpu_commit();
void trace_gpu_cancel();
// The presenting window's monitor refresh rate changed (TESSERA_REC_DISPLAY).
void session_display(int refresh_mhz);

// Per-game data file: <data dir>\<sub>\<exe name>-<path key>.<ext> (same key as
// the safe-mode counter); creates <sub>. out holds MAX_PATH. After session_init.
bool session_data_path(const wchar_t* sub, const wchar_t* ext, wchar_t* out);

// DllMain(DLL_PROCESS_DETACH): final flush, END record, clears the crash counter.
void session_shutdown();
}  // namespace tessera
