#include "host_diagnostics.h"

#include <chrono>
#include <cstdio>
#include <thread>

namespace {
/* Unbuffered ucrt stderr issues one WriteFile per character when redirected,
   which stalled frames. Crash reporters and recomp_stop flush explicitly;
   the flusher bounds what a hang or hard kill can lose. */
void bufferStderr()
{
    setvbuf(stderr, nullptr, _IOFBF, 1 << 16);
    std::thread([] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            std::fflush(stderr);
        }
    }).detach();
}
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace {
/* ASLR makes a bare address useless in a user's log, so the crash line names
   the module holding it. The wide calls copy the loader's own path without
   the heap, which the crash may have broken. Not inlined, so the path buffer
   is not on the filter's own frame. */
__declspec(noinline) HMODULE findModule(const void *address, char *name, size_t size)
{
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(address), &module)) {
        return nullptr;
    }
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (length == 0u || length >= MAX_PATH) return module;
    DWORD start = length;
    while (start != 0u && path[start - 1u] != L'\\') {
        --start;
    }
    size_t out = 0u;
    for (DWORD i = start; i < length && out + 1u < size; ++i) {
        name[out++] = path[i] < 0x80 ? static_cast<char>(path[i]) : '?';
    }
    name[out] = '\0';
    return module;
}

LONG CALLBACK reportUnhandledException(EXCEPTION_POINTERS *info)
{
    const EXCEPTION_RECORD *record = info->ExceptionRecord;
    HMODULE module = nullptr;
    char name[64] = "?";
    // An overflowed stack has no room for the lookup's path buffer and calls.
    if (record->ExceptionCode != EXCEPTION_STACK_OVERFLOW)
        module = findModule(record->ExceptionAddress, name, sizeof name);
    const unsigned long long offset = module != nullptr
        ? static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(record->ExceptionAddress) -
              reinterpret_cast<ULONG_PTR>(module))
        : 0ull;
    char access[64] = "";
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2u) {
        const ULONG_PTR kind = record->ExceptionInformation[0];
        std::snprintf(access, sizeof access, " access=%s target=0x%llx",
            kind == 0u ? "read" : kind == 1u ? "write" : kind == 8u ? "execute" : "unknown",
            static_cast<unsigned long long>(record->ExceptionInformation[1]));
    }
    /* One call, so another thread's output cannot land inside the line. */
    std::fprintf(stderr,
        "recomp host: event=host-crash kind=unhandled-exception"
        " exception_code=0x%08lx address=%p module=%s offset=0x%llx thread=%lu%s"
        " expectation_applied=false\n",
        static_cast<unsigned long>(record->ExceptionCode), record->ExceptionAddress,
        name, offset, static_cast<unsigned long>(GetCurrentThreadId()), access);
    std::fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}
}
#endif

#if defined(_MSC_VER) && defined(_DEBUG)

#include "runtime.h"

#include <crtdbg.h>
#include <dbghelp.h>
#include <rtcapi.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace {

constexpr int kGeneratedFramesReported = 8;

/* Runtime checks name only the offending variable, so the raising generated
   function is recovered from the host backtrace instead. */
void reportGeneratedFrames()
{
    void *frames[32];
    const USHORT captured =
        CaptureStackBackTrace(0u, 32u, frames, nullptr);
    const HANDLE process = GetCurrentProcess();
    unsigned char storage[sizeof(SYMBOL_INFO) + 256u] = {0};
    SYMBOL_INFO *symbol = reinterpret_cast<SYMBOL_INFO *>(storage);
    int reported = 0;

    symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
    symbol->MaxNameLen = 255u;
    for (USHORT i = 0u; i < captured && reported < kGeneratedFramesReported;
         ++i) {
        DWORD64 displacement = 0u;

        if (!SymFromAddr(
                process,
                reinterpret_cast<DWORD64>(frames[i]),
                &displacement,
                symbol)) {
            continue;
        }
        if (std::strncmp(symbol->Name, "report", 6) == 0 ||
            std::strncmp(symbol->Name, "_RTC", 4) == 0 ||
            std::strncmp(symbol->Name, "failwith", 8) == 0) {
            continue; /* this reporter's own frames */
        }
        std::fprintf(
            stderr,
            "%s%s+0x%llx",
            reported == 0 ? " frames=" : "<-",
            symbol->Name,
            static_cast<unsigned long long>(displacement));
        ++reported;
    }
    if (reported == 0) {
        std::fprintf(stderr, " frames=<unresolved>");
    }
}

const char *exceptionName(DWORD code)
{
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation";
    case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
    case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
    default: return "exception";
    }
}

LONG CALLBACK reportObservedException(EXCEPTION_POINTERS *info)
{
    const DWORD code = info->ExceptionRecord->ExceptionCode;

    if (code != EXCEPTION_ACCESS_VIOLATION &&
        code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_PRIV_INSTRUCTION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    std::fprintf(
        stderr,
        "recomp host: event=exception-observed terminal=unknown %s (0x%08lx) at 0x%p",
        exceptionName(code),
        static_cast<unsigned long>(code),
        info->ExceptionRecord->ExceptionAddress);
    if (code == EXCEPTION_ACCESS_VIOLATION &&
        info->ExceptionRecord->NumberParameters >= 2u) {
        std::fprintf(
            stderr,
            " %s 0x%p",
            info->ExceptionRecord->ExceptionInformation[0] == 8u
                ? "executing"
                : (info->ExceptionRecord->ExceptionInformation[0] != 0u
                       ? "writing"
                       : "reading"),
            reinterpret_cast<void *>(
                info->ExceptionRecord->ExceptionInformation[1]));
    }
    reportGeneratedFrames();
    std::fprintf(
        stderr,
        " esp=0x%08lx ebp=0x%08lx dispatch=0x%08lx\n",
        static_cast<unsigned long>(recomp_runtime.registers.esp),
        static_cast<unsigned long>(recomp_runtime.registers.ebp),
        static_cast<unsigned long>(recomp_last_dispatch_address));
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

int __cdecl reportRuntimeCheck(
    int errorType,
    const wchar_t *filename,
    int line,
    const wchar_t *module,
    const wchar_t *format,
    ...)
{
    wchar_t message[512];
    va_list arguments;

    va_start(arguments, format);
    _vsnwprintf_s(message, _TRUNCATE, format, arguments);
    va_end(arguments);

    std::fprintf(
        stderr,
        "recomp host: event=runtime-check terminal=false runtime check %d in %ls:%d module=%ls: %ls",
        errorType,
        filename != nullptr ? filename : L"<unknown>",
        line,
        module != nullptr ? module : L"<unknown>",
        message);
    std::fflush(stderr);
    reportGeneratedFrames();
    std::fprintf(
        stderr,
        " esp=0x%08lx ebp=0x%08lx dispatch=0x%08lx\n",
        static_cast<unsigned long>(recomp_runtime.registers.esp),
        static_cast<unsigned long>(recomp_runtime.registers.ebp),
        static_cast<unsigned long>(recomp_last_dispatch_address));

    /* Report without breaking so one guarded run collects every site. */
    return 0;
}

} // namespace

void recomp_install_host_diagnostics(void)
{
    bufferStderr();
#ifdef _WIN32
    SetUnhandledExceptionFilter(reportUnhandledException);
#endif
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    const int reports[] = {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT};
    for (int report : reports) {
        _CrtSetReportMode(report, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(report, _CRTDBG_FILE_STDERR);
    }
    _RTC_SetErrorFuncW(reportRuntimeCheck);
    AddVectoredExceptionHandler(1u, reportObservedException);
}

#else

#include <cstdio>

void recomp_install_host_diagnostics(void)
{
    bufferStderr();
#ifdef _WIN32
    SetUnhandledExceptionFilter(reportUnhandledException);
#endif
}

#endif
