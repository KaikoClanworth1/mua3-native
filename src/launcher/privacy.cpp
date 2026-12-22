#include "launcher/privacy.h"

#include <algorithm>
#include <cstring>

#define SECURITY_WIN32
#include <windows.h>
#include <security.h>

#include "common/common.h"

#pragma comment(lib, "secur32.lib")

namespace privacy {
namespace {

char Low(char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; }
bool Digit(char c) { return c >= '0' && c <= '9'; }
bool Word(char c) { return Digit(c) || (Low(c) >= 'a' && Low(c) <= 'z') || c == '_' || (u8(c) & 0x80); }
bool Is(const std::string& s, size_t at, const char* low) {
    for (; *low; low++, at++)
        if (at >= s.size() || Low(s[at]) != *low)
            return false;
    return true;
}

// \Users\<name>, /Users/<name> and the doubled backslashes of JSON: the length of the name (0: none). `at` is the "u"
// of "users"; *from gets where the name starts.
size_t UserFolder(const std::string& s, size_t at, size_t* from) {
    if (at == 0 || (s[at - 1] != '\\' && s[at - 1] != '/') || !Is(s, at, "users"))
        return 0;
    size_t i = at + 5;
    const size_t slash = i;
    while (i < s.size() && (s[i] == '\\' || s[i] == '/'))
        i++;
    if (i == slash)
        return 0;
    size_t e = i;
    while (e < s.size() && s[e] && !std::strchr("\\/\"<>|:*?\r\n\t;,", s[e]))
        e++;
    *from = i;
    return Is(s, i, "public") && e - i == 6 ? 0 : e - i;
}

// An IPv4 address at `at`: its length, or 0. A driver's version ("31.0.101.2125", "driver 32.0.15.9") is not one.
size_t Ip(const std::string& s, size_t at) {
    if (at && (Word(s[at - 1]) || s[at - 1] == '.'))
        return 0;
    size_t i = at;
    for (int part = 0; part < 4; part++) {
        int v = 0, n = 0;
        while (i < s.size() && Digit(s[i]) && n < 4)
            v = v * 10 + (s[i++] - '0'), n++;
        if (n == 0 || n > 3 || v > 255)
            return 0;
        if (part < 3 && (i >= s.size() || s[i++] != '.'))
            return 0;
    }
    if (i < s.size() && (Word(s[i]) || (s[i] == '.' && i + 1 < s.size() && Digit(s[i + 1]))))
        return 0;
    return at >= 7 && Is(s, at - 7, "driver ") ? 0 : i - at;
}

bool MailChar(char c) { return Word(c) || c == '.' || c == '-' || c == '+' || c == '%'; }

std::string Narrow(const std::wstring& w, UINT cp) {
    const int n = WideCharToMultiByte(cp, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(std::max(n, 0)), 0);
    WideCharToMultiByte(cp, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

} // namespace

std::vector<std::string> LocalNames() {
    std::vector<std::wstring> wide;
    wchar_t b[512];
    DWORD n = 512;
    if (GetUserNameW(b, &n))
        wide.push_back(b);
    n = 512;
    if (GetComputerNameW(b, &n))
        wide.push_back(b);
    n = 512;
    if (GetComputerNameExW(ComputerNameDnsHostname, b, &n))
        wide.push_back(b);
    ULONG un = 512;
    if (GetUserNameExW(NameDisplay, b, &un))
        wide.push_back(b);
    if (const DWORD k = GetEnvironmentVariableW(L"USERPROFILE", b, 512); k && k < 512)
        wide.push_back(fs::path(b).filename().wstring());
    // (CP_ACP is UTF-8 in our programs, utf8.manifest; logs of older versions are in the PC's own code page)
    DWORD ansi = CP_ACP;
    GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER, reinterpret_cast<LPWSTR>(&ansi),
                   sizeof(ansi) / sizeof(wchar_t));
    std::vector<std::string> out;
    for (auto& w : wide)
        for (const UINT cp : {UINT(CP_UTF8), UINT(ansi)}) { // (the logs have both)
            const std::string s = Narrow(w, cp);
            if (w.size() >= 3 && std::find(out.begin(), out.end(), s) == out.end())
                out.push_back(s);
        }
    std::sort(out.begin(), out.end(), [](auto& a, auto& c) { return a.size() > c.size(); }); // ("Ann Lee" before "Ann")
    return out;
}

std::string Redact(const std::string& s, const std::vector<std::string>& names_in) {
    std::vector<std::string> names = names_in;
    for (auto& n : names)
        std::transform(n.begin(), n.end(), n.begin(), Low);
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const char c = Low(s[i]);
        size_t from = 0;
        if (c == 'u')
            if (const size_t n = UserFolder(s, i, &from)) {
                o.append(s, i, from - i);
                o += "<user>";
                i = from + n;
                continue;
            }
        if (Digit(c))
            if (const size_t n = Ip(s, i)) {
                o += "<ip>";
                i += n;
                continue;
            }
        if (c == '@') { // name@host.tld: the name is already in `o`
            size_t e = i + 1, dot = 0;
            while (e < s.size() && MailChar(s[e])) {
                if (s[e] == '.' && e + 1 < s.size() && Word(s[e + 1]) && !Digit(s[e + 1]))
                    dot = e;
                e++;
            }
            size_t keep = o.size();
            while (keep && MailChar(o[keep - 1]))
                keep--;
            if (o.ends_with("<name>"))
                keep = o.size() - 6;
            if (dot > i + 1 && keep < o.size()) {
                o.resize(keep);
                o += "<e-mail>";
                i = e;
                continue;
            }
        }
        if (c == ')' && Is(s, i, ") joined as node ")) { // LAN play: "<ip> (<player>) joined as node 1"
            const size_t nl = o.rfind('\n');
            if (const size_t open = o.find("> (", nl == std::string::npos ? 0 : nl); open != std::string::npos) {
                o.resize(open + 3);
                o += "<player>";
            }
        }
        bool hit = false;
        if (i == 0 || !Word(s[i - 1]))
            for (auto& n : names)
                if (!n.empty() && n[0] == c && Is(s, i, n.c_str()) && (i + n.size() >= s.size() || !Word(s[i + n.size()]))) {
                    o += "<name>";
                    i += n.size();
                    hit = true;
                    break;
                }
        if (!hit)
            o += s[i++];
    }
    return o;
}

} // namespace privacy
