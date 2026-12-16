// Problem reports and suggestions sent straight to the developer (the Kaiko's Ports server), and their answers. The
// player presses Send; nothing is ever sent by itself. A sent report gives a receipt (id + secret), kept on this PC
// only: with it MY REPORTS can ask what became of the report, answer a question and add to it.
//   MUA3_PORTS_URL=http://127.0.0.1:<port>/<base>   a test server on this PC. No other address is taken, and automated
//   runs (MUA3_HEADLESS, MUA3_SETUP_PAGE, MUA3_SETUP_SANDBOX) never reach the real server.
#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/common.h"

namespace ports {

constexpr size_t kMaxPictures = 5, kMaxReplyPictures = 3;

struct Picture {
    std::string name;     // shown only: file names are not sent
    std::vector<u8> data; // PNG, JPEG or WebP, 5 MB at most
};
// Reads a picture the player chose. One the server does not take (a BMP screenshot, over 5 MB) becomes a JPEG.
bool LoadPicture(const fs::path& path, Picture& out, std::string& error);

struct Draft {
    bool suggestion = false;
    bool crash = false; // the newest crash is what it is about
    std::string problem, happens, what, before, contact;
    std::vector<Picture> pictures;
};

struct Receipt {
    std::string id, secret, title;
    bool suggestion = false;
    // the server's answer (empty state: not asked yet)
    std::string state, question, note, version, received, what;
    bool editable = false;
    std::string StateText() const; // what the player reads
    bool Asks() const { return state == "needs_info" || state == "replied"; }
};

// One request at a time, on its own thread.
class Client {
public:
    ~Client();
    void Open(const fs::path& receipts); // reads the receipts kept there
    // `build_dir`: for the build log. `lines`: extra lines for report.txt.
    void Send(const Draft& d, const std::string& app_version, const std::vector<std::string>& lines, const fs::path& build_dir);
    void Refresh(); // asks for the state of every report
    // Answers the developer's question (`answer`), or adds to the report.
    void Add(const std::string& id, const std::string& text, const std::vector<Picture>& pictures, bool answer);
    void Wait(); // until the request has ended (the window closes: a sent report's receipt must be kept)

    enum class Job { None, Send, Refresh, Add };
    bool Busy() const { return busy_; }
    std::atomic<float> progress{0};
    struct Outcome { // the last finished request
        Job job = Job::None;
        bool ok = false;
        std::string error;
        int seq = 0; // counts finished requests
    };
    Outcome Last();
    std::vector<Receipt> Receipts(); // newest first

private:
    template <class F>
    void Run(Job job, F&& work);
    bool Save(); // (mutex_ held)
    std::thread thread_;
    std::atomic<bool> busy_{false};
    std::mutex mutex_;
    Outcome last_;
    std::vector<Receipt> receipts_; // oldest first
    fs::path file_;
};

} // namespace ports
