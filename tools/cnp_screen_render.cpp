// Create and Play: the Custom Content screen drawn without the game, into a picture (a developer check).
//
// Builds gpu/shim/cnp_content.cpp with Dear ImGui and a small software rasterizer, runs frames against a
// real hub (the client is the real scripts/cnp_client.py), and writes PPM pictures of the screen and of
// its Upload Content menu. ImGui's own checks (IM_ASSERT: unbalanced Begin/End, Push/Pop) abort here as
// they would in the game.
//
//   c++ -std=c++20 -O2 -Igpu/third_party/imgui tools/cnp_screen_render.cpp gpu/third_party/imgui/imgui*.cpp \
//       -pthread -lz -o out/cnp-screen-render
//   BB_CNP_PYTHON=python3 BB_CNP_CLIENT=scripts/cnp_client.py BB_CNP_DATA=<data> BB_ART_DIR=art \
//       out/cnp-screen-render <font.ttf> <out prefix>
#include <cassert>
#include <zlib.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#define IM_ASSERT(x) do { if (!(x)) { std::fprintf(stderr, "IM_ASSERT failed: %s (%s:%d)\n", #x, __FILE__, __LINE__); std::abort(); } } while (0)
#include "../gpu/shim/cnp_content.cpp"

extern "C" void runtime_restart(void) { std::puts("restart asked"); }
namespace BbOverlay {
ImFont* render_display = nullptr;
ImFont* render_comic = nullptr;
void QuitGame() { std::puts("quit asked"); }
void ContentFonts(ImFont** display, ImFont** comic) {
    *display = render_display;
    *comic = render_comic;
}
} // namespace BbOverlay
extern "C" int runtime_room_members(char[][24], int) { return 0; }
extern "C" void runtime_cnp_roster(const char[][24], int) {}

// The overlay's decoder needs miniz; this one is the same kind (8-bit grey/RGB/RGBA, not interlaced,
// box-filtered to width x height) on zlib.
namespace BbOverlay {
bool DecodeImage(const unsigned char* png, size_t size, std::vector<unsigned char>& rgba, int width, int height) {
    if (size < 33 || std::memcmp(png, "\x89PNG\r\n\x1a\n", 8) != 0) return false;
    auto be32 = [](const unsigned char* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; };
    uint32_t w = be32(png + 16), h = be32(png + 20);
    const int depth = png[24], type = png[25], interlace = png[28];
    const int channels = type == 0 ? 1 : type == 2 ? 3 : type == 4 ? 2 : type == 6 ? 4 : 0;
    if (depth != 8 || !channels || interlace || !w || !h || w > 8192 || h > 8192) return false;
    std::vector<unsigned char> idat;
    for (size_t at = 8; at + 12 <= size;) {
        const uint32_t len = be32(png + at);
        if (at + 12 + len > size) return false;
        if (!std::memcmp(png + at + 4, "IDAT", 4)) idat.insert(idat.end(), png + at + 8, png + at + 8 + len);
        at += 12 + len;
    }
    const size_t stride = size_t(w) * channels;
    std::vector<unsigned char> raw((stride + 1) * h);
    uLongf got = raw.size();
    if (uncompress(raw.data(), &got, idat.data(), idat.size()) != Z_OK || got != raw.size()) return false;
    std::vector<unsigned char> img(stride * h), prev(stride, 0);
    for (uint32_t y = 0; y < h; ++y) {
        const unsigned char* line = &raw[y * (stride + 1)];
        unsigned char* out = &img[y * stride];
        for (size_t x = 0; x < stride; ++x) {
            const int a = x >= size_t(channels) ? out[x - channels] : 0, b = prev[x],
                      c = x >= size_t(channels) ? prev[x - channels] : 0;
            int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
            const int paeth = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
            const int f[] = {0, a, b, (a + b) / 2, paeth};
            out[x] = (unsigned char)(line[1 + x] + (line[0] <= 4 ? f[line[0]] : 0));
        }
        std::memcpy(prev.data(), out, stride);
    }
    rgba.assign(size_t(width) * height * 4, 0);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const uint32_t sx0 = uint32_t(x) * w / width, sx1 = std::max(sx0 + 1, uint32_t(x + 1) * w / width);
            const uint32_t sy0 = uint32_t(y) * h / height, sy1 = std::max(sy0 + 1, uint32_t(y + 1) * h / height);
            unsigned sum[4] = {}, n = 0;
            for (uint32_t sy = sy0; sy < sy1; ++sy)
                for (uint32_t sx = sx0; sx < sx1; ++sx, ++n) {
                    const unsigned char* s = &img[sy * stride + sx * channels];
                    unsigned px[4] = {s[0], channels >= 3 ? s[1] : s[0], channels >= 3 ? s[2] : s[0],
                                      channels == 4 ? s[3] : channels == 2 ? s[1] : 255u};
                    for (int k = 0; k < 4; ++k) sum[k] += px[k];
                }
            for (int k = 0; k < 4; ++k) rgba[(size_t(y) * width + x) * 4 + k] = (unsigned char)(sum[k] / n);
        }
    return true;
}
} // namespace BbOverlay

namespace {
constexpr int W = 1920, H = 1080;
std::vector<float> frame(size_t(W) * H * 3);

void Sample(ImTextureData* t, float u, float v, float out[4]) {
    if (!t || !t->Pixels) { out[0] = out[1] = out[2] = out[3] = 1.0f; return; }
    int x = std::clamp(int(u * t->Width), 0, t->Width - 1), y = std::clamp(int(v * t->Height), 0, t->Height - 1);
    if (t->Format == ImTextureFormat_Alpha8) {
        out[0] = out[1] = out[2] = 1.0f;
        out[3] = t->Pixels[size_t(y) * t->Width + x] / 255.0f;
        return;
    }
    const unsigned char* p = (const unsigned char*)t->Pixels + (size_t(y) * t->Width + x) * 4;
    for (int i = 0; i < 4; ++i) out[i] = p[i] / 255.0f;
}

void Raster(ImDrawData* dd) {
    if (dd->Textures)
        for (ImTextureData* t : *dd->Textures)
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID((ImTextureID)(intptr_t)t);
                t->SetStatus(ImTextureStatus_OK);
            } else if (t->Status == ImTextureStatus_WantDestroy) {
                t->SetTexID(ImTextureID_Invalid);
                t->SetStatus(ImTextureStatus_Destroyed);
            }
    for (ImDrawList* dl : dd->CmdLists) {
        for (const ImDrawCmd& cmd : dl->CmdBuffer) {
            if (cmd.UserCallback) continue;
            ImTextureData* tex = (ImTextureData*)(intptr_t)cmd.GetTexID();
            const int cx0 = std::max(0, int(cmd.ClipRect.x)), cy0 = std::max(0, int(cmd.ClipRect.y));
            const int cx1 = std::min(W, int(cmd.ClipRect.z)), cy1 = std::min(H, int(cmd.ClipRect.w));
            for (unsigned i = 0; i + 2 < cmd.ElemCount; i += 3) {
                const ImDrawVert* v[3];
                for (int k = 0; k < 3; ++k) v[k] = &dl->VtxBuffer[cmd.VtxOffset + dl->IdxBuffer[cmd.IdxOffset + i + k]];
                const float area = (v[1]->pos.x - v[0]->pos.x) * (v[2]->pos.y - v[0]->pos.y) -
                                   (v[2]->pos.x - v[0]->pos.x) * (v[1]->pos.y - v[0]->pos.y);
                if (std::fabs(area) < 1e-6f) continue;
                int x0 = std::max(cx0, int(std::floor(std::min({v[0]->pos.x, v[1]->pos.x, v[2]->pos.x}))));
                int x1 = std::min(cx1, int(std::ceil(std::max({v[0]->pos.x, v[1]->pos.x, v[2]->pos.x}))));
                int y0 = std::max(cy0, int(std::floor(std::min({v[0]->pos.y, v[1]->pos.y, v[2]->pos.y}))));
                int y1 = std::min(cy1, int(std::ceil(std::max({v[0]->pos.y, v[1]->pos.y, v[2]->pos.y}))));
                for (int y = y0; y < y1; ++y)
                    for (int x = x0; x < x1; ++x) {
                        const float px = x + 0.5f, py = y + 0.5f;
                        float w0 = ((v[1]->pos.x - px) * (v[2]->pos.y - py) - (v[2]->pos.x - px) * (v[1]->pos.y - py)) / area;
                        float w1 = ((v[2]->pos.x - px) * (v[0]->pos.y - py) - (v[0]->pos.x - px) * (v[2]->pos.y - py)) / area;
                        float w2 = 1.0f - w0 - w1;
                        if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                        const float u = w0 * v[0]->uv.x + w1 * v[1]->uv.x + w2 * v[2]->uv.x;
                        const float vv = w0 * v[0]->uv.y + w1 * v[1]->uv.y + w2 * v[2]->uv.y;
                        float tc[4];
                        Sample(tex, u, vv, tc);
                        float col[4];
                        for (int c = 0; c < 4; ++c) {
                            const float a = ((v[0]->col >> (8 * c)) & 255) / 255.0f, b = ((v[1]->col >> (8 * c)) & 255) / 255.0f,
                                        d = ((v[2]->col >> (8 * c)) & 255) / 255.0f;
                            col[c] = (w0 * a + w1 * b + w2 * d) * tc[c];
                        }
                        float* f = &frame[(size_t(y) * W + x) * 3];
                        for (int c = 0; c < 3; ++c) f[c] = f[c] * (1.0f - col[3]) + col[c] * col[3];
                    }
            }
        }
    }
}

void Background() {
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            float* f = &frame[(size_t(y) * W + x) * 3];
            f[0] = 0.15f + 0.25f * x / W;
            f[1] = 0.35f + 0.2f * y / H;
            f[2] = 0.65f;
        }
}

void Save(const char* path) {
    Background();
    Raster(ImGui::GetDrawData()); // the last frame's (only pictures that are saved are drawn)
    FILE* out = std::fopen(path, "wb");
    std::fprintf(out, "P6\n%d %d\n255\n", W, H);
    for (float f : frame) std::fputc(int(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f), out);
    std::fclose(out);
}

void Frames(int count, float wait_ms) {
    for (int i = 0; i < count; ++i) {
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        if (!CnpContent::Draw(1.0f)) std::fprintf(stderr, "screen closed itself\n");
        ImGui::Render();
        if (ImDrawData* dd = ImGui::GetDrawData(); dd && dd->Textures)
            for (ImTextureData* t : *dd->Textures)   // the textures "uploaded" every frame, as a backend does
                if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                    t->SetTexID((ImTextureID)(intptr_t)t);
                    t->SetStatus(ImTextureStatus_OK);
                }
        std::this_thread::sleep_for(std::chrono::milliseconds(int(wait_ms)));
    }
}

bool Idle() {
    std::scoped_lock lock{CnpContent::state_mutex};
    bool thumbs = true;
    for (auto& [id, t] : CnpContent::st.thumbs) thumbs = thumbs && t.state != 1;
    return !CnpContent::st.busy && !CnpContent::st.listing && !CnpContent::st.local_loading && thumbs &&
           CnpContent::st.status_known;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(W, H);
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    io.Fonts->AddFontFromFileTTF(argv[1], 18.0f);
    if (const char* art = std::getenv("BB_ART_DIR")) {
        BbOverlay::render_display = io.Fonts->AddFontFromFileTTF((std::string(art) + "/ctr-menu.ttf").c_str(), 40.0f);
        BbOverlay::render_comic = io.Fonts->AddFontFromFileTTF((std::string(art) + "/ctr-title.ttf").c_str(), 40.0f);
    }
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 12.0f; s.FrameRounding = 6.0f; s.ChildRounding = 8.0f; s.WindowPadding = ImVec2(16, 12);
    s.FramePadding = ImVec2(10, 5); s.ItemSpacing = ImVec2(10, 7);
    CnpContent::Shown(true);
    for (int i = 0; i < 600 && !(i > 20 && Idle()); ++i) Frames(1, 50);
    Frames(3, 300);
    for (int i = 0; i < 200 && !Idle(); ++i) Frames(1, 50);
    Frames(2, 10);
    std::string base = argv[2];
    Save((base + "-browse.ppm").c_str());
    // Something installed: Back now adds it (the bottom bar says so), and Back shows the reload screen.
    {
        std::scoped_lock lock{CnpContent::state_mutex};
        CnpContent::st.restart_pending = CnpContent::st.content_changed = true;
    }
    Frames(2, 10);
    Save((base + "-installed.ppm").c_str());
    io.AddKeyEvent(ImGuiKey_Backspace, true); // Back (the gamepad's needs a gamepad backend)
    Frames(1, 10);
    io.AddKeyEvent(ImGuiKey_Backspace, false);
    Frames(2, 10);
    Save((base + "-reload.ppm").c_str());
    Frames(4, 10); // the restart is asked once the screen has been shown
    {
        std::scoped_lock lock{CnpContent::state_mutex};
        CnpContent::st.restart_pending = CnpContent::st.content_changed = false;
    }
    CnpContent::reload_frames = -1;
    Frames(2, 10);
    // A card's details: the first card.
    {
        std::scoped_lock lock{CnpContent::state_mutex};
        if (!CnpContent::st.items.empty()) {
            CnpContent::detail_item = CnpContent::st.items.front();
            CnpContent::open_detail = true;
        }
    }
    Frames(3, 10);
    for (int i = 0; i < 100 && !Idle(); ++i) Frames(1, 50);
    Frames(2, 10);
    Save((base + "-detail.ppm").c_str());
    ImGui::ClosePopupsOverWindow(nullptr, false);
    Frames(2, 10);
    // The Upload Content menu, its first mod chosen.
    CnpContent::open_upload = true;
    Frames(2, 10);
    for (int i = 0; i < 200 && !Idle(); ++i) Frames(1, 50);
    {
        std::scoped_lock lock{CnpContent::state_mutex};
        if (!CnpContent::st.local.empty()) {
            const auto& m = CnpContent::st.local.front();
            CnpContent::upload_selected = 0;
            std::snprintf(CnpContent::upload_name, sizeof CnpContent::upload_name, "%s", m.name.c_str());
            for (int c = 0; c < int(std::size(CnpContent::kCategories)); ++c)
                if (m.category == CnpContent::kCategories[c].id) CnpContent::upload_category = c;
        }
    }
    Frames(3, 10);
    Save((base + "-upload.ppm").c_str());
    // Settings, in a fresh context (the Upload Content menu was left open).
    ImGui::DestroyContext();
    ImGui::CreateContext();
    ImGui::GetIO().DisplaySize = ImVec2(W, H);
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::GetIO().BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ImGui::GetIO().Fonts->AddFontFromFileTTF(argv[1], 18.0f);
    if (const char* art = std::getenv("BB_ART_DIR")) {
        BbOverlay::render_display = ImGui::GetIO().Fonts->AddFontFromFileTTF((std::string(art) + "/ctr-menu.ttf").c_str(), 40.0f);
        BbOverlay::render_comic = ImGui::GetIO().Fonts->AddFontFromFileTTF((std::string(art) + "/ctr-title.ttf").c_str(), 40.0f);
    }
    ImGui::StyleColorsDark();
    {
        std::scoped_lock lock{CnpContent::state_mutex};
        for (auto& [id, t] : CnpContent::st.thumbs) { t.texture.release(); t.state = 0; }
    }
    CnpContent::open_settings = true;
    Frames(3, 10);
    for (int i = 0; i < 100 && !Idle(); ++i) Frames(1, 50);
    Frames(2, 10);
    Save((base + "-settings.ppm").c_str());
    std::puts("rendered");
    std::fflush(stdout);
    std::_Exit(0); // the screen's worker threads wait for jobs forever, as in the game
}
