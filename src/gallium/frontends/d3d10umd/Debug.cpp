#include "Debug.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>


#if MESA_DEBUG

unsigned st_debug = 0;

static const
struct debug_named_value st_debug_flags[] = {
   {"oldtexops", ST_DEBUG_OLD_TEX_OPS, "oldtexops"},
   {"tgsi", ST_DEBUG_TGSI, "tgsi"},
   DEBUG_NAMED_VALUE_END
};
void
st_debug_parse(void)
{
   st_debug = debug_get_flags_option("ST_DEBUG", st_debug_flags, st_debug);
}

#elif defined(D3D10UMD_HW_SCREEN)

/* Hardware (NIR) drivers: D3D10 SAMPLE* opcodes go through tgsi_to_nir's ttn_sample (separate
 * texture and sampler units). ST_DEBUG_OLD_TEX_OPS (classic TEX ops, one unit for both) stays
 * available for comparison. */
unsigned st_debug = 0;

#endif


/*
 * Log channels (c) 2026 the ps4-uefi authors, MIT:
 *   trace   every DDI entry point and DebugPrintf line. D3D10UMD_TRACE=<file>, or for dwm.exe
 *           HKLM\SOFTWARE\amdgpu-wddm\DesktopRouter\UmdTrace = 1 -> C:\ps4gpu-route\umd-dwm-<pid>.txt.
 *           Synchronous and heavy: diagnosis only.
 *   perf    one line per 10 s / 60 presents (WddmSurface.cpp). D3D10UMD_PERF=<file>, or for dwm.exe
 *           UmdPerf = 1 -> C:\ps4gpu-route\umd-perf-dwm-<pid>.txt.
 *   errors  always on, opened at the first error only: every SetError and every failing DXGI DDI
 *           return, C:\ps4gpu-route\umd-errors-<exe>-<pid>.txt, at most 1000 lines.
 * When a channel is off its check is one load of a static variable.
 */
struct LogChannel {
   volatile LONG state; /* -1 unknown, 0 off, 1 on */
   CRITICAL_SECTION lock;
   FILE *file;
   unsigned lines;
};
static LogChannel trace_ch = {-1}, perf_ch = {-1}, error_ch = {-1};
static SRWLOCK init_lock = SRWLOCK_INIT;

static const char *
ExeBaseName(char *buf, DWORD size)
{
   DWORD len = GetModuleFileNameA(NULL, buf, size);
   const char *base = len ? strrchr(buf, '\\') : NULL;
   return base ? base + 1 : (len ? buf : "unknown");
}

static bool
DwmFlag(const char *name)
{
   char exe[MAX_PATH];
   DWORD flag = 0, size = sizeof flag;
   return !_stricmp(ExeBaseName(exe, sizeof exe), "dwm.exe") &&
          RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\amdgpu-wddm\\DesktopRouter", name, RRF_RT_REG_DWORD, NULL,
                       &flag, &size) == ERROR_SUCCESS && flag == 1;
}

static void
ChannelOpen(LogChannel *ch, const char *path)
{
   InitializeCriticalSection(&ch->lock);
   if (path) {
      CreateDirectoryA("C:\\ps4gpu-route", NULL);
      ch->file = fopen(path, "a");
   }
   InterlockedExchange(&ch->state, ch->file ? 1 : 0);
}

static bool
ChannelOn(LogChannel *ch, const char *env, const char *flag, const char *dwm_name)
{
   LONG st = ch->state;
   if (st >= 0)
      return st == 1;
   AcquireSRWLockExclusive(&init_lock);
   if (ch->state < 0) {
      char path[MAX_PATH];
      DWORD n = env ? GetEnvironmentVariableA(env, path, sizeof path) : 0;
      if (n && n < sizeof path)
         ChannelOpen(ch, path);
      else if (flag && DwmFlag(flag)) {
         snprintf(path, sizeof path, "C:\\ps4gpu-route\\%s-%lu.txt", dwm_name, GetCurrentProcessId());
         ChannelOpen(ch, path);
      } else {
         InitializeCriticalSection(&ch->lock);
         InterlockedExchange(&ch->state, 0);
      }
   }
   ReleaseSRWLockExclusive(&init_lock);
   return ch->state == 1;
}

static void
ChannelWrite(LogChannel *ch, const char *text, unsigned max_lines)
{
   EnterCriticalSection(&ch->lock);
   if (ch->file && (!max_lines || ch->lines < max_lines)) {
      ch->lines++;
      fprintf(ch->file, "[%lu %lu] %s", GetCurrentThreadId(), GetTickCount(), text);
      size_t n = strlen(text);
      if (!n || text[n - 1] != '\n')
         fputc('\n', ch->file);
      fflush(ch->file);
   }
   LeaveCriticalSection(&ch->lock);
}

void
D3D10UmdTraceWrite(const char *text)
{
   if (ChannelOn(&trace_ch, "D3D10UMD_TRACE", "UmdTrace", "umd-dwm"))
      ChannelWrite(&trace_ch, text, 0);
}

bool
D3D10UmdTraceActive(void)
{
   return ChannelOn(&trace_ch, "D3D10UMD_TRACE", "UmdTrace", "umd-dwm");
}

void
D3D10UmdTraceEntry(const char *function)
{
   if (trace_ch.state == 0)
      return;
   D3D10UmdTraceWrite(function);
}

bool
D3D10UmdPerfActive(void)
{
   return ChannelOn(&perf_ch, "D3D10UMD_PERF", "UmdPerf", "umd-perf-dwm");
}

void
D3D10UmdPerfPrintf(const char *format, ...)
{
   if (!D3D10UmdPerfActive() && !D3D10UmdTraceActive())
      return;
   char buf[2048];
   va_list ap;
   va_start(ap, format);
   vsnprintf(buf, sizeof buf, format, ap);
   va_end(ap);
   if (perf_ch.state == 1)
      ChannelWrite(&perf_ch, buf, 0);
   if (trace_ch.state == 1)
      ChannelWrite(&trace_ch, buf, 0);
}

void
D3D10UmdErrorPrintf(const char *format, ...)
{
   if (error_ch.state < 0) {
      AcquireSRWLockExclusive(&init_lock);
      if (error_ch.state < 0) {
         char exe[MAX_PATH], path[MAX_PATH];
         snprintf(path, sizeof path, "C:\\ps4gpu-route\\umd-errors-%s-%lu.txt", ExeBaseName(exe, sizeof exe),
                  GetCurrentProcessId());
         ChannelOpen(&error_ch, path);
      }
      ReleaseSRWLockExclusive(&init_lock);
   }
   char buf[1024];
   va_list ap;
   va_start(ap, format);
   vsnprintf(buf, sizeof buf, format, ap);
   va_end(ap);
   if (error_ch.state == 1)
      ChannelWrite(&error_ch, buf, 1000);
   if (trace_ch.state == 1)
      ChannelWrite(&trace_ch, buf, 0);
}

void
DebugPrintf(const char *format, ...)
{
    if (!D3D10UmdTraceActive())
       return; /* off: nothing formatted, nothing sent to OutputDebugString */
    char buf[4096];

    va_list ap;
    va_start(ap, format);
    vsnprintf(buf, sizeof buf, format, ap);
    va_end(ap);

    OutputDebugStringA(buf);
    ChannelWrite(&trace_ch, buf, 0);
}


/**
 * Produce a human readable message from HRESULT.
 *
 * @sa http://msdn.microsoft.com/en-us/library/ms679351(VS.85).aspx
 */
void
CheckHResult(HRESULT hr, const char *function, unsigned line)
{
   if (FAILED(hr)) {
      LPSTR lpMessageBuffer = NULL;

      FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER |
                     FORMAT_MESSAGE_FROM_SYSTEM,
                     NULL,
                     hr,
                     MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                     (LPSTR)&lpMessageBuffer,
                     0,
                     NULL);

      DebugPrintf("%s: %u: 0x%08lX: %s", function, line, hr, lpMessageBuffer);

      LocalFree(lpMessageBuffer);
   }
}


void
AssertFail(const char *expr,
           const char *file,
           unsigned line,
           const char *function)
{
   DebugPrintf("%s:%u:%s: Assertion `%s' failed.\n", file, line, function, expr);
#if defined(__GNUC__)
   __asm("int3");
#elif defined(_MSC_VER)
   __debugbreak();
#else
   DebugBreak();
#endif
}
