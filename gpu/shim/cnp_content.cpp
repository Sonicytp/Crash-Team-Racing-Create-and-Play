// SPDX-License-Identifier: GPL-2.0-or-later
// Create and Play: the in-game Custom Content screen.
//
// Opened from the main menu's Custom Content entry (below Pit Stop) or from the overlay's menu
// (Insert / L3+R3 > Custom Content), it is drawn by bbport_overlay.cpp in place of its settings
// window, with the same input handling: while it shows, the game gets no input.
//
//   - Tabs by category (Characters, Tracks, Kart Pieces, Skins, ...), a search box and an order, a
//     grid of the hub's content with Install, Play (from the cloud) and Uninstall.
//   - Upload Content, at the top right: the mods in the mods folder, each labelled with what it is
//     (Character, Track, Kart Piece...: scripts/cnp_classify.py), a name, a category, a description
//     and, for racers, the fallback racer players see when they do not have it; then Upload.
//   - Settings: the hub's address, custom racers in public lobbies (shown, or each one's fallback),
//     the fallback for racers this game does not have, the lobby cache and its size.
//
// Every action runs scripts/cnp_client.py (BB_CNP_PYTHON, BB_CNP_CLIENT, BB_CNP_DATA: set by run.py,
// scripts/cnp_launch.py) on a worker thread and reads the one JSON object it prints; "@progress"
// lines it writes meanwhile move the progress bar. Nothing here touches the network or the mods
// folder itself. New content is mounted at the next start: the screen offers to restart.
#include "cnp_content.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h" // RegisterUserTexture

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace BbOverlay { // bbport_overlay.h (not included: it brings the Vulkan headers)
bool DecodeImage(const unsigned char* png, size_t size, std::vector<unsigned char>& rgba, int width, int height);
}
extern "C" void runtime_restart(void);                            // bb-probe (probe.c)
extern "C" int runtime_room_members(char out[][24], int max);     // src/runtime_public_itemless.c
extern "C" void runtime_cnp_roster(const char names[][24], int count); // src/runtime_cnp.c

namespace CnpContent {
namespace {

// ---- a small JSON reader: the client's one-object answers ----
struct Json {
    enum Kind { Null, Bool, Number, String, Array, Object } kind = Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::vector<Json> a;             // an array's values, or an object's (by keys[i])
    std::vector<std::string> keys;   // an object's keys

    const Json& operator[](std::string_view key) const {
        static const Json none;
        if (kind == Object)
            for (size_t k = 0; k < keys.size() && k < a.size(); ++k)
                if (keys[k] == key) return a[k];
        return none;
    }
    std::string str(std::string_view key, const char* fallback = "") const {
        const Json& v = (*this)[key];
        return v.kind == String ? v.s : std::string(fallback);
    }
    double num(std::string_view key, double fallback = 0.0) const {
        const Json& v = (*this)[key];
        return v.kind == Number ? v.n : fallback;
    }
    bool flag(std::string_view key) const {
        const Json& v = (*this)[key];
        return v.kind == Bool ? v.b : (v.kind == Number && v.n != 0.0);
    }
    std::vector<std::string> strings(std::string_view key) const {
        std::vector<std::string> out;
        const Json& list = (*this)[key];
        if (list.kind == Array)
            for (const Json& v : list.a)
                if (v.kind == String) out.push_back(v.s);
        return out;
    }
    const std::vector<Json>& items(std::string_view key) const {
        static const std::vector<Json> none;
        const Json& list = (*this)[key];
        return list.kind == Array ? list.a : none;
    }
};

struct JsonReader {
    std::string_view t;
    size_t i = 0;
    int depth = 0;

    void Space() {
        while (i < t.size() && (t[i] == ' ' || t[i] == '\n' || t[i] == '\r' || t[i] == '\t')) ++i;
    }
    bool Literal(std::string_view word) {
        if (t.substr(i, word.size()) != word) return false;
        i += word.size();
        return true;
    }
    static void Utf8(std::string& out, unsigned cp) {
        if (cp < 0x80) out += char(cp);
        else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F));
        } else {
            out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 0x3F));
            out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F));
        }
    }
    bool Hex4(unsigned& cp) {
        if (i + 4 > t.size()) return false;
        cp = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = t[i++];
            cp <<= 4;
            if (c >= '0' && c <= '9') cp |= unsigned(c - '0');
            else if (c >= 'a' && c <= 'f') cp |= unsigned(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') cp |= unsigned(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool Text(std::string& out) {
        if (i >= t.size() || t[i] != '"') return false;
        ++i;
        while (i < t.size()) {
            const char c = t[i++];
            if (c == '"') return true;
            if (c != '\\') { out += c; continue; }
            if (i >= t.size()) return false;
            const char e = t[i++];
            switch (e) {
            case '"': case '\\': case '/': out += e; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                unsigned cp;
                if (!Hex4(cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00 && t.substr(i, 2) == "\\u") {
                    i += 2;
                    unsigned low;
                    if (!Hex4(low)) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                }
                Utf8(out, cp);
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    bool Value(Json& v) {
        if (++depth > 32) return false;
        Space();
        bool ok = false;
        if (i >= t.size()) ok = false;
        else if (t[i] == '{') {
            v.kind = Json::Object;
            ++i;
            Space();
            if (i < t.size() && t[i] == '}') { ++i; ok = true; }
            else for (;;) {
                std::string key;
                Space();
                if (!Text(key)) break;
                Space();
                if (i >= t.size() || t[i++] != ':') break;
                Json item;
                if (!Value(item)) break;
                v.keys.push_back(std::move(key));
                v.a.push_back(std::move(item));
                Space();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == '}') { ++i; ok = true; }
                break;
            }
        } else if (t[i] == '[') {
            v.kind = Json::Array;
            ++i;
            Space();
            if (i < t.size() && t[i] == ']') { ++i; ok = true; }
            else for (;;) {
                Json item;
                if (!Value(item)) break;
                v.a.push_back(std::move(item));
                Space();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == ']') { ++i; ok = true; }
                break;
            }
        } else if (t[i] == '"') {
            v.kind = Json::String;
            ok = Text(v.s);
        } else if (Literal("true")) { v.kind = Json::Bool; v.b = true; ok = true; }
        else if (Literal("false")) { v.kind = Json::Bool; ok = true; }
        else if (Literal("null")) { ok = true; }
        else {
            const size_t start = i;
            while (i < t.size() && std::strchr("+-0123456789.eE", t[i])) ++i;
            if (i > start) {
                v.kind = Json::Number;
                v.n = std::strtod(std::string(t.substr(start, i - start)).c_str(), nullptr);
                ok = true;
            }
        }
        --depth;
        return ok;
    }
};

bool ParseJson(std::string_view text, Json& out) {
    JsonReader r{text};
    if (!r.Value(out)) return false;
    r.Space();
    return r.i == text.size();
}

// ---- running the client ----
const char* Env(const char* key) {
    const char* v = std::getenv(key);
    return v && *v ? v : nullptr;
}

bool ClientAvailable() {
    return Env("BB_CNP_PYTHON") && Env("BB_CNP_CLIENT") && Env("BB_CNP_DATA");
}

#ifdef _WIN32
std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

// One argument as CommandLineToArgvW reads it back.
std::wstring QuoteArg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    for (size_t i = 0;; ++i) {
        size_t slashes = 0;
        while (i < arg.size() && arg[i] == L'\\') { ++i; ++slashes; }
        if (i == arg.size()) { out.append(slashes * 2, L'\\'); break; }
        if (arg[i] == L'"') { out.append(slashes * 2 + 1, L'\\'); out += L'"'; }
        else { out.append(slashes, L'\\'); out += arg[i]; }
    }
    return out + L"\"";
}
#else
std::string QuoteArg(const std::string& arg) {
    std::string out = "'";
    for (char c : arg) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}
#endif

/// Runs `cnp_client.py --data <data> <args...>`: each output line to on_line, and the JSON object
/// it ended with (an {"error"} object when it could not run or said nothing readable).
Json RunClient(const std::vector<std::string>& args, const std::function<void(const std::string&)>& on_line) {
    Json result;
    if (!ClientAvailable()) {
        ParseJson(R"cnp({"error":"Create and Play is not set up for this session: start the game from the Create and Play launcher."})cnp",
                  result);
        return result;
    }
    std::vector<std::string> argv = {Env("BB_CNP_PYTHON"), "-X", "utf8", Env("BB_CNP_CLIENT"), "--data", Env("BB_CNP_DATA")};
    argv.insert(argv.end(), args.begin(), args.end());
    std::string output, pending;
    auto feed = [&](const char* data, size_t size) {
        pending.append(data, size);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            pending.erase(0, nl + 1);
            if (!line.empty() && line[0] == '{') output = line;
            on_line(line);
        }
    };
#ifdef _WIN32
    std::wstring command;
    for (const auto& a : argv) command += (command.empty() ? L"" : L" ") + QuoteArg(Widen(a));
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE read_end = nullptr, write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &sa, 0)) {
        ParseJson(R"cnp({"error":"could not start the Create and Play client (pipe)"})cnp", result);
        return result;
    }
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = write_end;
    si.hStdError = write_end;
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                        nullptr, &si, &pi);
    CloseHandle(write_end);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(read_end);
        ParseJson(R"cnp({"error":"could not start the Create and Play client (Python)"})cnp", result);
        return result;
    }
    char buffer[4096];
    DWORD got = 0;
    while (ReadFile(read_end, buffer, sizeof buffer, &got, nullptr) && got) feed(buffer, got);
    WaitForSingleObject(pi.hProcess, 30000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(read_end);
#else
    std::string command;
    for (const auto& a : argv) command += (command.empty() ? "" : " ") + QuoteArg(a);
    command += " 2>&1";
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) {
        ParseJson(R"cnp({"error":"could not start the Create and Play client"})cnp", result);
        return result;
    }
    char buffer[4096];
    size_t got;
    while ((got = std::fread(buffer, 1, sizeof buffer, pipe)) > 0) feed(buffer, got);
    pclose(pipe);
#endif
    if (!pending.empty()) feed("\n", 1);
    if (output.empty() || !ParseJson(output, result) || result.kind != Json::Object) {
        result = Json{};
        ParseJson(R"cnp({"error":"the Create and Play client gave no answer (see the game's log)"})cnp", result);
    }
    return result;
}

// ---- what the screen shows (state_mutex) ----
struct Item {
    std::string id, name, owner, description, category, label, state, fallback;
    double size = 0, downloads = 0;
    bool has_code = false, lobby_safe = false, update = false, thumb = false;
    std::vector<std::string> racers, kart_parts;
};
struct LocalMod {
    std::string source, name, category, label, uploaded, downloaded;
    std::vector<std::string> tags, racers, tracks, conflicts, problems, kart_parts;
    bool has_code = false, lobby_safe = false;
    double size = 0;
};
struct Thumb {
    int state = 0; // 0 not asked, 1 loading, 2 decoded, 3 none/failed
    std::vector<unsigned char> rgba;
    std::unique_ptr<ImTextureData> texture; // present thread
};
constexpr int kThumb = 192;
constexpr int kMaxThumbs = 160;

std::mutex state_mutex;
struct State {
    bool status_known = false, online = false, allow_code = false;
    std::string hub, account, hub_error, hub_name;
    std::string public_custom = "show", default_fallback = "DriverCrash";
    double cache_mb = 4096;
    bool lobby_download = true;
    std::vector<std::string> fallbacks;
    std::vector<Item> items;
    int total = 0, page = 1;
    bool listing = false;
    std::string list_error;
    std::vector<LocalMod> local;
    bool local_loading = false, local_known = false;
    std::string local_error, mods_folder;
    bool busy = false;
    std::string busy_text;
    int progress = -1;
    std::string message;
    bool message_error = false;
    bool restart_pending = false;
    std::string last_upload_id;
    std::map<std::string, Thumb> thumbs;
} st;

// ---- two worker lanes: actions, and pictures ----
struct Lane {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::function<void()>> jobs;
    std::thread thread;
    bool started = false;

    void Push(std::function<void()> job, bool front = false) {
        {
            std::scoped_lock lock{m};
            if (!started) {
                started = true;
                thread = std::thread([this] {
                    for (;;) {
                        std::function<void()> next;
                        {
                            std::unique_lock lock{m};
                            cv.wait(lock, [this] { return !jobs.empty(); });
                            next = std::move(jobs.front());
                            jobs.pop_front();
                        }
                        next();
                    }
                });
                thread.detach();
            }
            if (front) jobs.push_front(std::move(job));
            else jobs.push_back(std::move(job));
        }
        cv.notify_one();
    }
};
Lane actions, pictures;

void SetMessage(const std::string& text, bool error) {
    std::scoped_lock lock{state_mutex};
    st.message = text;
    st.message_error = error;
}

/// One action: busy while it runs, its progress lines shown, then `done` with the answer.
void Action(const std::string& busy_text, std::vector<std::string> args, std::function<void(const Json&)> done) {
    {
        std::scoped_lock lock{state_mutex};
        if (st.busy) return; // one at a time: the buttons are disabled meanwhile
        st.busy = true;
        st.busy_text = busy_text;
        st.progress = -1;
    }
    actions.Push([busy_text, args = std::move(args), done = std::move(done)] {
        Json r = RunClient(args, [](const std::string& line) {
            int percent;
            char kind[32];
            if (std::sscanf(line.c_str(), "@progress %31s %d", kind, &percent) == 2) {
                std::scoped_lock lock{state_mutex};
                st.progress = std::clamp(percent, 0, 100);
            }
        });
        if (const std::string error = r.str("error"); !error.empty()) SetMessage(error, true);
        else done(r);
        std::scoped_lock lock{state_mutex};
        st.busy = false;
        st.progress = -1;
    });
}

Item ItemFrom(const Json& j) {
    Item it;
    it.id = j.str("id");
    it.name = j.str("name");
    it.owner = j.str("owner");
    it.description = j.str("description");
    it.category = j.str("category");
    it.label = j.str("label");
    it.state = j.str("state", "none");
    it.fallback = j.str("fallback");
    it.size = j.num("size");
    it.downloads = j.num("downloads");
    it.has_code = j.flag("has_code");
    it.lobby_safe = j.flag("lobby_safe");
    it.update = j.flag("update");
    it.thumb = j.flag("thumb");
    it.racers = j.strings("racers");
    it.kart_parts = j.strings("kart_parts");
    return it;
}

void RefreshStatus() {
    actions.Push([] {
        Json r = RunClient({"status"}, [](const std::string&) {});
        std::scoped_lock lock{state_mutex};
        st.status_known = true;
        if (!r.str("error").empty()) {
            st.online = false;
            st.hub_error = r.str("error");
            return;
        }
        st.hub = r.str("hub");
        st.account = r.str("account");
        st.online = r.flag("online");
        st.hub_error = r.str("hub_error");
        const Json& info = r["hub_info"];
        st.hub_name = info.str("name", "Create and Play Hub");
        st.allow_code = info.flag("allow_code");
        st.fallbacks = info.strings("fallbacks");
        const Json& s = r["settings"];
        st.public_custom = s.str("public_custom", "show");
        st.default_fallback = s.str("default_fallback", "DriverCrash");
        st.cache_mb = s.num("cache_mb", 4096);
        st.lobby_download = s.flag("lobby_download");
        st.mods_folder = r.str("mods");
    }, true);
}

void Browse(const std::string& category, const std::string& query, const std::string& sort, int page) {
    {
        std::scoped_lock lock{state_mutex};
        st.listing = true;
        st.list_error.clear();
    }
    actions.Push([=] {
        Json r = RunClient({"browse", "--category", category, "--query", query, "--sort", sort, "--page",
                            std::to_string(page)},
                           [](const std::string&) {});
        std::scoped_lock lock{state_mutex};
        st.listing = false;
        if (const std::string error = r.str("error"); !error.empty()) {
            st.list_error = error;
            st.items.clear();
            st.total = 0;
            return;
        }
        st.items.clear();
        for (const Json& j : r.items("items")) st.items.push_back(ItemFrom(j));
        st.total = int(r.num("total"));
        st.page = int(r.num("page", 1));
    });
}

void LoadLocal() {
    {
        std::scoped_lock lock{state_mutex};
        if (st.local_loading) return;
        st.local_loading = true;
        st.local_error.clear();
    }
    actions.Push([] {
        Json r = RunClient({"local"}, [](const std::string&) {});
        std::scoped_lock lock{state_mutex};
        st.local_loading = false;
        st.local_known = true;
        if (const std::string error = r.str("error"); !error.empty()) {
            st.local_error = error;
            return;
        }
        st.mods_folder = r.str("folder");
        st.local.clear();
        for (const Json& j : r.items("mods")) {
            LocalMod m;
            m.source = j.str("source");
            m.name = j.str("name");
            m.category = j.str("category");
            m.label = j.str("label");
            m.uploaded = j.str("uploaded");
            m.downloaded = j.str("downloaded");
            m.tags = j.strings("tags");
            m.racers = j.strings("racers");
            m.tracks = j.strings("tracks");
            m.conflicts = j.strings("conflicts");
            m.problems = j.strings("problems");
            m.kart_parts = j.strings("kart_parts");
            m.has_code = j.flag("has_code");
            m.lobby_safe = j.flag("lobby_safe");
            m.size = j.num("size");
            st.local.push_back(std::move(m));
        }
    });
}

void WantThumb(const std::string& id) {
    {
        std::scoped_lock lock{state_mutex};
        Thumb& t = st.thumbs[id];
        if (t.state != 0) return;
        if (int(st.thumbs.size()) > kMaxThumbs) { t.state = 3; return; }
        t.state = 1;
    }
    pictures.Push([id] {
        Json r = RunClient({"thumb", id}, [](const std::string&) {});
        std::vector<unsigned char> rgba;
        const std::string path = r.str("path");
        bool ok = false;
        if (!path.empty()) {
            std::error_code ec;
            const std::filesystem::path file(std::u8string(reinterpret_cast<const char8_t*>(path.c_str())));
            const auto size = std::filesystem::file_size(file, ec);
            if (!ec && size > 0 && size < (8u << 20)) {
                std::vector<unsigned char> png(size_t(size), 0);
                std::ifstream in(file, std::ios::binary);
                if (in.read(reinterpret_cast<char*>(png.data()), std::streamsize(png.size())))
                    ok = BbOverlay::DecodeImage(png.data(), png.size(), rgba, kThumb, kThumb);
            }
        }
        std::scoped_lock lock{state_mutex};
        Thumb& t = st.thumbs[id];
        t.state = ok ? 2 : 3;
        if (ok) t.rgba = std::move(rgba);
    });
}

/// The picture's texture (present thread), made from its decoded pixels the first time.
ImTextureData* ThumbTexture(const std::string& id) {
    std::scoped_lock lock{state_mutex};
    auto it = st.thumbs.find(id);
    if (it == st.thumbs.end() || it->second.state != 2) return nullptr;
    Thumb& t = it->second;
    if (!t.texture && t.rgba.size() == size_t(kThumb * kThumb * 4)) {
        t.texture = std::make_unique<ImTextureData>();
        t.texture->Create(ImTextureFormat_RGBA32, kThumb, kThumb);
        std::memcpy(t.texture->GetPixels(), t.rgba.data(), t.rgba.size());
        t.texture->UsedRect = {0, 0, (unsigned short)kThumb, (unsigned short)kThumb};
        ImGui::RegisterUserTexture(t.texture.get());
        t.rgba.clear();
        t.rgba.shrink_to_fit();
    }
    return t.texture.get();
}

// The Create and Play logo (art/cnp-logo.png): BB_ART_DIR, else the folder of BB_TEAM_FONT (run.py: art/).
constexpr int kLogoW = 360, kLogoH = 226;
ImTextureData* Logo() {
    static std::unique_ptr<ImTextureData> texture;
    static bool tried = false;
    if (tried) return texture.get();
    tried = true;
    std::filesystem::path dir;
    if (const char* art = Env("BB_ART_DIR")) dir = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(art)));
    else if (const char* font = Env("BB_TEAM_FONT"))
        dir = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(font))).parent_path();
    else return nullptr;
    std::error_code ec;
    const std::filesystem::path file = dir / "cnp-logo.png";
    const auto size = std::filesystem::file_size(file, ec);
    if (ec || size == 0 || size > (16u << 20)) return nullptr;
    std::vector<unsigned char> png(size_t(size), 0), rgba;
    std::ifstream in(file, std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(png.data()), std::streamsize(png.size()))) return nullptr;
    if (!BbOverlay::DecodeImage(png.data(), png.size(), rgba, kLogoW, kLogoH)) return nullptr;
    texture = std::make_unique<ImTextureData>();
    texture->Create(ImTextureFormat_RGBA32, kLogoW, kLogoH);
    std::memcpy(texture->GetPixels(), rgba.data(), rgba.size());
    texture->UsedRect = {0, 0, (unsigned short)kLogoW, (unsigned short)kLogoH};
    ImGui::RegisterUserTexture(texture.get());
    return texture.get();
}

// ---- the look (the overlay's palette, bbport_overlay.cpp ApplyMenuTheme) ----
const ImVec4 kAccent{1.0f, 0.54f, 0.12f, 1.0f};
const ImVec4 kPurple{0.67f, 0.36f, 1.0f, 1.0f}; // the icon's background
const ImVec4 kGrey{0.80f, 0.84f, 0.92f, 1.0f};
const ImVec4 kGood{0.42f, 0.85f, 0.48f, 1.0f};
const ImVec4 kWarn{1.0f, 0.78f, 0.30f, 1.0f};
const ImVec4 kBad{1.0f, 0.45f, 0.40f, 1.0f};

struct Tab {
    const char* label;
    const char* category;
};
const Tab kTabs[] = {{"All", ""},          {"Characters", "character"}, {"Tracks", "track"},
                     {"Kart Pieces", "kart"}, {"Skins", "skin"},           {"HUD & Menus", "hud"},
                     {"Audio", "audio"},    {"Code Patches", "patch"},    {"Other", "other"}};
struct CategoryName {
    const char* id;
    const char* label;
};
const CategoryName kCategories[] = {{"character", "Character"}, {"track", "Track"}, {"kart", "Kart Piece"},
                                    {"skin", "Skin"},           {"hud", "HUD & Menus"}, {"audio", "Audio"},
                                    {"patch", "Code Patch"},     {"other", "Other"}};

ImVec4 CategoryColor(const std::string& c) {
    if (c == "character") return ImVec4(0.96f, 0.55f, 0.16f, 1.0f);
    if (c == "track") return ImVec4(0.24f, 0.72f, 0.95f, 1.0f);
    if (c == "kart") return ImVec4(0.93f, 0.28f, 0.33f, 1.0f);
    if (c == "skin") return ImVec4(0.85f, 0.40f, 0.85f, 1.0f);
    if (c == "hud") return ImVec4(0.40f, 0.80f, 0.55f, 1.0f);
    if (c == "audio") return ImVec4(0.95f, 0.80f, 0.25f, 1.0f);
    if (c == "patch") return ImVec4(0.95f, 0.35f, 0.20f, 1.0f);
    return ImVec4(0.55f, 0.60f, 0.70f, 1.0f);
}

/// A coloured label ("Character") at the cursor, then SameLine.
void Chip(const std::string& text, const ImVec4& color) {
    if (text.empty()) return;
    const ImVec2 pad(6.0f, 2.0f), size = ImGui::CalcTextSize(text.c_str());
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 q(p.x + size.x + pad.x * 2.0f, p.y + size.y + pad.y * 2.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, q, ImGui::GetColorU32(ImVec4(color.x, color.y, color.z, 0.28f)), 6.0f);
    dl->AddRect(p, q, ImGui::GetColorU32(color), 6.0f);
    dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), ImGui::GetColorU32(ImVec4(1, 1, 1, 1)), text.c_str());
    ImGui::Dummy(ImVec2(q.x - p.x, q.y - p.y));
    ImGui::SameLine();
}

std::string Size(double bytes) {
    char out[32];
    if (bytes >= 1024.0 * 1024.0 * 1024.0) std::snprintf(out, sizeof out, "%.1f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024.0 * 1024.0) std::snprintf(out, sizeof out, "%.1f MB", bytes / (1024.0 * 1024.0));
    else std::snprintf(out, sizeof out, "%.0f KB", std::max(1.0, bytes / 1024.0));
    return out;
}

/// "drivernitrosoxide" -> "Nitros Oxide".
std::string RacerName(std::string racer) {
    static const std::map<std::string, std::string> names = {
        {"komodojoe", "Komodo Joe"}, {"nitrosoxide", "Nitros Oxide"}, {"papupapu", "Papu Papu"},
        {"pentapenguin", "Penta Penguin"}, {"ripperroo", "Ripper Roo"}, {"tinytiger", "Tiny Tiger"},
        {"fakecrash", "Fake Crash"}, {"ngin", "N. Gin"}, {"ntropy", "N. Tropy"}, {"nitrousoxide", "Nitrous Oxide"}};
    for (char& c : racer) c = char(std::tolower((unsigned char)c));
    if (racer.rfind("driver", 0) == 0) racer.erase(0, 6);
    if (auto it = names.find(racer); it != names.end()) return it->second;
    if (!racer.empty()) racer[0] = char(std::toupper((unsigned char)racer[0]));
    return racer;
}

std::vector<std::string> FallbackChoices() {
    std::vector<std::string> out;
    {
        std::scoped_lock lock{state_mutex};
        out = st.fallbacks;
    }
    if (out.empty())
        out = {"drivercrash", "drivercoco", "drivercortex", "drivercrunch", "driverdingodile", "driverfakecrash",
               "driverkomodojoe", "driverngin", "drivernitrosoxide", "driverntropy", "driverpapupapu",
               "driverpentapenguin", "driverpinstripe", "driverpolar", "driverpura", "driverripperroo",
               "drivertinytiger", "driverzam", "driverzem"};
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        if ((a == "drivercrash") != (b == "drivercrash")) return a == "drivercrash"; // Crash first
        return RacerName(a) < RacerName(b);
    });
    return out;
}

bool SameRacer(std::string a, std::string b) {
    for (char& c : a) c = char(std::tolower((unsigned char)c));
    for (char& c : b) c = char(std::tolower((unsigned char)c));
    return a == b;
}

// ---- screen state (present thread) ----
int tab = 0;
char search[96] = "";
int sort_index = 0;
const char* kSorts[] = {"Newest", "Most downloaded", "A-Z"};
const char* kSortIds[] = {"new", "popular", "name"};
int page = 1;
std::atomic<bool> needs_list{true}; // set by the worker after a change too
std::chrono::steady_clock::time_point shown_at{};
std::string confirm_code_id, confirm_code_name;
// Upload Content
bool open_upload = false;
int upload_selected = -1;
char upload_name[64] = "", upload_description[1024] = "", upload_picture[512] = "", account_name[17] = "";
int upload_category = 0, upload_fallback = 0;
// Settings
bool open_settings = false;
char settings_hub[256] = "";
int settings_public = 0, settings_default = 0;
bool settings_lobby = true;
int settings_cache = 4096;

void RequestList() {
    Browse(kTabs[tab].category, search, kSortIds[sort_index], page);
    needs_list = false;
}

void AfterChange(const Json& r, const char* verb) {
    std::string text = std::string(verb) + " " + r.str("name", "content") + ".";
    if (r.flag("restart")) text += " Restart the game to use it.";
    if (const std::string warning = r.str("warning"); !warning.empty()) text += "  " + warning;
    {
        std::scoped_lock lock{state_mutex};
        if (r.flag("restart")) st.restart_pending = true;
    }
    SetMessage(text, false);
    needs_list = true;
}

void Install(const Item& item, bool accept_code) {
    std::vector<std::string> args = {"install", item.id};
    if (accept_code) args.push_back("--accept-code");
    Action("Downloading " + item.name, args, [](const Json& r) { AfterChange(r, "Installed"); });
}

void Card(const Item& item, float width, bool busy) {
    ImGui::PushID(item.id.c_str());
    const float pad = ImGui::GetStyle().WindowPadding.x;
    const float picture_h = (width - pad * 2.0f) * 9.0f / 16.0f;
    const float height = picture_h + ImGui::GetTextLineHeightWithSpacing() * 5.0f + ImGui::GetFrameHeightWithSpacing() +
                         pad * 2.0f + 8.0f;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.06f, 0.07f, 0.14f, 0.82f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(CategoryColor(item.category).x, CategoryColor(item.category).y,
                                                  CategoryColor(item.category).z, 0.55f));
    ImGui::BeginChild("##card", ImVec2(width, height), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
    // The picture: 16:9 out of the square thumbnail, or the category's colour with its name.
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 q(p.x + width - pad * 2.0f, p.y + picture_h);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (item.thumb) WantThumb(item.id);
    if (ImTextureData* tex = item.thumb ? ThumbTexture(item.id) : nullptr) {
        dl->AddImageRounded(ImTextureRef(tex->GetTexRef()), p, q, ImVec2(0.0f, 0.21875f), ImVec2(1.0f, 0.78125f),
                            IM_COL32_WHITE, 6.0f);
    } else {
        const ImVec4 c = CategoryColor(item.category);
        dl->AddRectFilledMultiColor(p, q, ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, 0.55f)),
                                    ImGui::GetColorU32(ImVec4(kPurple.x, kPurple.y, kPurple.z, 0.55f)),
                                    ImGui::GetColorU32(ImVec4(0.05f, 0.05f, 0.12f, 0.9f)),
                                    ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, 0.35f)));
        const char* text = item.label.empty() ? "Mod" : item.label.c_str();
        const ImVec2 t = ImGui::CalcTextSize(text);
        dl->AddText(ImVec2((p.x + q.x - t.x) * 0.5f, (p.y + q.y - t.y) * 0.5f), IM_COL32(255, 255, 255, 220), text);
    }
    ImGui::Dummy(ImVec2(q.x - p.x, picture_h));
    ImGui::TextUnformatted(item.name.c_str());
    if (ImGui::IsItemHovered() && !item.description.empty()) ImGui::SetTooltip("%s", item.description.c_str());
    ImGui::TextColored(kGrey, "by %s", item.owner.c_str());
    Chip(item.label.empty() ? "Other" : item.label, CategoryColor(item.category));
    if (item.has_code) Chip("Code", kBad);
    ImGui::NewLine();
    ImGui::TextColored(kGrey, "%s  -  %.0f download%s", Size(item.size).c_str(), item.downloads,
                       item.downloads == 1.0 ? "" : "s");
    if (!item.racers.empty() && !item.fallback.empty())
        ImGui::TextColored(kGrey, "Fallback racer: %s", RacerName(item.fallback).c_str());
    else
        ImGui::NewLine(); // the cards of a row stay the same height
    ImGui::BeginDisabled(busy);
    const float button_w = (width - pad * 2.0f - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    if (item.state == "none") {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.75f));
        if (ImGui::Button("Install", ImVec2(button_w, 0.0f))) {
            if (item.has_code) {
                confirm_code_id = item.id;
                confirm_code_name = item.name;
            } else {
                Install(item, false);
            }
        }
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::BeginDisabled(item.has_code);
        if (ImGui::Button("Play", ImVec2(button_w, 0.0f)))
            Action("Getting " + item.name + " from the cloud", {"play", item.id},
                   [](const Json& r) { AfterChange(r, "Ready to play:"); });
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip(item.has_code ? "Content with code patches can only be installed."
                                            : "Play it from the cloud: kept while you use it, removed when the cloud "
                                              "cache is full.");
    } else {
        const char* state = item.state == "installed" ? "Installed" : item.state == "cloud" ? "From the cloud"
                                                                                           : "Seen in a lobby";
        if (item.update) {
            if (ImGui::Button("Update", ImVec2(button_w, 0.0f))) Install(item, item.has_code);
        } else if (item.state != "installed") {
            if (ImGui::Button("Keep it", ImVec2(button_w, 0.0f))) Install(item, item.has_code);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s: install it for good.", state);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, kGood);
            ImGui::Button("Installed", ImVec2(button_w, 0.0f));
            ImGui::PopStyleColor();
        }
        ImGui::SameLine();
        if (ImGui::Button("Uninstall", ImVec2(button_w, 0.0f)))
            Action("Removing " + item.name, {"uninstall", item.id}, [](const Json& r) { AfterChange(r, "Removed"); });
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
    ImGui::PopID();
}

void UploadPopup(float scale) {
    if (open_upload) {
        ImGui::OpenPopup("Upload Content###cnp_upload");
        open_upload = false;
        LoadLocal();
        upload_selected = -1;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(std::min(980.0f * scale, vp->WorkSize.x * 0.92f),
                                    std::min(620.0f * scale, vp->WorkSize.y * 0.88f)),
                             ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("Upload Content###cnp_upload", nullptr, ImGuiWindowFlags_NoSavedSettings)) return;
    std::string account, folder, local_error;
    bool loading, busy, online;
    std::vector<LocalMod> mods;
    int progress;
    std::string busy_text;
    {
        std::scoped_lock lock{state_mutex};
        account = st.account;
        folder = st.mods_folder;
        local_error = st.local_error;
        loading = st.local_loading;
        busy = st.busy;
        online = st.online;
        mods = st.local;
        progress = st.progress;
        busy_text = st.busy_text;
    }
    if (!online) {
        ImGui::TextColored(kBad, "The hub does not answer: check its address in Settings.");
    } else if (account.empty()) {
        ImGui::TextUnformatted("Make your Create and Play account to share content.");
        ImGui::TextColored(kGrey, "3-16 letters, digits, _ or -. Your account key is saved beside bbport.ini "
                                  "(cnp_account.json): never share it.");
        ImGui::SetNextItemWidth(260.0f * scale);
        ImGui::InputTextWithHint("##account", "Name", account_name, sizeof account_name);
        ImGui::SameLine();
        ImGui::BeginDisabled(busy || std::strlen(account_name) < 3);
        if (ImGui::Button("Create account"))
            Action("Creating your account", {"login", account_name}, [](const Json& r) {
                SetMessage("Signed in as " + r.str("account") + ".", false);
                RefreshStatus();
            });
        ImGui::EndDisabled();
    } else {
        ImGui::TextColored(kGrey, "Signed in as %s.  Mods in %s", account.c_str(), folder.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Rescan")) LoadLocal();
        const float list_w = 380.0f * scale;
        const float body_h = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 2.2f;
        ImGui::BeginChild("##local", ImVec2(list_w, body_h), ImGuiChildFlags_Borders);
        if (loading) ImGui::TextColored(kGrey, "Looking at your mods folder...");
        else if (!local_error.empty()) ImGui::TextColored(kBad, "%s", local_error.c_str());
        else if (mods.empty()) ImGui::TextWrapped("No mods found. Put mods (folders, .zip or .pak files) in your mods "
                                                  "folder, then press Rescan.");
        for (int i = 0; i < int(mods.size()); ++i) {
            const LocalMod& m = mods[i];
            ImGui::PushID(i);
            if (ImGui::Selectable("##pick", upload_selected == i, 0, ImVec2(0.0f, ImGui::GetTextLineHeight() * 2.4f))) {
                upload_selected = i;
                std::snprintf(upload_name, sizeof upload_name, "%s", m.name.c_str());
                upload_description[0] = 0;
                upload_picture[0] = 0;
                upload_category = 0;
                for (int c = 0; c < int(std::size(kCategories)); ++c)
                    if (m.category == kCategories[c].id) upload_category = c;
                upload_fallback = 0;
            }
            ImGui::SameLine(8.0f * scale);
            ImGui::BeginGroup();
            Chip(m.label, CategoryColor(m.category));
            ImGui::TextUnformatted(m.name.c_str());
            ImGui::TextColored(kGrey, "%s  -  %s%s", m.source.c_str(), Size(m.size).c_str(),
                               !m.uploaded.empty() ? "  -  uploaded" : !m.downloaded.empty() ? "  -  from the hub" : "");
            ImGui::EndGroup();
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("##details", ImVec2(0.0f, body_h), ImGuiChildFlags_Borders);
        if (upload_selected < 0 || upload_selected >= int(mods.size())) {
            ImGui::TextWrapped("Choose a mod on the left. Its category is detected from its files: a mod that adds a "
                               "racer is a Character, a new level a Track, karts' bodies, wheels, decals, paint and "
                               "stickers are Kart Pieces.");
        } else {
            const LocalMod& m = mods[upload_selected];
            Chip(m.label, CategoryColor(m.category));
            for (const auto& t : m.tags) Chip(t == "code" ? "Code" : t, t == "code" ? kBad : kGrey);
            ImGui::NewLine();
            if (!m.racers.empty()) {
                std::string text;
                for (const auto& r : m.racers) text += (text.empty() ? "" : ", ") + RacerName(r);
                ImGui::TextColored(kGrey, "Adds racer: %s", text.c_str());
            }
            if (!m.tracks.empty()) ImGui::TextColored(kGrey, "Adds track: %s", m.tracks.front().c_str());
            for (const auto& c : m.conflicts) ImGui::TextColored(kWarn, "Replaces update3.pak like %s", c.c_str());
            for (const auto& p : m.problems) ImGui::TextColored(kBad, "%s", p.c_str());
            if (!m.downloaded.empty())
                ImGui::TextColored(kWarn, "This came from the hub: share only content you made or may share.");
            ImGui::Spacing();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputTextWithHint("##name", "Name", upload_name, sizeof upload_name);
            ImGui::SetNextItemWidth(220.0f * scale);
            if (ImGui::BeginCombo("Category", kCategories[upload_category].label)) {
                for (int c = 0; c < int(std::size(kCategories)); ++c)
                    if (ImGui::Selectable(kCategories[c].label, c == upload_category)) upload_category = c;
                ImGui::EndCombo();
            }
            const std::string cat = kCategories[upload_category].id;
            const auto choices = FallbackChoices();
            if (cat == "character" || cat == "skin") {
                ImGui::SetNextItemWidth(220.0f * scale);
                upload_fallback = std::clamp(upload_fallback, 0, int(choices.size()) - 1);
                if (ImGui::BeginCombo("Fallback racer", RacerName(choices[upload_fallback]).c_str())) {
                    for (int c = 0; c < int(choices.size()); ++c)
                        if (ImGui::Selectable(RacerName(choices[c]).c_str(), c == upload_fallback)) upload_fallback = c;
                    ImGui::EndCombo();
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Who players see instead of your racer when they do not have it yet, or when "
                                      "they hide custom racers in public lobbies.");
            }
            ImGui::TextColored(kGrey, "Description");
            ImGui::InputTextMultiline("##description", upload_description, sizeof upload_description,
                                      ImVec2(-1.0f, ImGui::GetTextLineHeight() * 5.0f));
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputTextWithHint("##picture", "Picture (optional): full path of a .png", upload_picture,
                                     sizeof upload_picture);
            ImGui::Spacing();
            ImGui::BeginDisabled(busy || !m.problems.empty() || std::strlen(upload_name) == 0);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.85f));
            if (ImGui::Button(m.uploaded.empty() ? "Upload" : "Upload new version", ImVec2(200.0f * scale, 0.0f))) {
                std::vector<std::string> args = {"upload", m.source, "--name", upload_name, "--category", cat,
                                                 "--description", upload_description, "--fallback",
                                                 choices[std::clamp(upload_fallback, 0, int(choices.size()) - 1)]};
                if (upload_picture[0]) {
                    args.push_back("--thumb");
                    args.push_back(upload_picture);
                }
                Action("Uploading " + std::string(upload_name), args, [](const Json& r) {
                    SetMessage("Uploaded " + r.str("name") + " as a " + r.str("label") + ". It is on the hub now.", false);
                    {
                        std::scoped_lock lock{state_mutex};
                        st.last_upload_id = r.str("id");
                    }
                    needs_list = true;
                    LoadLocal();
                });
            }
            ImGui::PopStyleColor();
            ImGui::EndDisabled();
        }
        ImGui::EndChild();
    }
    if (busy) {
        ImGui::ProgressBar(progress >= 0 ? progress / 100.0f : -1.0f * float(ImGui::GetTime()), ImVec2(-1.0f, 0.0f),
                           busy_text.c_str());
    }
    {
        std::scoped_lock lock{state_mutex};
        if (!st.message.empty()) ImGui::TextColored(st.message_error ? kBad : kGood, "%s", st.message.c_str());
    }
    if (ImGui::Button("Close", ImVec2(140.0f * scale, 0.0f))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void SettingsPopup(float scale) {
    if (open_settings) {
        ImGui::OpenPopup("Create and Play Settings###cnp_settings");
        open_settings = false;
        std::scoped_lock lock{state_mutex};
        std::snprintf(settings_hub, sizeof settings_hub, "%s", st.hub.c_str());
        settings_public = st.public_custom == "fallback" ? 1 : 0;
        settings_lobby = st.lobby_download;
        settings_cache = int(st.cache_mb);
        settings_default = -1;
    }
    ImGui::SetNextWindowSize(ImVec2(640.0f * scale, 0.0f), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("Create and Play Settings###cnp_settings", nullptr,
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize))
        return;
    const auto choices = FallbackChoices();
    if (settings_default < 0) {
        std::string current;
        {
            std::scoped_lock lock{state_mutex};
            current = st.default_fallback;
        }
        settings_default = 0;
        for (int i = 0; i < int(choices.size()); ++i)
            if (SameRacer(choices[i], current)) settings_default = i;
    }
    ImGui::SeparatorText("Content hub");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##hub", "https://hub.example.com", settings_hub, sizeof settings_hub);
    ImGui::SeparatorText("Online lobbies");
    ImGui::TextWrapped("Other players' custom characters show in lobbies when you have them. In public lobbies:");
    ImGui::RadioButton("Show everyone's custom characters", &settings_public, 0);
    ImGui::RadioButton("Show custom characters as their fallback racer", &settings_public, 1);
    ImGui::SetNextItemWidth(240.0f * scale);
    if (ImGui::BeginCombo("Fallback for unknown racers", RacerName(choices[settings_default]).c_str())) {
        for (int i = 0; i < int(choices.size()); ++i)
            if (ImGui::Selectable(RacerName(choices[i]).c_str(), i == settings_default)) settings_default = i;
        ImGui::EndCombo();
    }
    ImGui::Checkbox("Download characters I meet in lobbies (shown from my next session)", &settings_lobby);
    ImGui::SetNextItemWidth(240.0f * scale);
    ImGui::SliderInt("Cloud cache (MB)", &settings_cache, 512, 32768, "%d MB", ImGuiSliderFlags_Logarithmic);
    ImGui::TextColored(kGrey, "Content you Play from the cloud or meet in lobbies; installed content is not counted.");
    ImGui::Spacing();
    bool busy;
    {
        std::scoped_lock lock{state_mutex};
        busy = st.busy;
    }
    ImGui::BeginDisabled(busy);
    if (ImGui::Button("Save", ImVec2(140.0f * scale, 0.0f))) {
        const std::string fallback = choices[settings_default]; // the game's spelling is restored by src/runtime_cnp.c
        Action("Saving settings",
               {"settings", "--set", std::string("hub=") + settings_hub, "--set",
                std::string("public_custom=") + (settings_public ? "fallback" : "show"), "--set",
                "default_fallback=" + fallback, "--set", std::string("lobby_download=") + (settings_lobby ? "1" : "0"),
                "--set", "cache_mb=" + std::to_string(settings_cache)},
               [](const Json&) {
                   SetMessage("Settings saved. Lobby settings apply from the next start.", false);
                   {
                       std::scoped_lock lock{state_mutex};
                       st.restart_pending = true;
                   }
                   RefreshStatus();
                   needs_list = true;
               });
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(140.0f * scale, 0.0f))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void CodePopup(float scale) {
    if (!confirm_code_id.empty() && !ImGui::IsPopupOpen("Install code?###cnp_code")) ImGui::OpenPopup("Install code?###cnp_code");
    ImGui::SetNextWindowSize(ImVec2(560.0f * scale, 0.0f), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("Install code?###cnp_code", nullptr,
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize))
        return;
    ImGui::TextColored(kWarn, "%s contains executable patches.", confirm_code_name.c_str());
    ImGui::TextWrapped("In this port the game's code runs directly on your PC, so a code patch can do anything a "
                       "program can. Install it only if you trust who made it.");
    if (ImGui::Button("Install anyway", ImVec2(180.0f * scale, 0.0f))) {
        Item item;
        item.id = confirm_code_id;
        item.name = confirm_code_name;
        Install(item, true);
        confirm_code_id.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(140.0f * scale, 0.0f))) {
        confirm_code_id.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

} // namespace

void Shown() {
    const auto now = std::chrono::steady_clock::now();
    if (shown_at == std::chrono::steady_clock::time_point{} || now - shown_at > std::chrono::minutes(2)) {
        RefreshStatus();
        needs_list = true;
    }
    shown_at = now;
}

void Tick(bool (*in_online_room)()) {
    static auto last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(2)) return; // checked every 2 s, not every frame
    last = now;
    if (!in_online_room || !in_online_room()) return;
    char names[16][24] = {};
    const int count = runtime_room_members(names, 16);
    if (count > 0) runtime_cnp_roster(names, std::min(count, 16));
}

bool Draw(float scale) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float margin = 28.0f * scale;
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + margin, vp->WorkPos.y + margin), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x - margin * 2.0f, vp->WorkSize.y - margin * 2.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.92f);
    bool open = true;
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.09f, 0.05f, 0.17f, 0.94f));
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.42f, 0.22f, 0.70f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(0.42f, 0.22f, 0.70f, 1.0f));
    const bool visible = ImGui::Begin("Custom Content  -  Crash Team Racing Create and Play###cnp_content", &open,
                                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                          ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleColor(3);
    if (!visible) {
        ImGui::End();
        return open;
    }
    bool busy, listing, online, status_known, restart_pending, allow_code;
    std::string hub, account, hub_error, list_error, busy_text, hub_name;
    int total, progress;
    std::vector<Item> items;
    {
        std::scoped_lock lock{state_mutex};
        busy = st.busy;
        listing = st.listing;
        online = st.online;
        status_known = st.status_known;
        restart_pending = st.restart_pending;
        allow_code = st.allow_code;
        hub = st.hub;
        account = st.account;
        hub_error = st.hub_error;
        hub_name = st.hub_name;
        list_error = st.list_error;
        busy_text = st.busy_text;
        total = st.total;
        progress = st.progress;
        items = st.items;
    }
    // Header: the logo, the title, and Settings / Upload Content at the top right.
    const float header_h = 92.0f * scale;
    const ImVec2 top = ImGui::GetCursorPos();
    const float right = top.x + ImGui::GetContentRegionAvail().x;
    if (ImTextureData* logo = Logo()) {
        ImGui::Image(ImTextureRef(logo->GetTexRef()), ImVec2(header_h * kLogoW / kLogoH, header_h));
        ImGui::SameLine();
    }
    ImGui::BeginGroup();
    ImGui::Dummy(ImVec2(0.0f, 8.0f * scale));
    ImGui::TextColored(kAccent, "CUSTOM CONTENT");
    ImGui::TextUnformatted("Characters, tracks, kart pieces and more, made by players.");
    if (!status_known) ImGui::TextColored(kGrey, "Connecting to the hub...");
    else if (!online) ImGui::TextColored(kBad, "Hub offline (%s). Check Settings.", hub.c_str());
    else ImGui::TextColored(kGrey, "%s  -  %s", hub_name.c_str(),
                            account.empty() ? "not signed in" : ("signed in as " + account).c_str());
    ImGui::EndGroup();
    const float upload_w = 210.0f * scale, settings_w = 120.0f * scale;
    ImGui::SetCursorPos(ImVec2(right - upload_w - settings_w - ImGui::GetStyle().ItemSpacing.x, top.y + 6.0f * scale));
    if (ImGui::Button("Settings", ImVec2(settings_w, 40.0f * scale))) open_settings = true;
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.90f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.65f, 0.25f, 1.0f));
    ImGui::BeginDisabled(!online);
    if (ImGui::Button("\xE2\xAC\x86  Upload Content", ImVec2(upload_w, 40.0f * scale))) open_upload = true;
    ImGui::EndDisabled();
    ImGui::PopStyleColor(2);
    ImGui::SetCursorPos(ImVec2(top.x, top.y + header_h + 6.0f * scale));

    // Category tabs.
    if (ImGui::BeginTabBar("##categories", ImGuiTabBarFlags_FittingPolicyResizeDown)) {
        for (int i = 0; i < int(std::size(kTabs)); ++i) {
            if (std::strcmp(kTabs[i].category, "patch") == 0 && !allow_code) continue;
            if (ImGui::BeginTabItem(kTabs[i].label)) {
                if (tab != i) {
                    tab = i;
                    page = 1;
                    needs_list = true;
                }
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
    }
    ImGui::SetNextItemWidth(360.0f * scale);
    if (ImGui::InputTextWithHint("##search", "Search names, descriptions, creators", search, sizeof search,
                                 ImGuiInputTextFlags_EnterReturnsTrue)) {
        page = 1;
        needs_list = true;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(200.0f * scale);
    if (ImGui::BeginCombo("##sort", kSorts[sort_index])) {
        for (int i = 0; i < int(std::size(kSorts)); ++i)
            if (ImGui::Selectable(kSorts[i], i == sort_index)) {
                sort_index = i;
                page = 1;
                needs_list = true;
            }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) {
        RefreshStatus();
        needs_list = true;
    }
    if (needs_list && online) RequestList();

    // The grid.
    const float footer_h = ImGui::GetFrameHeightWithSpacing() * (restart_pending ? 2.6f : 1.6f);
    ImGui::BeginChild("##grid", ImVec2(0.0f, ImGui::GetContentRegionAvail().y - footer_h), ImGuiChildFlags_None);
    if (!online && status_known) {
        ImGui::TextWrapped("The content hub does not answer: %s", hub_error.c_str());
        ImGui::TextWrapped("Run your own hub with  python server/cnp_hub.py  and enter its address in Settings.");
    } else if (listing && items.empty()) {
        ImGui::TextColored(kGrey, "Loading...");
    } else if (!list_error.empty()) {
        ImGui::TextColored(kBad, "%s", list_error.c_str());
    } else if (items.empty()) {
        ImGui::TextColored(kGrey, "Nothing here yet. Be the first: Upload Content, at the top right.");
    } else {
        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        const float avail = ImGui::GetContentRegionAvail().x;
        const int columns = std::max(1, int((avail + spacing) / (280.0f * scale + spacing)));
        const float width = (avail - spacing * float(columns - 1)) / float(columns);
        for (int i = 0; i < int(items.size()); ++i) {
            if (i % columns) ImGui::SameLine();
            Card(items[i], width, busy);
        }
    }
    ImGui::EndChild();

    // Footer: pages, what is happening, restart.
    const int pages = std::max(1, (total + 23) / 24);
    ImGui::BeginDisabled(page <= 1 || listing);
    if (ImGui::ArrowButton("##prev", ImGuiDir_Left)) { --page; needs_list = true; }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Text("Page %d of %d  (%d items)", page, pages, total);
    ImGui::SameLine();
    ImGui::BeginDisabled(page >= pages || listing);
    if (ImGui::ArrowButton("##next", ImGuiDir_Right)) { ++page; needs_list = true; }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (busy) {
        ImGui::ProgressBar(progress >= 0 ? progress / 100.0f : -1.0f * float(ImGui::GetTime()),
                           ImVec2(-1.0f, 0.0f), busy_text.c_str());
    } else {
        std::scoped_lock lock{state_mutex};
        if (!st.message.empty()) ImGui::TextColored(st.message_error ? kBad : kGood, "%s", st.message.c_str());
        else ImGui::NewLine();
    }
    if (restart_pending) {
        ImGui::TextColored(kWarn, "New content is ready: it loads when the game starts.");
        ImGui::SameLine();
        ImGui::BeginDisabled(busy);
        if (ImGui::Button("Restart now")) {
            // run.py prepares the whole launch again after this restart, so the new content is
            // mounted (scripts/cnp_launch.py take_relaunch); the game's own restart alone keeps the
            // mods of this start.
            if (const char* data = Env("BB_CNP_DATA")) {
                std::ofstream(std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(data))) /
                              "cnp_relaunch")
                    << "relaunch\n";
            }
            runtime_restart();
        }
        ImGui::EndDisabled();
    }

    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.11f, 0.07f, 0.20f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.0f, 0.0f, 0.0f, 0.55f));
    UploadPopup(scale);
    SettingsPopup(scale);
    CodePopup(scale);
    ImGui::PopStyleColor(2);
    ImGui::End();
    return open;
}

} // namespace CnpContent
