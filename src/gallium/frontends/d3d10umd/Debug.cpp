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


void
DebugPrintf(const char *format, ...)
{
    char buf[4096];

    va_list ap;
    va_start(ap, format);
    vsnprintf(buf, sizeof buf, format, ap);
    va_end(ap);

    OutputDebugStringA(buf);
    D3D10UmdTraceWrite(buf);
}


/*
 * D3D10UMD_TRACE=<file>: every DDI entry point (LOG_ENTRYPOINT) and every DebugPrintf line,
 * appended to <file> with the thread id and flushed per line, so the last line names the
 * call a crash happened in. Unset: one getenv per process, then nothing.
 */
static FILE *trace_file;
static INIT_ONCE trace_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION trace_lock;

static BOOL CALLBACK
TraceInit(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
   char path[MAX_PATH];
   DWORD n = GetEnvironmentVariableA("D3D10UMD_TRACE", path, sizeof path);
   if (!n || n >= sizeof path) {
      /* dwm.exe gets no environment of ours: HKLM\SOFTWARE\amdgpu-wddm\DesktopRouter\UmdTrace = 1
       * (REG_DWORD) traces it to C:\ps4gpu-route\umd-dwm-<pid>.txt. */
      char exe[MAX_PATH];
      DWORD flag = 0, size = sizeof flag;
      DWORD len = GetModuleFileNameA(NULL, exe, sizeof exe);
      const char *base = len ? strrchr(exe, '\\') : NULL;
      base = base ? base + 1 : exe;
      n = 0;
      if (len && !_stricmp(base, "dwm.exe") &&
          RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\amdgpu-wddm\\DesktopRouter", "UmdTrace",
                       RRF_RT_REG_DWORD, NULL, &flag, &size) == ERROR_SUCCESS && flag == 1) {
         CreateDirectoryA("C:\\ps4gpu-route", NULL);
         n = (DWORD)snprintf(path, sizeof path, "C:\\ps4gpu-route\\umd-dwm-%lu.txt", GetCurrentProcessId());
      }
   }
   if (n && n < sizeof path) {
      InitializeCriticalSection(&trace_lock);
      trace_file = fopen(path, "a");
   }
   return TRUE;
}

void
D3D10UmdTraceWrite(const char *text)
{
   InitOnceExecuteOnce(&trace_once, TraceInit, NULL, NULL);
   if (!trace_file)
      return;
   EnterCriticalSection(&trace_lock);
   fprintf(trace_file, "[%lu] %s", GetCurrentThreadId(), text);
   size_t n = strlen(text);
   if (!n || text[n - 1] != '\n')
      fputc('\n', trace_file);
   fflush(trace_file);
   LeaveCriticalSection(&trace_lock);
}

bool
D3D10UmdTraceActive(void)
{
   InitOnceExecuteOnce(&trace_once, TraceInit, NULL, NULL);
   return trace_file != NULL;
}

void
D3D10UmdTraceEntry(const char *function)
{
   InitOnceExecuteOnce(&trace_once, TraceInit, NULL, NULL);
   if (trace_file)
      D3D10UmdTraceWrite(function);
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
