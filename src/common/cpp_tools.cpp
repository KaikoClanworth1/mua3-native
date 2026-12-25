#include "common/cpp_tools.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>

#include <windows.h>

namespace common {
namespace {

// Runs a program hidden and returns what it prints.
std::string Output(std::wstring cmd) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0))
        return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    std::string out;
    if (started) {
        char buf[4096];
        DWORD n = 0;
        while (::ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n)
            out.append(buf, n);
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(rd);
    return out;
}

std::vector<VsInstance> List(const wchar_t* extra) {
    const std::string out = Output(L"\"" + (VsInstallerDir() / "vswhere.exe").wstring() + L"\" -all -prerelease -products * " +
                                   extra + L" -format text -utf8");
    std::vector<VsInstance> v;
    size_t at = 0;
    while (at < out.size()) {
        size_t end = out.find('\n', at);
        if (end == std::string::npos)
            end = out.size();
        std::string line = out.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        const size_t c = line.find(": ");
        if (c == std::string::npos)
            continue;
        const std::string key = line.substr(0, c), val = line.substr(c + 2);
        if (key == "instanceId")
            v.emplace_back();
        else if (v.empty())
            continue;
        else if (key == "installationPath")
            v.back().path = fs::u8path(val);
        else if (key == "productId")
            v.back().product = val;
        else if (key == "installationVersion")
            v.back().major = std::atoi(val.c_str());
    }
    return v;
}

} // namespace

fs::path VsInstallerDir() {
    const wchar_t* pf = _wgetenv(L"ProgramFiles(x86)");
    return fs::path(pf ? pf : L"C:\\Program Files (x86)") / "Microsoft Visual Studio" / "Installer";
}

std::vector<VsInstance> ListVisualStudio() {
    std::error_code ec;
    if (!fs::exists(VsInstallerDir() / "vswhere.exe", ec))
        return {};
    auto all = List(L"");
    for (const auto& c : List(L"-requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64"))
        for (auto& a : all)
            if (a.path == c.path)
                a.cpp = true;
    for (auto& a : all) {
        if (!a.cpp)
            continue;
        const fs::path build = a.path / "VC" / "Auxiliary" / "Build";
        if (fs::exists(build / "vcvars64.bat", ec))
            a.vcvars = build / "vcvars64.bat";
        std::ifstream ver(build / "Microsoft.VCToolsVersion.default.txt");
        std::string tools; // 14.51.36248: compiler 19.51
        std::getline(ver, tools);
        int major = 0, minor = 0;
        std::sscanf(tools.c_str(), "%d.%d", &major, &minor);
        a.version = tools.size() > 2 ? "19" + tools.substr(2) : tools; // tools 14.51.x = compiler 19.51.x
        if (major == 14)
            a.minor = minor;
        LOG_INFO("Builder", "C++ tools: {} ({}, MSVC {})", a.path.string(), a.product, a.version);
    }
    return all;
}

int NewestCpp(const std::vector<VsInstance>& all) {
    int best = -1;
    for (int i = 0; i < int(all.size()); i++)
        if (all[i].cpp && !all[i].vcvars.empty() && all[i].minor > (best < 0 ? -1 : all[best].minor))
            best = i;
    return best;
}

fs::path FindClangCl(const fs::path& vcvars) {
    std::vector<fs::path> c;
    if (const wchar_t* e = _wgetenv(L"MUA3_CLANG")) {
        if (std::wstring(e) == L"0")
            return {};
        c.push_back(e);
    }
    const wchar_t* pf = _wgetenv(L"ProgramFiles");
    c.push_back(fs::path(pf ? pf : L"C:\\Program Files") / "LLVM" / "bin" / "clang-cl.exe");
    c.push_back(vcvars.parent_path().parent_path().parent_path() / "Tools" / "Llvm" / "x64" / "bin" / "clang-cl.exe");
    std::error_code ec;
    for (auto& p : c)
        if (fs::exists(p, ec))
            return p;
    return {};
}

} // namespace common
