#include "core/thread_name.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__) || defined(__linux__) || defined(__ANDROID__)
#include <pthread.h>
#endif

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace nk::core {

void name_current_thread(const char *name) noexcept {
    if (!name || !*name)
        return;
#if defined(_WIN32)
    wchar_t wide[128];
    char narrow[128];
    std::strncpy(narrow, name, sizeof(narrow) - 1);
    narrow[sizeof(narrow) - 1] = 0;
    if (MultiByteToWideChar(CP_UTF8, 0, narrow, -1, wide, 128) <= 0)
        return;
    /* Looked up, not linked: Windows has it since 10 version 1607, MinGW's headers only lately. */
    using SetDescription = HRESULT(WINAPI *)(HANDLE, PCWSTR);
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    const auto set_description = kernel ? reinterpret_cast<SetDescription>(reinterpret_cast<void *>(
                                              GetProcAddress(kernel, "SetThreadDescription")))
                                        : nullptr;
    if (set_description)
        set_description(GetCurrentThread(), wide);
#elif defined(__APPLE__)
    char narrow[64];
    std::strncpy(narrow, name, sizeof(narrow) - 1);
    narrow[sizeof(narrow) - 1] = 0;
    pthread_setname_np(narrow);
#elif defined(__linux__) || defined(__ANDROID__)
    char narrow[16];
    std::strncpy(narrow, name, sizeof(narrow) - 1);
    narrow[sizeof(narrow) - 1] = 0;
    pthread_setname_np(pthread_self(), narrow);
#endif
}

void name_current_thread_format(const char *format, ...) noexcept {
    char name[128];
    va_list arguments;
    va_start(arguments, format);
    const int length = std::vsnprintf(name, sizeof(name), format, arguments);
    va_end(arguments);
    if (length > 0)
        name_current_thread(name);
}

} // namespace nk::core
