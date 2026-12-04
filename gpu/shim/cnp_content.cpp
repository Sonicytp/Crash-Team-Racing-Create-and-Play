// SPDX-License-Identifier: GPL-2.0-or-later
// Create and Play: the in-game Custom Content screen.
//
// Opened from the main menu's Custom Content button (below Pit Stop, scripts/graphics_tab.py) or from the
// overlay's menu (Insert / L3+R3 > Custom Content), it is drawn by bbport_overlay.cpp over the whole window,
// with the same input handling: while it shows, the game gets no input.
//
//   - The page: "Welcome to Custom Content!", Upload Custom Content at the top right, everyone's content as
//     5 x 2 cards (picture, name, creator, description; EMPTY where there is none), L1 / R1 for the pages,
//     and a bar at the bottom: the account, Triangle Quit Game, Square Refresh, Cross Select, Circle Back.
//     The D-pad (or arrows / mouse) moves between the cards and the buttons.
//   - A card's details (Cross): Install, Play from the cloud, Keep it, Update, Uninstall.
//   - Upload Custom Content: the mods in the mods folder, each labelled with what it is (Character, Track,
//     Kart Piece...: scripts/cnp_classify.py), a name, a category, a description and, for racers, the
//     fallback racer players see when they do not have it; then Upload.
//   - Settings: the hub's address, custom racers in public lobbies (shown, or each one's fallback), the
//     fallback for racers this game does not have, the lobby cache and its size.
//
// Every action runs scripts/cnp_client.py (BB_CNP_PYTHON, BB_CNP_CLIENT, BB_CNP_DATA: set by run.py,
// scripts/cnp_launch.py) on a worker thread and reads the one JSON object it prints; "@progress"
// lines it writes meanwhile move the progress bar. Nothing here touches the network or the mods
// folder itself. New content is mounted at the next start: the screen offers to restart.
#include "cnp_content.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cfloat>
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
void QuitGame();
void ContentFonts(ImFont** display, ImFont** comic); // art/ctr-menu.ttf and art/ctr-title.ttf, or nullptr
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
    std::chrono::steady_clock::time_point message_at{};
    bool restart_pending = false;
    bool content_changed = false; // installed, removed or ready to play from the cloud: Back reloads the game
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
    st.message_at = std::chrono::steady_clock::now();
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

void Browse(const std::string& category, const std::string& query, const std::string& sort, int page,
            int per_page) {
    {
        std::scoped_lock lock{state_mutex};
        st.listing = true;
        st.list_error.clear();
    }
    actions.Push([=] {
        Json r = RunClient({"browse", "--category", category, "--query", query, "--sort", sort, "--page",
                            std::to_string(page), "--per-page", std::to_string(per_page)},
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

// ---- the look (the overlay's palette, bbport_overlay.cpp ApplyMenuTheme) ----
const ImVec4 kAccent{1.0f, 0.54f, 0.12f, 1.0f};
const ImVec4 kGrey{0.80f, 0.84f, 0.92f, 1.0f};
const ImVec4 kGood{0.42f, 0.85f, 0.48f, 1.0f};
const ImVec4 kWarn{1.0f, 0.78f, 0.30f, 1.0f};
const ImVec4 kBad{1.0f, 0.45f, 0.40f, 1.0f};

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
// The page: 5 x 2 cards of everyone's content, newest first; L1 / R1 turn the pages.
constexpr int kColumns = 5, kRows = 2, kPerPage = kColumns * kRows;
int page = 1;
int focus = 0; // -2 Settings, -1 Upload Custom Content, 0..9 the cards
std::atomic<bool> needs_list{true}; // set by the worker after a change too
std::chrono::steady_clock::time_point shown_at{};
std::string confirm_code_id, confirm_code_name;
// A card's details (Cross on a card)
bool open_detail = false;
Item detail_item;
// Quit Game (Triangle)
bool open_quit = false;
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
    Browse("", "", "new", page, kPerPage);
    needs_list = false;
}

// The page came from the main menu's Custom Content button: leaving it after content changed reloads the
// game there (the Insert menu's way in can be open in a race or a room, where only Restart now does).
std::atomic<bool> from_main_menu{false};
// Back while an action still runs: the page is left (or the game reloaded) once it is done.
bool leaving = false;
// The reload screen: >= 0 while it is up, counting frames; the restart once it has been seen.
int reload_frames = -1;

void AfterChange(const Json& r, const char* verb) {
    std::string text = std::string(verb) + " " + r.str("name", "content") + ".";
    if (r.flag("restart"))
        text += from_main_menu ? " It is added to the game when you leave this page." : " Restart the game to use it.";
    if (const std::string warning = r.str("warning"); !warning.empty()) text += "  " + warning;
    {
        std::scoped_lock lock{state_mutex};
        if (r.flag("restart")) st.restart_pending = st.content_changed = true;
    }
    SetMessage(text, false);
    needs_list = true;
}

void Install(const Item& item, bool accept_code) {
    std::vector<std::string> args = {"install", item.id};
    if (accept_code) args.push_back("--accept-code");
    Action("Downloading " + item.name, args, [](const Json& r) { AfterChange(r, "Installed"); });
}

void RestartNow() {
    // run.py prepares the whole launch again after this restart, so the new content is mounted
    // (scripts/cnp_launch.py take_relaunch); the game's own restart alone keeps the mods of this start.
    if (const char* data = Env("BB_CNP_DATA")) {
        std::ofstream(std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(data))) / "cnp_relaunch")
            << "relaunch\n";
    }
    runtime_restart();
}

// ---- the look: the page is laid out on 1920 x 1080 and scaled to the window ----
constexpr ImU32 kWhite = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kOrange = IM_COL32(255, 152, 26, 255);
constexpr ImU32 kCardTop = IM_COL32(12, 72, 150, 255), kCardBottom = IM_COL32(24, 104, 174, 255);
constexpr ImU32 kCardEdge = IM_COL32(8, 38, 92, 255), kCardShadow = IM_COL32(40, 6, 30, 120);
constexpr ImU32 kButtonFill = IM_COL32(22, 92, 162, 255), kButtonEdge = IM_COL32(12, 40, 90, 255);
constexpr ImU32 kGlow = IM_COL32(255, 214, 64, 255);
constexpr ImU32 kBar = IM_COL32(253, 236, 241, 255), kBarText = IM_COL32(24, 20, 30, 255);
constexpr ImU32 kEmptyFill = IM_COL32(255, 146, 22, 255), kEmptyEdge = IM_COL32(112, 20, 8, 255);

struct Plan {
    ImVec2 origin;
    float s = 1.0f;
    ImVec2 P(float x, float y) const { return ImVec2(origin.x + x * s, origin.y + y * s); }
    float S(float v) const { return v * s; }
};

struct Fonts {
    ImFont* display = nullptr; // titles and cards (art/ctr-menu.ttf), the overlay's font without it
    ImFont* comic = nullptr;   // EMPTY and the bottom bar (art/ctr-title.ttf)
};
Fonts GetFonts() {
    Fonts f;
    BbOverlay::ContentFonts(&f.display, &f.comic);
    if (!f.display) f.display = ImGui::GetFont();
    if (!f.comic) f.comic = f.display;
    return f;
}

ImU32 Fade(ImU32 color, float alpha) {
    const unsigned a = unsigned(float((color >> IM_COL32_A_SHIFT) & 0xFF) * std::clamp(alpha, 0.0f, 1.0f));
    return (color & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
}

/// The fonts have no italic: the screen's text leans by shearing what was just drawn.
void Lean(ImDrawList* dl, int start, float base_y, float amount) {
    for (int i = start; i < dl->VtxBuffer.Size; ++i) dl->VtxBuffer[i].pos.x += (base_y - dl->VtxBuffer[i].pos.y) * amount;
}

/// Turns what was drawn since `start` around `c` (the cards sit a little crooked, as cut by hand).
void Turn(ImDrawList* dl, int start, ImVec2 c, float radians) {
    const float cs = std::cos(radians), sn = std::sin(radians);
    for (int i = start; i < dl->VtxBuffer.Size; ++i) {
        ImVec2& p = dl->VtxBuffer[i].pos;
        const float x = p.x - c.x, y = p.y - c.y;
        p = ImVec2(c.x + x * cs - y * sn, c.y + x * sn + y * cs);
    }
}

ImVec2 Measure(ImFont* font, float size, const std::string& text) {
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
}

void Text(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 color, const std::string& text, float lean = 0.0f) {
    const int start = dl->VtxBuffer.Size;
    dl->AddText(font, size, pos, color, text.c_str());
    if (lean != 0.0f) Lean(dl, start, pos.y + size, lean);
}

/// Text with a shadow below it.
void ShadowText(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 color, ImU32 shadow, float offset,
                const std::string& text, float lean = 0.0f) {
    Text(dl, font, size, ImVec2(pos.x + offset, pos.y + offset), shadow, text, lean);
    Text(dl, font, size, pos, color, text, lean);
}

/// Text with an outline all around it (EMPTY).
void OutlinedText(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 fill, ImU32 edge, float width,
                  const std::string& text, float lean = 0.0f) {
    for (int i = 0; i < 12; ++i) {
        const float a = float(i) * IM_PI / 6.0f;
        Text(dl, font, size, ImVec2(pos.x + std::cos(a) * width, pos.y + std::sin(a) * width), edge, text, lean);
    }
    Text(dl, font, size, pos, fill, text, lean);
}

std::string Upper(std::string text) {
    for (char& c : text)
        if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    return text;
}

/// `text` cut to `width` with "..." (UTF-8 safe: the cut steps back over continuation bytes).
std::string Fit(ImFont* font, float size, std::string text, float width) {
    if (Measure(font, size, text).x <= width) return text;
    while (!text.empty()) {
        do text.pop_back();
        while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80);
        if (Measure(font, size, text + "...").x <= width) return text + "...";
    }
    return "...";
}

/// Word-wrapped into at most `lines` lines; the last one ends in "..." when the text goes on.
std::vector<std::string> Wrap(ImFont* font, float size, const std::string& text, float width, int lines) {
    std::vector<std::string> out;
    std::string line, word;
    size_t i = 0;
    auto flush_word = [&]() {
        const std::string candidate = line.empty() ? word : line + " " + word;
        if (Measure(font, size, candidate).x <= width || line.empty()) line = candidate;
        else {
            out.push_back(line);
            line = word;
        }
        word.clear();
    };
    for (; i <= text.size(); ++i) {
        const char c = i < text.size() ? text[i] : ' ';
        if (c == ' ' || c == '\n') {
            if (!word.empty()) flush_word();
            if (c == '\n' && !line.empty()) {
                out.push_back(line);
                line.clear();
            }
        } else {
            word += c;
        }
        if (int(out.size()) >= lines) break;
    }
    if (!line.empty() && int(out.size()) < lines) out.push_back(line);
    if (int(out.size()) > lines) out.resize(size_t(lines));
    const bool more = i < text.size();
    for (std::string& l : out) l = Fit(font, size, l, width);
    if (more && !out.empty()) out.back() = Fit(font, size, out.back() + " ...", width);
    return out;
}

/// An outlined wrench (the page's pattern), drawn along x and turned by `angle`.
void Wrench(ImDrawList* dl, ImVec2 c, float half, float angle, ImU32 color, float thickness) {
    const int start = dl->VtxBuffer.Size;
    const float r = half * 0.36f, w = half * 0.13f;
    const ImVec2 left(c.x - half + r, c.y), right(c.x + half - r, c.y);
    dl->AddLine(ImVec2(left.x + r * 0.95f, c.y - w), ImVec2(right.x - r * 0.95f, c.y - w), color, thickness);
    dl->AddLine(ImVec2(left.x + r * 0.95f, c.y + w), ImVec2(right.x - r * 0.95f, c.y + w), color, thickness);
    dl->PathArcTo(left, r, IM_PI + 0.62f, 3.0f * IM_PI - 0.62f, 16); // open towards the end
    dl->PathStroke(color, ImDrawFlags_None, thickness);
    dl->PathArcTo(right, r, 0.62f, 2.0f * IM_PI - 0.62f, 16);
    dl->PathStroke(color, ImDrawFlags_None, thickness);
    Turn(dl, start, c, angle);
}

/// The page behind everything: deep red to pink, big soft diamonds, wrenches drifting slowly.
void Backdrop(ImDrawList* dl, ImVec2 a, ImVec2 b, const Plan& plan, float time) {
    dl->AddRectFilledMultiColor(a, b, IM_COL32(104, 8, 38, 255), IM_COL32(120, 12, 44, 255),
                                IM_COL32(248, 116, 150, 255), IM_COL32(238, 98, 136, 255));
    const float tile = plan.S(300.0f);
    for (int iy = -1; a.y + float(iy) * tile * 0.5f < b.y + tile; ++iy)
        for (int ix = -1; a.x + float(ix) * tile < b.x + tile; ++ix) {
            const ImVec2 c(a.x + float(ix) * tile + ((iy & 1) ? tile * 0.5f : 0.0f), a.y + float(iy) * tile * 0.5f);
            dl->AddQuadFilled(ImVec2(c.x, c.y - tile * 0.5f), ImVec2(c.x + tile * 0.5f, c.y), ImVec2(c.x, c.y + tile * 0.5f),
                              ImVec2(c.x - tile * 0.5f, c.y), IM_COL32(255, 255, 255, 13));
        }
    const float step = plan.S(176.0f), drift = std::fmod(time * plan.S(9.0f), step);
    int row = 0;
    for (float y = a.y - step; y < b.y + step; y += step * 0.62f, ++row)
        for (float x = a.x - step + ((row & 1) ? step * 0.5f : 0.0f) + drift; x < b.x + step; x += step)
            Wrench(dl, ImVec2(x, y), plan.S(54.0f), -0.62f, IM_COL32(255, 255, 255, 30), plan.S(4.0f));
}

/// Leaving after new content: the game restarts to load it (its window closes for a moment) and comes back
/// on the main menu by itself.
void ReloadScreen(ImDrawList* dl, const Plan& plan, const Fonts& f, float time) {
    const ImVec2 a = plan.P(330, 340), b = plan.P(1590, 740);
    dl->AddRectFilled(ImVec2(a.x + plan.S(12), a.y + plan.S(14)), ImVec2(b.x + plan.S(12), b.y + plan.S(14)), kCardShadow,
                      plan.S(30));
    dl->AddRectFilled(a, b, kCardTop, plan.S(30));
    dl->AddRect(a, b, kOrange, plan.S(30), 0, plan.S(6));
    auto centred = [&](ImFont* font, float size, float y, ImU32 color, const std::string& text, bool shadow) {
        const ImVec2 t = Measure(font, plan.S(size), text);
        const ImVec2 at((a.x + b.x - t.x) * 0.5f, plan.P(0, y).y);
        if (shadow) ShadowText(dl, font, plan.S(size), at, color, kCardEdge, plan.S(4), text, 0.2f);
        else Text(dl, font, plan.S(size), at, color, text, 0.2f);
    };
    centred(f.display, 64, 392, kWhite, "ADDING YOUR NEW CONTENT", true);
    for (int i = 0; i < 3; ++i) {
        const float glow = 0.5f + 0.5f * std::sin(time * 6.0f - float(i) * 0.9f);
        dl->AddCircleFilled(plan.P(900.0f + float(i) * 60.0f, 520), plan.S(14.0f + 6.0f * glow), Fade(kOrange, 0.45f + 0.55f * glow));
    }
    centred(f.display, 28, 584, kWhite, "THE GAME RESTARTS TO LOAD IT AND COMES BACK ON THE MAIN MENU.", false);
    centred(f.display, 24, 640, IM_COL32(255, 214, 160, 255), "THE WINDOW CLOSES FOR A FEW SECONDS. NOTHING TO PRESS.", false);
}

/// A blue button of the header (Upload Custom Content, Settings): orange text, dark edge; a glow when chosen.
bool HeaderButton(ImDrawList* dl, const Fonts& f, const Plan& plan, const char* id, ImVec2 a, ImVec2 b,
                  const std::string& label, float text_size, bool focused, float pulse) {
    if (focused) dl->AddRect(ImVec2(a.x - plan.S(6), a.y - plan.S(6)), ImVec2(b.x + plan.S(6), b.y + plan.S(6)),
                             Fade(kGlow, 0.65f + 0.35f * pulse), plan.S(6), 0, plan.S(5));
    dl->AddRectFilled(a, b, kButtonFill);
    dl->AddRect(a, b, kButtonEdge, 0.0f, 0, plan.S(7));
    float size = plan.S(text_size);
    while (size > plan.S(12) && Measure(f.display, size, label).x > (b.x - a.x) - plan.S(28)) size -= plan.S(1);
    const ImVec2 t = Measure(f.display, size, label);
    Text(dl, f.display, size, ImVec2((a.x + b.x - t.x) * 0.5f, (a.y + b.y - t.y) * 0.5f), kOrange, label, 0.18f);
    ImGui::SetCursorScreenPos(a);
    return ImGui::InvisibleButton(id, ImVec2(b.x - a.x, b.y - a.y));
}

/// One card: an item, or EMPTY; turned a little; bigger with a yellow edge when chosen.
void CardFace(ImDrawList* dl, const Fonts& f, const Plan& plan, ImVec2 a, ImVec2 b, float angle, const Item* item,
              bool focused, float pulse) {
    const int start = dl->VtxBuffer.Size;
    const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
    if (focused) {
        const float grow = 1.045f;
        a = ImVec2(c.x + (a.x - c.x) * grow, c.y + (a.y - c.y) * grow);
        b = ImVec2(c.x + (b.x - c.x) * grow, c.y + (b.y - c.y) * grow);
    }
    const float u = (b.x - a.x) / 300.0f; // the card's own unit (300 wide)
    auto at = [&](float x, float y) { return ImVec2(a.x + x * u, a.y + y * u); };
    dl->AddRectFilled(ImVec2(a.x + plan.S(10), a.y + plan.S(9)), ImVec2(b.x + plan.S(10), b.y + plan.S(9)), kCardShadow);
    if (focused)
        dl->AddRectFilled(ImVec2(a.x - plan.S(9), a.y - plan.S(9)), ImVec2(b.x + plan.S(9), b.y + plan.S(9)),
                          Fade(kGlow, 0.35f + 0.25f * pulse), plan.S(8));
    dl->AddRectFilledMultiColor(a, b, kCardTop, kCardTop, kCardBottom, kCardBottom);
    dl->AddRect(a, b, focused ? kGlow : kCardEdge, 0.0f, 0, plan.S(focused ? 5.0f : 2.5f));
    if (!item) {
        const float size = 44.0f * u;
        const std::string empty = "EMPTY";
        const ImVec2 t = Measure(f.comic, size, empty);
        OutlinedText(dl, f.comic, size, ImVec2(c.x - t.x * 0.5f, c.y - t.y * 0.5f - 8.0f * u), kEmptyFill, kEmptyEdge,
                     2.6f * u, empty, 0.08f);
    } else {
        // The picture: a white frame with a black edge; the category's name when there is no picture.
        const ImVec2 pa = at(24, 20), pb = at(276, 158);
        dl->AddRectFilled(pa, pb, IM_COL32(252, 234, 240, 255));
        ImTextureData* tex = item->thumb ? ThumbTexture(item->id) : nullptr;
        if (item->thumb) WantThumb(item->id);
        if (tex) {
            const float aspect = (pb.x - pa.x) / (pb.y - pa.y), half = 0.5f / aspect;
            dl->AddImage(ImTextureRef(tex->GetTexRef()), pa, pb, ImVec2(0.0f, 0.5f - half), ImVec2(1.0f, 0.5f + half));
        } else {
            const std::string what = Upper(item->label.empty() ? "Mod" : item->label);
            float size = 32.0f * u;
            while (size > 12.0f * u && Measure(f.display, size, what).x > (pb.x - pa.x) - 20.0f * u) size -= 1.0f;
            const ImVec2 t = Measure(f.display, size, what);
            Text(dl, f.display, size, ImVec2((pa.x + pb.x - t.x) * 0.5f, (pa.y + pb.y - t.y) * 0.5f),
                 IM_COL32(20, 18, 24, 255), what, 0.15f);
        }
        dl->AddRect(pa, pb, IM_COL32(10, 10, 12, 255), 0.0f, 0, 5.5f * u);
        const float width = 276.0f * u - 24.0f * u;
        const std::string name = Fit(f.display, 25.0f * u, Upper(item->name), width);
        ImVec2 t = Measure(f.display, 25.0f * u, name);
        Text(dl, f.display, 25.0f * u, ImVec2(c.x - t.x * 0.5f, a.y + 166.0f * u), kOrange, name, 0.15f);
        const std::string by = Fit(f.display, 21.0f * u, "by: " + item->owner, width);
        t = Measure(f.display, 21.0f * u, by);
        Text(dl, f.display, 21.0f * u, ImVec2(c.x - t.x * 0.5f, a.y + 196.0f * u), kOrange, by, 0.15f);
        float y = a.y + 234.0f * u;
        for (const std::string& line : Wrap(f.display, 16.5f * u, item->description, width, 2)) {
            t = Measure(f.display, 16.5f * u, line);
            Text(dl, f.display, 16.5f * u, ImVec2(c.x - t.x * 0.5f, y), kOrange, line, 0.15f);
            y += 21.0f * u;
        }
        const std::string foot = Upper(item->label.empty() ? "Other" : item->label) + "  -  " + Size(item->size);
        t = Measure(f.display, 14.0f * u, foot);
        Text(dl, f.display, 14.0f * u, ImVec2(c.x - t.x * 0.5f, b.y - 26.0f * u), IM_COL32(190, 222, 255, 220), foot);
        // Its state, at the top right corner.
        const char* badge = item->update ? "UPDATE" : item->state == "installed" ? "INSTALLED"
                          : item->state == "cloud" ? "CLOUD" : item->state == "lobby" ? "LOBBY"
                          : item->has_code ? "CODE" : nullptr;
        if (badge) {
            const ImU32 color = item->update ? IM_COL32(255, 200, 40, 255) : item->state == "installed"
                                ? IM_COL32(70, 200, 100, 255) : item->state == "cloud" ? IM_COL32(40, 190, 220, 255)
                                : item->state == "lobby" ? IM_COL32(170, 110, 240, 255) : IM_COL32(235, 70, 60, 255);
            t = Measure(f.display, 15.0f * u, badge);
            const ImVec2 ba(b.x - t.x - 26.0f * u, a.y - 12.0f * u), bb(b.x + 6.0f * u, a.y + t.y - 2.0f * u);
            dl->AddRectFilled(ba, bb, color, 8.0f * u);
            dl->AddRect(ba, bb, IM_COL32(20, 20, 30, 200), 8.0f * u, 0, 2.0f * u);
            Text(dl, f.display, 15.0f * u, ImVec2(ba.x + 10.0f * u, ba.y + 1.0f * u), kWhite, badge);
        }
    }
    Turn(dl, start, c, angle);
}

enum class Pad { Square, Cross, Circle, Triangle, Options };

/// A PlayStation button, drawn: a dark disc with its symbol.
void PadGlyph(ImDrawList* dl, ImVec2 c, float r, Pad pad) {
    dl->AddCircleFilled(c, r, IM_COL32(30, 28, 36, 255), 32);
    dl->AddCircle(c, r, IM_COL32(96, 92, 108, 255), 32, r * 0.10f);
    const float k = r * 0.46f, th = r * 0.17f;
    switch (pad) {
    case Pad::Square:
        dl->AddRect(ImVec2(c.x - k * 0.8f, c.y - k * 0.8f), ImVec2(c.x + k * 0.8f, c.y + k * 0.8f), IM_COL32(242, 140, 214, 255),
                    0.0f, 0, th);
        break;
    case Pad::Cross:
        dl->AddLine(ImVec2(c.x - k, c.y - k), ImVec2(c.x + k, c.y + k), IM_COL32(124, 174, 255, 255), th);
        dl->AddLine(ImVec2(c.x - k, c.y + k), ImVec2(c.x + k, c.y - k), IM_COL32(124, 174, 255, 255), th);
        break;
    case Pad::Circle:
        dl->AddCircle(c, k * 0.95f, IM_COL32(255, 92, 92, 255), 24, th);
        break;
    case Pad::Triangle:
        dl->AddTriangle(ImVec2(c.x, c.y - k), ImVec2(c.x + k * 0.98f, c.y + k * 0.72f), ImVec2(c.x - k * 0.98f, c.y + k * 0.72f),
                        IM_COL32(84, 226, 184, 255), th);
        break;
    case Pad::Options:
        for (int i = -1; i <= 1; ++i)
            dl->AddLine(ImVec2(c.x - k * 0.8f, c.y + float(i) * k * 0.55f), ImVec2(c.x + k * 0.8f, c.y + float(i) * k * 0.55f),
                        kWhite, th * 0.8f);
        break;
    }
}

struct Prompt {
    bool has_pad;
    Pad pad;
    std::string text;
    ImU32 color;
    int action; // 0 none, 1 refresh, 2 select, 3 back, 4 quit, 5 restart, 6 previous page, 7 next page
};

// ---- popups: a card's details, Quit Game ----
void DetailPopup(float scale, const std::vector<Item>& items, bool busy) {
    if (open_detail) {
        ImGui::OpenPopup("###cnp_detail");
        open_detail = false;
    }
    for (const Item& it : items) // the newest state of the item (after an install...)
        if (it.id == detail_item.id) detail_item = it;
    ImGui::SetNextWindowSize(ImVec2(920.0f * scale, 0.0f), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("###cnp_detail", nullptr,
                                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize))
        return;
    const Item& item = detail_item;
    const Fonts f = GetFonts();
    const float picture = 300.0f * scale;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(p, ImVec2(p.x + picture, p.y + picture), IM_COL32(252, 234, 240, 255));
    if (ImTextureData* tex = item.thumb ? ThumbTexture(item.id) : nullptr) {
        dl->AddImage(ImTextureRef(tex->GetTexRef()), p, ImVec2(p.x + picture, p.y + picture));
    } else {
        const std::string what = Upper(item.label.empty() ? "Mod" : item.label);
        const ImVec2 t = Measure(f.display, 30.0f * scale, what);
        Text(dl, f.display, 30.0f * scale, ImVec2(p.x + (picture - t.x) * 0.5f, p.y + (picture - t.y) * 0.5f),
             IM_COL32(20, 18, 24, 255), what, 0.15f);
    }
    dl->AddRect(p, ImVec2(p.x + picture, p.y + picture), IM_COL32(10, 10, 12, 255), 0.0f, 0, 5.0f * scale);
    ImGui::Dummy(ImVec2(picture, picture));
    ImGui::SameLine(0.0f, 24.0f * scale);
    ImGui::BeginGroup();
    {
        const ImVec2 q = ImGui::GetCursorScreenPos();
        const std::string name = Upper(item.name);
        ShadowText(dl, f.display, 38.0f * scale, q, kOrange, IM_COL32(0, 0, 0, 120), 2.0f * scale, name, 0.15f);
        ImGui::Dummy(ImVec2(Measure(f.display, 38.0f * scale, name).x + 10.0f * scale, 44.0f * scale));
    }
    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f), "by: %s", item.owner.c_str());
    Chip(item.label.empty() ? "Other" : item.label, CategoryColor(item.category));
    if (item.has_code) Chip("Code", kBad);
    if (item.update) Chip("Update", kWarn);
    ImGui::NewLine();
    ImGui::TextColored(kGrey, "%s  -  %.0f download%s", Size(item.size).c_str(), item.downloads,
                       item.downloads == 1.0 ? "" : "s");
    if (!item.racers.empty() && !item.fallback.empty())
        ImGui::TextColored(kGrey, "Players without it see: %s", RacerName(item.fallback).c_str());
    if (item.has_code)
        ImGui::TextColored(kBad, "Has code patches: they run on your PC. Install only if you trust who made it.");
    ImGui::Spacing();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 540.0f * scale);
    ImGui::TextUnformatted(item.description.empty() ? "No description." : item.description.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    const ImVec2 button(200.0f * scale, 44.0f * scale);
    ImGui::BeginDisabled(busy);
    if (item.state == "none") {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1.0f, 0.55f, 0.08f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.66f, 0.22f, 1.0f));
        if (ImGui::Button("Install", button)) {
            if (item.has_code) {
                confirm_code_id = item.id;
                confirm_code_name = item.name;
            } else {
                Install(item, false);
            }
        }
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Download it and keep it.");
        ImGui::SameLine();
        ImGui::BeginDisabled(item.has_code);
        if (ImGui::Button("Play from the cloud", ImVec2(button.x * 1.25f, button.y)))
            Action("Getting " + item.name + " from the cloud", {"play", item.id},
                   [](const Json& r) { AfterChange(r, "Ready to play:"); });
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip(item.has_code ? "Content with code patches can only be installed."
                                            : "Kept while you use it, removed when the cloud cache is full.");
    } else {
        if (item.update) {
            if (ImGui::Button("Update", button)) Install(item, item.has_code);
        } else if (item.state != "installed") {
            if (ImGui::Button("Keep it", button)) Install(item, item.has_code);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Install it for good.");
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, kGood);
            ImGui::Button("Installed", button);
            ImGui::PopStyleColor();
        }
        ImGui::SameLine();
        if (ImGui::Button("Uninstall", button))
            Action("Removing " + item.name, {"uninstall", item.id}, [](const Json& r) { AfterChange(r, "Removed"); });
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Back", button) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        ImGui::CloseCurrentPopup();
    {
        std::scoped_lock lock{state_mutex};
        if (st.busy)
            ImGui::ProgressBar(st.progress >= 0 ? st.progress / 100.0f : -1.0f * float(ImGui::GetTime()),
                               ImVec2(-1.0f, 0.0f), st.busy_text.c_str());
        else if (!st.message.empty())
            ImGui::TextColored(st.message_error ? kBad : kGood, "%s", st.message.c_str());
    }
    ImGui::EndPopup();
}

void QuitPopup(float scale) {
    if (open_quit) {
        ImGui::OpenPopup("###cnp_quit");
        open_quit = false;
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("###cnp_quit", nullptr,
                                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize))
        return;
    const Fonts f = GetFonts();
    const ImVec2 q = ImGui::GetCursorScreenPos();
    Text(ImGui::GetWindowDrawList(), f.display, 34.0f * scale, q, kOrange, "QUIT GAME?", 0.15f);
    ImGui::Dummy(ImVec2(300.0f * scale, 42.0f * scale));
    ImGui::TextUnformatted("Close the game and return to the desktop?");
    ImGui::Spacing();
    const ImVec2 button(180.0f * scale, 44.0f * scale);
    if (ImGui::Button("Quit", button)) BbOverlay::QuitGame();
    ImGui::SameLine();
    if (ImGui::Button("Back", button) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void UploadPopup(float scale) {
    if (open_upload) {
        ImGui::OpenPopup("Upload Custom Content###cnp_upload");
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
    if (!ImGui::BeginPopupModal("Upload Custom Content###cnp_upload", nullptr, ImGuiWindowFlags_NoSavedSettings)) return;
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

void Shown(bool main_menu) {
    from_main_menu = main_menu;
    leaving = false;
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
    ImGui::SetNextWindowPos(vp->Pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(vp->Size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    const bool visible = ImGui::Begin("###cnp_content", nullptr,
                                      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(3);
    if (!visible) {
        ImGui::End();
        return true;
    }
    bool busy, listing, online, status_known, restart_pending, content_changed;
    std::string account, hub_error, list_error, busy_text, message;
    bool message_error;
    int total, progress;
    std::chrono::steady_clock::time_point message_at;
    std::vector<Item> items;
    {
        std::scoped_lock lock{state_mutex};
        busy = st.busy;
        listing = st.listing;
        online = st.online;
        status_known = st.status_known;
        restart_pending = st.restart_pending;
        content_changed = st.content_changed;
        account = st.account;
        hub_error = st.hub_error;
        list_error = st.list_error;
        busy_text = st.busy_text;
        total = st.total;
        progress = st.progress;
        items = st.items;
        message = st.message;
        message_error = st.message_error;
        message_at = st.message_at;
    }
    if (int(items.size()) > kPerPage) items.resize(kPerPage);
    if (needs_list && online) RequestList();
    const int pages = std::max(1, (total + kPerPage - 1) / kPerPage);

    // The plan: 1920 x 1080, centred in the window (the page's colours fill all of it).
    Plan plan;
    plan.s = std::min(vp->Size.x / 1920.0f, vp->Size.y / 1080.0f);
    plan.origin = ImVec2(vp->Pos.x + (vp->Size.x - 1920.0f * plan.s) * 0.5f, vp->Pos.y + (vp->Size.y - 1080.0f * plan.s) * 0.5f);
    const Fonts f = GetFonts();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float time = float(ImGui::GetTime());
    const float pulse = 0.5f + 0.5f * std::sin(time * 5.0f);
    const ImVec2 view_a = vp->Pos, view_b(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y);
    Backdrop(dl, view_a, view_b, plan, time);

    // Leaving after content changed (from the main menu): the reload screen, then the restart. run.py prepares
    // the launch again with the new content, and that start goes straight to the main menu
    // (BB_QUICK_START, src/runtime_quick_start.c).
    const bool reload_on_leave = from_main_menu && content_changed;
    if (leaving && !busy) {
        leaving = false;
        if (!reload_on_leave) {
            ImGui::End();
            return false;
        }
        reload_frames = 0;
    }
    if (reload_frames >= 0) {
        ReloadScreen(dl, plan, f, time);
        if (++reload_frames > 4) RestartNow(); // drawn and shown first: the process ends there
        ImGui::End();
        return true;
    }

    // Input first (the drawing below shows where the choice is). Not while a popup is up: it has its own.
    bool close = false;
    int action = 0; // 1 refresh, 2 select, 3 back, 4 quit, 5 restart, 6 previous page, 7 next page
    const bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (!popup) {
        auto pressed = [](ImGuiKey a, ImGuiKey b = ImGuiKey_None) {
            return ImGui::IsKeyPressed(a, true) || (b != ImGuiKey_None && ImGui::IsKeyPressed(b, true));
        };
        if (pressed(ImGuiKey_GamepadDpadLeft, ImGuiKey_LeftArrow)) {
            if (focus > 0 && focus % kColumns) --focus;
            else if (focus == -1) focus = -2;
        }
        if (pressed(ImGuiKey_GamepadDpadRight, ImGuiKey_RightArrow)) {
            if (focus >= 0 && focus % kColumns < kColumns - 1) ++focus;
            else if (focus == -2) focus = -1;
        }
        if (pressed(ImGuiKey_GamepadDpadUp, ImGuiKey_UpArrow)) {
            if (focus >= kColumns) focus -= kColumns;
            else if (focus >= 0) focus = -1;
        }
        if (pressed(ImGuiKey_GamepadDpadDown, ImGuiKey_DownArrow)) {
            if (focus == -1) focus = kColumns - 1;
            else if (focus == -2) focus = kColumns - 2;
            else if (focus < kColumns) focus += kColumns;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
            ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
            action = 2;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false) || ImGui::IsKeyPressed(ImGuiKey_F5, false)) action = 1;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false))
            action = 3;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false)) action = 4;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false) && restart_pending) action = 5;
        if (pressed(ImGuiKey_GamepadL1, ImGuiKey_PageUp)) action = 6;
        if (pressed(ImGuiKey_GamepadR1, ImGuiKey_PageDown)) action = 7;
        if (ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.0f) action = ImGui::GetIO().MouseWheel < 0.0f ? 7 : 6;
    }
    const bool mouse_moved = ImGui::GetIO().MouseDelta.x != 0.0f || ImGui::GetIO().MouseDelta.y != 0.0f;

    // Header: the welcome, the rules, Settings and Upload Custom Content at the top right.
    ShadowText(dl, f.display, plan.S(50), plan.P(26, 16), kWhite, IM_COL32(70, 0, 24, 110), plan.S(3),
               "WELCOME TO CUSTOM CONTENT!", 0.2f);
    Text(dl, f.display, plan.S(22), plan.P(36, 84), kWhite, "THIS IS THE PLACE FOR PEOPLE TO SHARE USERMADE CONTENT,", 0.2f);
    Text(dl, f.display, plan.S(22), plan.P(26, 112), kWhite, "REMEMBER TO KEEP THINGS PG 13 HERE, AND FOLLOW THE RULES",
         0.2f);
    if (HeaderButton(dl, f, plan, "##settings", plan.P(1262, 46), plan.P(1416, 124), "SETTINGS", 24, focus == -2, pulse)) {
        focus = -2;
        action = 2;
    }
    if (ImGui::IsItemHovered() && mouse_moved) focus = -2;
    if (HeaderButton(dl, f, plan, "##upload", plan.P(1444, 28), plan.P(1866, 142), "UPLOAD CUSTOM CONTENT", 31,
                     focus == -1, pulse)) {
        focus = -1;
        action = 2;
    }
    if (ImGui::IsItemHovered() && mouse_moved) focus = -1;
    dl->AddLine(plan.P(56, 170), plan.P(1862, 167), IM_COL32(255, 255, 255, 235), plan.S(3.5f));

    // The cards: 5 x 2, each turned a little.
    static const float kTurn[kPerPage] = {-0.018f, 0.011f, -0.008f, 0.015f, -0.012f, 0.012f, -0.016f, 0.007f, -0.011f, 0.016f};
    for (int i = 0; i < kPerPage; ++i) {
        const int col = i % kColumns, row = i / kColumns;
        const ImVec2 a = plan.P(62.0f + float(col) * 372.0f, 232.0f + float(row) * 372.0f);
        const ImVec2 b(a.x + plan.S(300), a.y + plan.S(318));
        const Item* item = i < int(items.size()) ? &items[size_t(i)] : nullptr;
        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##card", ImVec2(b.x - a.x, b.y - a.y))) {
            focus = i;
            action = 2;
        }
        if (ImGui::IsItemHovered() && mouse_moved) focus = i;
        ImGui::PopID();
        if (focus != i) CardFace(dl, f, plan, a, b, kTurn[i], item, false, pulse);
    }
    if (focus >= 0 && focus < kPerPage) { // the chosen card last, over its neighbours
        const int col = focus % kColumns, row = focus / kColumns;
        const ImVec2 a = plan.P(62.0f + float(col) * 372.0f, 232.0f + float(row) * 372.0f);
        CardFace(dl, f, plan, a, ImVec2(a.x + plan.S(300), a.y + plan.S(318)), kTurn[focus],
                 focus < int(items.size()) ? &items[size_t(focus)] : nullptr, true, pulse);
    }

    // What the hub says, over the cards when there is nothing to show.
    std::string notice, detail;
    if (!status_known) notice = "CONNECTING TO THE CONTENT HUB...";
    else if (!online) {
        notice = "THE CONTENT HUB IS NOT ANSWERING";
        detail = (hub_error.empty() ? std::string() : hub_error + "  ") + "Check its address in SETTINGS.";
    } else if (!list_error.empty()) notice = Upper(list_error);
    else if (listing && items.empty()) notice = "LOADING...";
    else if (items.empty() && page == 1) {
        notice = "NOTHING HERE YET";
        detail = "Be the first: UPLOAD CUSTOM CONTENT, at the top right.";
    }
    if (!notice.empty()) {
        const ImVec2 na = plan.P(560, 520), nb = plan.P(1360, detail.empty() ? 590 : 640);
        dl->AddRectFilled(na, nb, IM_COL32(10, 34, 82, 236), plan.S(16));
        dl->AddRect(na, nb, kOrange, plan.S(16), 0, plan.S(4));
        const std::string line = Fit(f.display, plan.S(30), notice, nb.x - na.x - plan.S(40));
        ImVec2 t = Measure(f.display, plan.S(30), line);
        Text(dl, f.display, plan.S(30), ImVec2((na.x + nb.x - t.x) * 0.5f, na.y + plan.S(18)), kOrange, line, 0.15f);
        if (!detail.empty()) {
            const std::string d = Fit(ImGui::GetFont(), plan.S(20), detail, nb.x - na.x - plan.S(40));
            t = Measure(ImGui::GetFont(), plan.S(20), d);
            Text(dl, ImGui::GetFont(), plan.S(20), ImVec2((na.x + nb.x - t.x) * 0.5f, na.y + plan.S(68)), kWhite, d);
        }
    }

    // What is happening: a progress bar, or the last message for a while.
    const bool recent = std::chrono::steady_clock::now() - message_at < std::chrono::seconds(10);
    if (busy || (recent && !message.empty())) {
        const ImVec2 sa = plan.P(470, 930), sb = plan.P(1450, 972);
        dl->AddRectFilled(sa, sb, IM_COL32(10, 34, 82, 236), plan.S(21));
        if (busy && progress >= 0)
            dl->AddRectFilled(sa, ImVec2(sa.x + (sb.x - sa.x) * float(progress) / 100.0f, sb.y), IM_COL32(255, 140, 20, 200),
                              plan.S(21));
        else if (busy) {
            const float x = std::fmod(time * 0.6f, 1.0f);
            dl->AddRectFilled(ImVec2(sa.x + (sb.x - sa.x) * std::max(0.0f, x - 0.2f), sa.y),
                              ImVec2(sa.x + (sb.x - sa.x) * x, sb.y), IM_COL32(255, 140, 20, 170), plan.S(21));
        }
        dl->AddRect(sa, sb, busy ? kOrange : message_error ? IM_COL32(255, 90, 80, 255) : IM_COL32(90, 220, 120, 255),
                    plan.S(21), 0, plan.S(3));
        const std::string shown = !busy ? message
                                  : leaving ? busy_text + "... You leave this page when it is done (Back again: leave now)."
                                            : busy_text + "...";
        const std::string text = Fit(ImGui::GetFont(), plan.S(20), shown, sb.x - sa.x - plan.S(40));
        const ImVec2 t = Measure(ImGui::GetFont(), plan.S(20), text);
        Text(dl, ImGui::GetFont(), plan.S(20), ImVec2((sa.x + sb.x - t.x) * 0.5f, (sa.y + sb.y - t.y) * 0.5f), kWhite, text);
    }

    // The bottom bar: who is signed in, and the buttons.
    const float bar_y = plan.P(0, 990).y;
    dl->AddRectFilledMultiColor(ImVec2(view_a.x, bar_y - plan.S(14)), ImVec2(view_b.x, bar_y), IM_COL32(253, 236, 241, 0),
                                IM_COL32(253, 236, 241, 0), IM_COL32(253, 236, 241, 150), IM_COL32(253, 236, 241, 150));
    dl->AddRectFilled(ImVec2(view_a.x, bar_y), view_b, kBar);
    const std::string who = account.empty() ? "NOT SIGNED IN" : account;
    Text(dl, f.comic, plan.S(31), plan.P(166, 1015), kBarText, who);
    char scroll[48];
    std::snprintf(scroll, sizeof scroll, "L1/R1 SCROLL (%d/%d)", std::min(page, pages), pages);
    std::vector<Prompt> prompts;
    if (restart_pending && !reload_on_leave)
        prompts.push_back({true, Pad::Options, "RESTART NOW", IM_COL32(214, 86, 0, 255), 5});
    prompts.push_back({true, Pad::Triangle, "QUIT GAME", kBarText, 4});
    prompts.push_back({true, Pad::Square, "REFRESH", kBarText, 1});
    prompts.push_back({true, Pad::Cross, "SELECT", kBarText, 2});
    prompts.push_back({false, Pad::Cross, scroll, kBarText, 0});
    prompts.push_back({true, Pad::Circle,
                       leaving ? "LEAVE NOW" : reload_on_leave ? "BACK + ADD CONTENT" : "BACK",
                       reload_on_leave && !leaving ? IM_COL32(214, 86, 0, 255) : kBarText, 3});
    const float glyph_r = plan.S(17), gap = plan.S(10), spacing = plan.S(40), text_size = plan.S(29);
    float width = 0.0f;
    for (const Prompt& p : prompts)
        width += (p.has_pad ? glyph_r * 2.0f + gap : 0.0f) + Measure(f.comic, text_size, p.text).x + spacing;
    float x = plan.P(1830, 0).x - width + spacing;
    const float cy = plan.P(0, 1034).y;
    for (const Prompt& p : prompts) {
        const float start = x;
        if (p.has_pad) {
            PadGlyph(dl, ImVec2(x + glyph_r, cy), glyph_r, p.pad);
            x += glyph_r * 2.0f + gap;
        }
        const ImVec2 t = Measure(f.comic, text_size, p.text);
        Text(dl, f.comic, text_size, ImVec2(x, cy - t.y * 0.5f), p.color, p.text, p.has_pad ? 0.0f : 0.12f);
        x += t.x;
        ImGui::SetCursorScreenPos(ImVec2(start, cy - plan.S(22)));
        ImGui::PushID(p.text.c_str());
        if (p.action && ImGui::InvisibleButton("##prompt", ImVec2(std::max(1.0f, x - start), plan.S(44)))) action = p.action;
        ImGui::PopID();
        x += spacing;
    }
    // Pages by mouse: the scroll text's arrows are L1 / R1; clicking its left or right half turns the page.
    {
        float px = plan.P(1830, 0).x - width + spacing;
        for (const Prompt& p : prompts) {
            const float w = (p.has_pad ? glyph_r * 2.0f + gap : 0.0f) + Measure(f.comic, text_size, p.text).x;
            if (!p.has_pad) {
                ImGui::SetCursorScreenPos(ImVec2(px, cy - plan.S(22)));
                if (ImGui::InvisibleButton("##page_back", ImVec2(w * 0.5f, plan.S(44)))) action = 6;
                ImGui::SetCursorScreenPos(ImVec2(px + w * 0.5f, cy - plan.S(22)));
                if (ImGui::InvisibleButton("##page_next", ImVec2(w * 0.5f, plan.S(44)))) action = 7;
            }
            px += w + spacing;
        }
    }

    // The action.
    switch (action) {
    case 1:
        RefreshStatus();
        needs_list = true;
        SetMessage("Refreshed.", false);
        break;
    case 2:
        if (focus == -2) open_settings = true;
        else if (focus == -1) {
            if (online) open_upload = true;
            else SetMessage("The content hub is not answering: check its address in Settings.", true);
        } else if (focus >= 0 && focus < int(items.size())) {
            detail_item = items[size_t(focus)];
            open_detail = true;
        } else {
            SetMessage("An empty slot: upload your own content with Upload Custom Content.", false);
        }
        break;
    case 3:
        if (!reload_on_leave && !(from_main_menu && busy)) close = true;
        else if (!busy) reload_frames = 0;
        else if (leaving) close = true; // Back again: leave now, the content is there from the next start
        else leaving = true;            // when the action is done (an install: the reload with it)
        break;
    case 4: open_quit = true; break;
    case 5:
        if (!busy) RestartNow();
        break;
    case 6:
    case 7: {
        const int next = std::clamp(page + (action == 7 ? 1 : -1), 1, pages);
        if (next != page && !listing) {
            page = next;
            needs_list = true;
        }
        break;
    }
    default: break;
    }

    // The popups, in the page's colours: deep blue with an orange edge.
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.04f, 0.15f, 0.34f, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.60f, 0.10f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.18f, 0.0f, 0.06f, 0.55f));
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.08f, 0.32f, 0.62f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.09f, 0.36f, 0.64f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.15f, 0.47f, 0.78f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.0f, 0.55f, 0.08f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.02f, 0.09f, 0.22f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.02f, 0.10f, 0.24f, 0.6f));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(1.0f, 0.84f, 0.25f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 3.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 14.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f * scale, 18.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f * scale);
    DetailPopup(scale, items, busy);
    QuitPopup(scale);
    UploadPopup(scale);
    SettingsPopup(scale);
    CodePopup(scale);
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor(10);
    ImGui::End();
    return !close;
}

} // namespace CnpContent
