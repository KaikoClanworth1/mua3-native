#include "launcher/ports.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>

#include <windows.h>
#include <bcrypt.h>
#include <wincodec.h>
#include <winhttp.h>

#include "launcher/privacy.h"
#include "launcher/report.h"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ole32.lib")

namespace ports {
namespace {

constexpr const char* kServer = "https://sho-ti.me/svr";
constexpr const char* kPort = "mua3";
constexpr size_t kMaxPicture = 5u << 20;
constexpr u64 kMaxZip = 15ull << 20;

// The server's address, or empty with `error` set.
std::string Server(std::string& error) {
    if (const char* t = std::getenv("MUA3_PORTS_URL")) {
        const std::string url = t, local = "http://127.0.0.1:";
        if (url.rfind(local, 0) == 0 && url.find('@') == std::string::npos)
            return url;
        error = "MUA3_PORTS_URL must be a test server on this PC.";
        return {};
    }
    for (const char* test : {"MUA3_HEADLESS", "MUA3_SETUP_PAGE", "MUA3_SETUP_SANDBOX"})
        if (std::getenv(test)) {
            error = "An automated run never sends to the real server.";
            return {};
        }
    return kServer;
}

// ---- JSON, as much as the server's answers need
std::string Quote(const std::string& s) {
    std::string o = "\"";
    for (const char ch : s) {
        const u8 c = u8(ch);
        if (c == '"' || c == '\\')
            o += '\\', o += ch;
        else if (c < 32)
            o += fmt::format("\\u{:04x}", c);
        else
            o += ch;
    }
    return o + "\"";
}

struct Json {
    char type = 'n'; // n(ull) b(ool) #(number) s(tring) a(rray) o(bject)
    std::string text; // a string, or a number / bool as written
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> fields;
    const Json* Get(const char* key) const {
        for (auto& f : fields)
            if (f.first == key)
                return &f.second;
        return nullptr;
    }
    std::string Str(const char* key) const {
        const Json* v = Get(key);
        return v && v->type == 's' ? v->text : std::string();
    }
    bool True(const char* key) const {
        const Json* v = Get(key);
        return v && v->type == 'b' && v->text == "true";
    }
};

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}
    bool Parse(Json& v) {
        if (!Value(v, 0))
            return false;
        Space();
        return i_ == s_.size();
    }

private:
    void Space() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\n' || s_[i_] == '\r' || s_[i_] == '\t'))
            i_++;
    }
    bool Eat(char c) {
        Space();
        if (i_ >= s_.size() || s_[i_] != c)
            return false;
        i_++;
        return true;
    }
    bool Hex(u32& v) {
        v = 0;
        for (int k = 0; k < 4; k++, i_++) {
            const char c = i_ < s_.size() ? char(std::tolower(u8(s_[i_]))) : char(0);
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
                return false;
            v = v * 16 + u32(c <= '9' ? c - '0' : c - 'a' + 10);
        }
        return true;
    }
    static void Utf8(std::string& o, u32 c) {
        if (c < 0x80)
            o += char(c);
        else if (c < 0x800)
            o += char(0xC0 | (c >> 6)), o += char(0x80 | (c & 63));
        else if (c < 0x10000)
            o += char(0xE0 | (c >> 12)), o += char(0x80 | ((c >> 6) & 63)), o += char(0x80 | (c & 63));
        else
            o += char(0xF0 | (c >> 18)), o += char(0x80 | ((c >> 12) & 63)), o += char(0x80 | ((c >> 6) & 63)),
                o += char(0x80 | (c & 63));
    }
    bool String(std::string& o) {
        if (!Eat('"'))
            return false;
        while (i_ < s_.size() && s_[i_] != '"') {
            if (s_[i_] != '\\') {
                o += s_[i_++];
                continue;
            }
            if (++i_ >= s_.size())
                return false;
            const char e = s_[i_++];
            if (e == 'u') {
                u32 c = 0, low = 0;
                if (!Hex(c))
                    return false;
                if (c >= 0xD800 && c < 0xDC00 && s_.compare(i_, 2, "\\u") == 0) {
                    i_ += 2;
                    if (!Hex(low))
                        return false;
                    c = low >= 0xDC00 && low < 0xE000 ? 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00) : 0xFFFD;
                }
                Utf8(o, c >= 0xD800 && c < 0xE000 ? 0xFFFD : c);
            } else {
                o += e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e == 'b' || e == 'f' ? ' ' : e;
            }
        }
        return Eat('"');
    }
    bool Value(Json& v, int depth) {
        Space();
        if (depth > 16 || i_ >= s_.size())
            return false;
        const char c = s_[i_];
        if (c == '"') {
            v.type = 's';
            return String(v.text);
        }
        if (c == '{' || c == '[') {
            const bool object = c == '{';
            const char end = object ? '}' : ']';
            v.type = object ? 'o' : 'a';
            i_++;
            if (Eat(end))
                return true;
            do {
                Json item;
                std::string key;
                if (object && (!String(key) || !Eat(':')))
                    return false;
                if (!Value(item, depth + 1))
                    return false;
                if (object)
                    v.fields.emplace_back(std::move(key), std::move(item));
                else
                    v.items.push_back(std::move(item));
            } while (Eat(','));
            return Eat(end);
        }
        while (i_ < s_.size() && (std::isalnum(u8(s_[i_])) || s_[i_] == '-' || s_[i_] == '+' || s_[i_] == '.'))
            v.text += s_[i_++];
        v.type = v.text == "true" || v.text == "false" ? 'b' : v.text == "null" ? 'n' : '#';
        return !v.text.empty();
    }
    const std::string& s_;
    size_t i_ = 0;
};

// ---- HTTP
struct Answer {
    int status = 0; // 0: no answer
    std::string body;
};

Answer Post(const std::string& url, const std::string& type, const std::string& body, std::atomic<float>* progress) {
    Answer a;
    const std::wstring wide(url.begin(), url.end()), header = L"Content-Type: " + std::wstring(type.begin(), type.end()); // (ASCII)
    wchar_t host[256], path[1024];
    URL_COMPONENTS u{sizeof(u)};
    u.lpszHostName = host, u.dwHostNameLength = 256, u.lpszUrlPath = path, u.dwUrlPathLength = 1024;
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &u))
        return a;
    const bool https = u.nScheme == INTERNET_SCHEME_HTTPS;
    HINTERNET s = WinHttpOpen(L"MUA3Native-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    HINTERNET c = s ? WinHttpConnect(s, host, u.nPort, 0) : nullptr;
    HINTERNET r = c ? WinHttpOpenRequest(c, L"POST", path, nullptr, nullptr, nullptr, https ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    if (r) {
        DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER; // (a report goes to this server or nowhere)
        WinHttpSetOption(r, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof(never));
        WinHttpSetTimeouts(r, 10000, 15000, 120000, 120000);
        bool ok = WinHttpSendRequest(r, header.c_str(), DWORD(-1), nullptr, 0, DWORD(body.size()), 0);
        for (size_t at = 0; ok && at < body.size();) {
            DWORD sent = 0;
            ok = WinHttpWriteData(r, body.data() + at, DWORD(std::min<size_t>(body.size() - at, 64u << 10)), &sent) && sent;
            at += sent;
            if (progress)
                *progress = float(double(at) / double(body.size()));
        }
        // (a server that refuses early closes the upload: its answer can still be there)
        if (WinHttpReceiveResponse(r, nullptr)) {
            DWORD status = 0, n = sizeof(status);
            WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &n, nullptr);
            char buf[4096];
            while (a.body.size() < (4u << 20) && WinHttpReadData(r, buf, sizeof(buf), &n) && n)
                a.body.append(buf, n);
            a.status = int(status);
        } else {
            LOG_WARN("Reports", "no answer from the server (error {})", GetLastError());
        }
    }
    for (HINTERNET h : {r, c, s})
        if (h)
            WinHttpCloseHandle(h);
    return a;
}

// True with the answer in `j`; else the words for the player in `error`.
bool Good(const Answer& a, Json& j, std::string& error) {
    const bool json = Parser(a.body).Parse(j) && j.type == 'o';
    if (a.status == 200 && json && j.True("ok"))
        return true;
    LOG_WARN("Reports", "the server answered {} {}", a.status, json ? j.Str("code") : "(not JSON)");
    if (json && !j.Str("error").empty())
        error = j.Str("error");
    else if (a.status == 0)
        error = "No answer from the server. Check your internet connection, then try again.";
    else if (a.status == 413)
        error = "That is too large to send. Take out a picture, then try again.";
    else
        error = fmt::format("The server can't take it right now (error {}). Please try again in a few minutes.", a.status);
    return false;
}

struct Form {
    std::string edge, body;
    Form() {
        u8 r[18]{};
        BCryptGenRandom(nullptr, r, sizeof(r), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        edge = "----mua3" + common::ToHex(r);
    }
    void Add(const std::string& name, const void* data, size_t size) {
        body += "--" + edge + "\r\nContent-Disposition: form-data; name=\"" + name + "\"; filename=\"" + name + "\"\r\n\r\n";
        body.append(static_cast<const char*>(data), size);
        body += "\r\n";
    }
    void Pictures(const std::vector<Picture>& pics, size_t most) {
        for (size_t i = 0; i < pics.size() && i < most; i++)
            Add(fmt::format("image{}", i), pics[i].data.data(), pics[i].data.size());
    }
    std::string Type() const { return "multipart/form-data; boundary=" + edge; }
    void Finish() { body += "--" + edge + "--\r\n"; }
};

std::string Url(const std::string& server, const char* route) { return server + route + "?port=" + kPort; }

std::string OsVersion() {
    using Fn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW v{sizeof(v)};
    if (auto fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))
        fn(&v);
    return fmt::format("{}.{}.{}", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
}

bool Known(const std::vector<u8>& d) { // PNG, JPEG, WebP
    return d.size() > 12 && (std::memcmp(d.data(), "\x89PNG\r\n\x1a\n", 8) == 0 || std::memcmp(d.data(), "\xff\xd8\xff", 3) == 0 ||
                             (std::memcmp(d.data(), "RIFF", 4) == 0 && std::memcmp(d.data() + 8, "WEBP", 4) == 0));
}

// The picture as a JPEG, `most` pixels wide or high at most.
std::vector<u8> ToJpeg(const fs::path& path, UINT most) {
    std::vector<u8> out;
    IWICImagingFactory* wic = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* conv = nullptr;
    IStream* mem = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fe = nullptr;
    UINT w = 0, h = 0;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) && w && h) {
        const double k = std::min(1.0, double(most) / double(std::max(w, h)));
        const UINT sw = std::max(1u, UINT(w * k)), sh = std::max(1u, UINT(h * k));
        WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(frame, sw, sh, WICBitmapInterpolationModeFant)) &&
            SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(scaler, format, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) &&
            SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) &&
            SUCCEEDED(enc->Initialize(mem, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fe, nullptr)) &&
            SUCCEEDED(fe->Initialize(nullptr)) && SUCCEEDED(fe->SetSize(sw, sh)) && SUCCEEDED(fe->SetPixelFormat(&format)) &&
            SUCCEEDED(fe->WriteSource(conv, nullptr)) && SUCCEEDED(fe->Commit()) && SUCCEEDED(enc->Commit())) {
            STATSTG st{};
            HGLOBAL g = nullptr;
            if (SUCCEEDED(mem->Stat(&st, STATFLAG_NONAME)) && SUCCEEDED(GetHGlobalFromStream(mem, &g)))
                if (const void* p = GlobalLock(g)) {
                    out.assign(static_cast<const u8*>(p), static_cast<const u8*>(p) + st.cbSize.QuadPart);
                    GlobalUnlock(g);
                }
        }
    }
    for (IUnknown* x : std::initializer_list<IUnknown*>{fe, enc, mem, conv, scaler, frame, dec, wic})
        if (x)
            x->Release();
    return out;
}

} // namespace

bool LoadPicture(const fs::path& path, Picture& out, std::string& error) {
    std::error_code ec;
    const u64 size = fs::file_size(path, ec);
    const auto name = path.filename().u8string();
    out.name.assign(name.begin(), name.end());
    out.data.clear();
    if (!ec && size <= kMaxPicture)
        out.data = common::ReadFile(path);
    if (Known(out.data))
        return true;
    for (const UINT most : {3840u, 2560u, 1600u}) {
        out.data = ToJpeg(path, most);
        if (out.data.empty() || out.data.size() <= kMaxPicture)
            break;
    }
    if (!out.data.empty() && out.data.size() <= kMaxPicture)
        return true;
    error = out.name + " can't be read as a picture.";
    out.data.clear();
    return false;
}

std::string Receipt::StateText() const {
    const std::string in = version.empty() ? "" : " in " + version;
    const std::string more = note.empty() ? "." : ": " + note;
    if (state == "looking") return "We're looking at it.";
    if (state == "needs_info") return "We need more information: " + question;
    if (state == "replied") return "Your answer was sent.";
    if (state == "fixed") return (suggestion ? "Done" : "Fixed") + in + more;
    if (state == "planned") return "Planned" + in + more;
    if (state == "not_planned") return "Not planned" + more;
    if (state == "done" || state == "duplicate") return "Closed.";
    if (state == "unknown") return "It was deleted.";
    return state.empty() ? "Sent." : "We have it."; // ("received", and any state this launcher doesn't know)
}

Client::~Client() { Wait(); }

void Client::Wait() {
    if (thread_.joinable())
        thread_.join();
}

Client::Outcome Client::Last() {
    std::lock_guard lk(mutex_);
    return last_;
}

std::vector<Receipt> Client::Receipts() {
    std::lock_guard lk(mutex_);
    return {receipts_.rbegin(), receipts_.rend()};
}

// The receipts file: one report a line, "id <tab> secret <tab> report|suggestion <tab> title".
void Client::Open(const fs::path& file) {
    Wait();
    std::lock_guard lk(mutex_);
    file_ = file;
    receipts_.clear();
    std::ifstream f(file);
    std::string line;
    while (std::getline(f, line)) {
        std::string part[4];
        size_t at = 0;
        int n = 0;
        for (; n < 3; n++) {
            const size_t tab = line.find('\t', at);
            if (tab == std::string::npos)
                break;
            part[n] = line.substr(at, tab - at);
            at = tab + 1;
        }
        if (n < 3)
            continue;
        Receipt r;
        r.id = part[0], r.secret = part[1], r.suggestion = part[2] == "suggestion", r.title = line.substr(at);
        receipts_.push_back(r);
    }
}

bool Client::Save() {
    std::error_code ec;
    fs::create_directories(file_.parent_path(), ec);
    const fs::path tmp = fs::path(file_).concat(".tmp");
    {
        std::ofstream f(tmp, std::ios::trunc);
        for (auto& r : receipts_) {
            std::string title = r.title;
            std::replace_if(title.begin(), title.end(), [](char c) { return u8(c) < 32; }, ' ');
            f << r.id << '\t' << r.secret << '\t' << (r.suggestion ? "suggestion" : "report") << '\t' << title << '\n';
        }
        f.flush();
        if (!f)
            return false;
    }
    fs::rename(tmp, file_, ec);
    return !ec;
}

template <class F>
void Client::Run(Job job, F&& work) {
    if (busy_)
        return;
    Wait();
    busy_ = true;
    progress = 0;
    thread_ = std::thread([this, job, work = std::forward<F>(work)] {
        std::string error;
        bool ok = false;
        try {
            const std::string server = Server(error);
            ok = !server.empty() && work(server, error);
        } catch (const std::exception& e) {
            error = std::string("The report could not be made: ") + e.what();
        }
        {
            std::lock_guard lk(mutex_);
            last_ = {job, ok, error, last_.seq + 1};
        }
        busy_ = false;
    });
}

void Client::Send(const Draft& d, const std::string& app_version, const std::vector<std::string>& lines, const fs::path& build_dir) {
    Run(Job::Send, [=, this](const std::string& server, std::string& error) {
        Form form;
        std::string signature;
        std::vector<u8> zip;
        if (!d.suggestion) {
            const auto names = privacy::LocalNames();
            zip = report::OnlineZip(lines, "game", build_dir, names, kMaxZip);
            signature = privacy::Redact(report::ErrorLine(d.crash), names);
            std::replace_if(signature.begin(), signature.end(), [](char c) { return u8(c) >= 0x80; }, '?'); // (not always UTF-8)
        }
        std::string j = "{\"app\": \"launcher\", \"platform\": \"windows\", \"kind\": ";
        j += d.suggestion ? "\"suggestion\"" : "\"report\"";
        const std::pair<const char*, std::string> fields[] = {
            {"version", app_version}, {"os", OsVersion()}, {"problem", d.problem}, {"happens", d.happens},
            {"what", d.what},         {"before", d.before}, {"contact", d.contact}, {"signature", signature}};
        for (auto& [key, text] : fields)
            if (!text.empty())
                j += ", " + Quote(key) + ": " + Quote(text);
        j += "}";
        form.Add("report", j.data(), j.size());
        if (!zip.empty())
            form.Add("zip", zip.data(), zip.size());
        form.Pictures(d.pictures, kMaxPictures);
        form.Finish();
        LOG_INFO("Reports", "sending a {}: {} bytes, {} pictures", d.suggestion ? "suggestion" : "report", form.body.size(),
                 d.pictures.size());
        Json a;
        if (!Good(Post(Url(server, "/api/reports"), form.Type(), form.body, &progress), a, error))
            return false;
        Receipt r;
        r.id = a.Str("id"), r.secret = a.Str("secret"), r.title = d.problem, r.suggestion = d.suggestion;
        r.state = "received", r.what = d.what;
        if (r.id.empty() || r.secret.empty())
            return true; // (it arrived; there is nothing to keep)
        std::lock_guard lk(mutex_);
        receipts_.push_back(r);
        if (!Save())
            LOG_ERROR("Reports", "the receipt could not be kept in {}", file_.string());
        LOG_INFO("Reports", "sent: {}", r.id);
        return true;
    });
}

void Client::Refresh() {
    Run(Job::Refresh, [this](const std::string& server, std::string& error) {
        std::vector<Receipt> all = Receipts(); // (newest first; the server takes 100)
        if (all.size() > 100)
            all.resize(100);
        if (all.empty())
            return true;
        std::string j = "{\"reports\": [";
        for (size_t i = 0; i < all.size(); i++)
            j += (i ? ", " : "") + std::string("{\"id\": ") + Quote(all[i].id) + ", \"secret\": " + Quote(all[i].secret) + "}";
        Json a;
        if (!Good(Post(Url(server, "/api/reports/status"), "application/json", j + "]}", nullptr), a, error))
            return false;
        const Json* list = a.Get("reports");
        if (!list)
            return true;
        std::lock_guard lk(mutex_);
        for (auto& v : list->items)
            for (auto& r : receipts_)
                if (r.id == v.Str("id")) {
                    r.state = v.Str("state"), r.question = v.Str("question"), r.note = v.Str("note"), r.version = v.Str("version");
                    r.received = v.Str("received"), r.what = v.Str("what"), r.editable = v.True("editable");
                }
        return true;
    });
}

void Client::Add(const std::string& id, const std::string& text, const std::vector<Picture>& pictures, bool answer) {
    Run(Job::Add, [=, this](const std::string& server, std::string& error) {
        std::string secret;
        for (auto& r : Receipts())
            if (r.id == id)
                secret = r.secret;
        Form form;
        std::string j = "{\"id\": " + Quote(id) + ", \"secret\": " + Quote(secret);
        if (!text.empty() || answer)
            j += std::string(", \"") + (answer ? "text" : "what") + "\": " + Quote(text);
        j += "}";
        form.Add("report", j.data(), j.size());
        form.Pictures(pictures, answer ? kMaxReplyPictures : kMaxPictures);
        form.Finish();
        Json a;
        if (!Good(Post(Url(server, answer ? "/api/reports/reply" : "/api/reports/edit"), form.Type(), form.body, &progress), a, error))
            return false;
        std::lock_guard lk(mutex_);
        for (auto& r : receipts_)
            if (r.id == id) {
                if (answer)
                    r.state = "replied";
                else if (!text.empty())
                    r.what += "\n" + text;
            }
        return true;
    });
}

} // namespace ports
