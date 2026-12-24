// Android build only: included ahead of every C++ file (android/CMakeLists.txt). The Microsoft C runtime names the
// shared code uses, over bionic's.
#pragma once
#ifdef __cplusplus
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>

inline int localtime_s(std::tm* out, const std::time_t* t) { return localtime_r(t, out) ? 0 : errno; }
inline int gmtime_s(std::tm* out, const std::time_t* t) { return gmtime_r(t, out) ? 0 : errno; }
inline std::time_t _mkgmtime(std::tm* t) { return timegm(t); }
// Seconds west of UTC, as the Microsoft runtime counts it.
inline int _get_timezone(long* seconds) {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    *seconds = -(local.tm_gmtoff - (local.tm_isdst > 0 ? 3600 : 0));
    return 0;
}
inline int _stricmp(const char* a, const char* b) { return strcasecmp(a, b); }
inline int _strnicmp(const char* a, const char* b, size_t n) { return strncasecmp(a, b, n); }
inline int _putenv_s(const char* name, const char* value) { return setenv(name, value, 1); }
#endif
