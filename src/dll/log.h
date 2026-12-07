// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace tessera {
// Text log for events (never per frame). No-op until log_open succeeds.
void log_open(const wchar_t* path);
void logf(const char* fmt, ...);
// Process exit: a killed thread may hold the lock; from now on never wait for it.
void log_exiting();
// Host and satellite (host.h): the host writes a finished line (CRLF included)
// to its log; a satellite sends its lines there instead of a file of its own.
void log_raw(const char* line, int n);
void log_sink(void (*sink)(const char* line, int n));
}  // namespace tessera
