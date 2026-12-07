// SPDX-License-Identifier: GPL-3.0-or-later
// D6 on-screen display: see overlay.h.
#include "overlay.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <new>

#include "config.h"
#include "tessera/session_format.h"
#include "log.h"
#include "pacing.h"
#include "sysstats.h"

namespace tessera {
namespace overlay {
namespace {
// Layout at 1080p; everything scales with the back buffer's height (1x to
// 2.5x) and is drawn at that size: no blocky upscaling.
constexpr int kBaseW = 276;
constexpr double kMaxScale = 2.5;
constexpr int kMaxW = 692, kMaxH = 320;
constexpr int kMaxRows = 40;  // corner rows with an inset, top and bottom

// Palette: the picture holds indices; write() turns them into pixels.
enum : uint8_t {
    kBack, kBorder, kGrid, kLine, kSpike, kCpuTrace,
    kFill = 16,       // + 0..15: area under the line, faint at the bottom to stronger at the top
    kSpikeFill = 32,  // the same under spikes
    kText = 48,       // + 0..31: text coverage from the background to the full colour
    kLabel = 80,
    kApiInk = 112,    // + 0..31: row labels in their colour (API, GPU, CPU, VRAM)
    kGpuInk = 144,
    kCpuInk = 176,
    kVramInk = 208,
    kInks = 240
};
constexpr uint8_t kBackRgb[3] = {13, 15, 20};
constexpr uint8_t kBorderRgb[3] = {46, 51, 64};
constexpr uint8_t kGridRgb[3] = {58, 64, 80};
constexpr uint8_t kLineRgb[3] = {96, 230, 160};
constexpr uint8_t kSpikeRgb[3] = {255, 122, 92};
constexpr uint8_t kApiRgb[3] = {255, 196, 92};
constexpr uint8_t kGpuRgb[3] = {96, 230, 160};
constexpr uint8_t kCpuRgb[3] = {108, 180, 255};
constexpr uint8_t kVramRgb[3] = {190, 140, 255};
constexpr uint8_t kTextRgb[3] = {244, 246, 250};
constexpr uint8_t kLabelRgb[3] = {128, 136, 154};

uint8_t mix(uint8_t a, uint8_t b, int num, int den) { return static_cast<uint8_t>(a + (b - a) * num / den); }

void palette(uint8_t (&rgb)[kInks][3]) {
    for (int c = 0; c < 3; ++c) {
        rgb[kBack][c] = kBackRgb[c];
        rgb[kBorder][c] = kBorderRgb[c];
        rgb[kGrid][c] = kGridRgb[c];
        rgb[kLine][c] = kLineRgb[c];
        rgb[kSpike][c] = kSpikeRgb[c];
        rgb[kCpuTrace][c] = mix(kBackRgb[c], kLabelRgb[c], 55, 100);
        for (int i = 0; i < 16; ++i) {
            rgb[kFill + i][c] = mix(kBackRgb[c], kLineRgb[c], 3 + i * 27 / 15, 100);
            rgb[kSpikeFill + i][c] = mix(kBackRgb[c], kSpikeRgb[c], 5 + i * 30 / 15, 100);
        }
        for (int i = 0; i < 32; ++i) {
            rgb[kText + i][c] = mix(kBackRgb[c], kTextRgb[c], i, 31);
            rgb[kLabel + i][c] = mix(kBackRgb[c], kLabelRgb[c], i, 31);
            rgb[kApiInk + i][c] = mix(kBackRgb[c], kApiRgb[c], i, 31);
            rgb[kGpuInk + i][c] = mix(kBackRgb[c], kGpuRgb[c], i, 31);
            rgb[kCpuInk + i][c] = mix(kBackRgb[c], kCpuRgb[c], i, 31);
            rgb[kVramInk + i][c] = mix(kBackRgb[c], kVramRgb[c], i, 31);
        }
    }
}

// Anti-aliased glyphs, made with GDI once per size (Bahnschrift, the DIN-like
// face Windows 10 and 11 ship, else Segoe UI; grey antialiasing), kept as
// 0..31 coverage. Digits all take the widest digit's advance (tabular), so
// numbers keep their width and place as they change.
constexpr char kChars[] = "0123456789.-%ABCDFGMPRSUVaklmnsu";
constexpr int kGlyphs = sizeof(kChars) - 1;
constexpr int kFontMaxH = 90, kGlyphMaxW = 64;
struct Font {
    int px = 0, height = 0, ascent = 0;
    int ink_top = 0;  // first row with ink in the digits (the line box has room above)
    int left[kGlyphs], w[kGlyphs], adv[kGlyphs];
    int digit_adv = 0;
    uint8_t cov[kGlyphs][kFontMaxH][kGlyphMaxW];
};
Font g_medium, g_small;  // labels and values, units

bool is_digit(char c) { return c >= '0' && c <= '9'; }

HFONT face(int px, const wchar_t* name, int weight) {
    return CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH, name);
}

bool make_font(Font& f, int px, bool semibold) {
    if (f.px == px) return true;
    f.px = 0;
    bool ok = false;
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = 128;
    bi.bmiHeader.biHeight = -128;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    HFONT font = face(px, semibold ? L"Bahnschrift SemiBold" : L"Bahnschrift", FW_NORMAL);
    if (dc && bmp && font) {
        const HGDIOBJ old_bmp = SelectObject(dc, bmp);
        HGDIOBJ old_font = SelectObject(dc, font);
        wchar_t got[32] = {};
        GetTextFaceW(dc, 32, got);
        if (wcsncmp(got, L"Bahnschrift", 11) != 0) {  // not installed: Segoe UI
            SelectObject(dc, old_font);
            DeleteObject(font);
            font = face(px, L"Segoe UI", semibold ? FW_SEMIBOLD : FW_NORMAL);
            old_font = SelectObject(dc, font);
        }
        SetTextColor(dc, RGB(255, 255, 255));
        SetBkColor(dc, RGB(0, 0, 0));
        SetBkMode(dc, OPAQUE);
        TEXTMETRICW tm;
        GetTextMetricsW(dc, &tm);
        f.height = tm.tmHeight < kFontMaxH ? tm.tmHeight : kFontMaxH;
        f.ascent = tm.tmAscent;
        f.ink_top = f.height;
        ok = true;
        const auto* px32 = static_cast<const uint32_t*>(bits);
        for (int g = 0; g < kGlyphs; ++g) {
            const wchar_t ch = static_cast<wchar_t>(kChars[g]);
            SIZE sz = {};
            GetTextExtentPoint32W(dc, &ch, 1, &sz);
            memset(bits, 0, 128 * 128 * 4);
            TextOutW(dc, 16, 0, &ch, 1);
            GdiFlush();
            int x0 = 128, x1 = 0;
            for (int y = 0; y < f.height; ++y)
                for (int x = 0; x < 128; ++x)
                    if (px32[y * 128 + x] & 0xFF00) {
                        x0 = x < x0 ? x : x0;
                        x1 = x + 1 > x1 ? x + 1 : x1;
                    }
            if (x1 <= x0) x0 = x1 = 16;
            if (x1 - x0 > kGlyphMaxW) x1 = x0 + kGlyphMaxW;
            f.left[g] = x0 - 16;
            f.w[g] = x1 - x0;
            f.adv[g] = sz.cx;
            for (int y = 0; y < f.height; ++y)
                for (int x = 0; x < f.w[g]; ++x) {
                    const uint32_t v = (px32[y * 128 + x0 + x] >> 8) & 0xFF;  // green: grey antialiasing
                    f.cov[g][y][x] = static_cast<uint8_t>((v * 31 + 127) / 255);
                    if (f.cov[g][y][x] && ch >= L'0' && ch <= L'9' && y < f.ink_top) f.ink_top = y;
                }
        }
        f.digit_adv = 0;
        for (int g = 0; g < kGlyphs; ++g)
            if (is_digit(kChars[g]) && f.adv[g] > f.digit_adv) f.digit_adv = f.adv[g];
        SelectObject(dc, old_font);
        SelectObject(dc, old_bmp);
    }
    if (font) DeleteObject(font);
    if (bmp) DeleteObject(bmp);
    if (dc) DeleteDC(dc);
    if (ok) f.px = px;
    return ok;
}

uint8_t g_img[kMaxH][kMaxW];  // palette index per pixel
int g_w = 0, g_h = 0;         // picture size
int g_inset[kMaxH];           // rounded corners: pixels left out at each end of a row
double g_f = 1.0;             // scale
int g_pad = 10, g_gx = 0, g_gy = 0, g_gw = 0, g_gh = 0;  // padding, graph rectangle
int g_row_h = 0;  // one text row: API, GPU, CPU, VRAM from the top
bool g_fonts = false;

// Frame times of the main chain, in microseconds (one graph column each):
// on screen (the line) and present to present (the faint line under it).
constexpr int kRing = 1024;
uint32_t g_ring[kRing], g_cring[kRing];
int g_count = 0, g_at = 0;
int64_t g_freq = 0;
// Frames waiting for their GPU finish, oldest first (present thread only).
struct Pending {
    uint64_t index;
    int64_t present, done;
    int sync;   // refreshes, 0 none or unknown
    bool gpu;   // a GPU finish is coming
    bool have;  // it came (exact)
};
constexpr int kPending = 16;
Pending g_pend[kPending];
int g_pend_head = 0, g_pend_n = 0;
// GPU finishes from the trace thread: one writer, read by the present thread.
struct GpuNote {
    uint64_t index;
    int64_t qpc;
    bool exact;
};
constexpr uint32_t kNotes = 64;
GpuNote g_notes[kNotes];
std::atomic<uint32_t> g_note_put{0};
uint32_t g_note_get = 0;
std::atomic<int> g_refresh_mhz{0};
int64_t g_p_present = 0, g_p_shown = 0, g_lag = 0;  // previous frame; GPU finish after the present
// The display's own times (DXGI frame statistics), when the chain gives them:
// the graph then shows them, not the estimate. Present thread only.
struct Counted {
    uint32_t count;   // the chain's present count
    int64_t present;  // its present_mark() time
};
constexpr uint32_t kCounted = 32;
Counted g_counted[kCounted];
int64_t g_mark_qpc = 0;    // the last present_mark()
uint32_t g_s_count = 0;    // the last present seen on screen ...
int64_t g_s_qpc = 0;       // ... and the refresh it came on
uint32_t g_s_refresh = 0;  // ... and that refresh's count
int64_t g_stats_at = 0;    // when the statistics last showed a new present
// Text, refreshed twice a second from the frames since the last refresh.
int64_t g_text_at = 0;
int g_text_frames = 0;
char g_fps[16] = "-", g_ms[16] = "-";
// The rows above the API's: CPU, GPU and VRAM, each a value and a unit.
struct Cell {
    const char* label;
    uint8_t ink;
    char value[16];
    const char* unit;
};
Cell g_cells[3] = {{"CPU", kCpuInk, "-", ""}, {"GPU", kGpuInk, "-", ""}, {"VRAM", kVramInk, "-", ""}};
const char* g_api = "";  // graphics API of the chain drawn on, first row's label (like RTSS's)
uint32_t g_avg_us = 16667;
bool g_visible = true;
bool g_key_down = false;
// The picture: redone in full when the text, scale or size change, else the
// graph scrolls by the frames since the last redo, at most 60 times a second.
uint32_t g_version = 1;
int64_t g_composed_at = 0;
int g_new_frames = 0;  // at most the graph's width: more redraws it all anyway
bool g_full = true;
int g_mid = 0;       // grid row (the average)
double g_top = 1.0;  // graph scale, microseconds at the top

int glyph(char c) {
    for (int g = 0; g < kGlyphs; ++g)
        if (kChars[g] == c) return g;
    return -1;
}

int text_width(const Font& f, const char* s) {
    int w = 0;
    for (; *s; ++s) {
        const int g = glyph(*s);
        w += g < 0 ? f.px / 3 : is_digit(*s) ? f.digit_adv : f.adv[g];  // unknown: a space
    }
    return w;
}

// Draws `s` with its top at `y` (the font's line box), coverage over the background.
void put_text(const Font& f, int x, int y, const char* s, uint8_t base) {
    for (; *s; ++s) {
        const int g = glyph(*s);
        if (g < 0) {
            x += f.px / 3;
            continue;
        }
        const bool digit = is_digit(*s);
        const int shift = digit ? (f.digit_adv - f.adv[g]) / 2 : 0;  // centred in the tabular cell
        for (int r = 0; r < f.height; ++r) {
            const int yy = y + r;
            if (yy < 0 || yy >= g_h) continue;
            for (int c = 0; c < f.w[g]; ++c) {
                const int xx = x + shift + f.left[g] + c;
                const uint8_t v = f.cov[g][r][c];
                if (v && xx >= 0 && xx < g_w) g_img[yy][xx] = static_cast<uint8_t>(base + v);
            }
        }
        x += digit ? f.digit_adv : f.adv[g];
    }
}

// Graph row of a frame time.
int graph_y(uint32_t v) {
    const double f = v >= g_top ? 1.0 : v / g_top;
    return g_gy + g_gh - 1 - static_cast<int>(f * (g_gh - 1));
}

void clear_column(int x) {
    for (int y = g_gy; y < g_gy + g_gh; ++y) g_img[y][x] = (y == g_mid && (x & 2)) ? kGrid : kBack;
}

// One graph column: the frame `back` frames before the newest (0), joined to
// the frame before it, the area under it filled.
void draw_column(int x, int back) {
    const int n = g_count < g_gw ? g_count : g_gw;
    if (back >= n) return;
    const uint32_t v = g_ring[(g_at - 1 - back + 2 * kRing) % kRing];
    const int y = graph_y(v);
    int a = back + 1 < n ? graph_y(g_ring[(g_at - 2 - back + 2 * kRing) % kRing]) : y, b = y;
    if (a > b) {
        const int t = a;
        a = b;
        b = t;
    }
    const bool spike = v > 2u * g_avg_us;
    // Fill: strongest right under the line, fading to the bottom.
    const int bottom = g_gy + g_gh;
    for (int yy = b + 1; yy < bottom; ++yy)
        g_img[yy][x] = static_cast<uint8_t>((spike ? kSpikeFill : kFill) + 15 - (yy - b - 1) * 15 / (bottom - b));
    // Present to present (what a CPU-side graph shows), faint, under the on-screen line.
    {
        const int yc = graph_y(g_cring[(g_at - 1 - back + 2 * kRing) % kRing]);
        int ca = back + 1 < n ? graph_y(g_cring[(g_at - 2 - back + 2 * kRing) % kRing]) : yc, cb = yc;
        if (ca > cb) {
            const int t = ca;
            ca = cb;
            cb = t;
        }
        for (int yy = ca; yy <= cb && yy < bottom; ++yy) g_img[yy][x] = kCpuTrace;
    }
    const int thick = g_f >= 1.5 ? 1 : 0;  // a two-pixel line from 1620p up
    for (int yy = a; yy <= b + thick && yy < g_gy + g_gh; ++yy) g_img[yy][x] = spike ? kSpike : kLine;
}

void compose_full() {
    for (int y = 0; y < g_h; ++y)
        for (int x = 0; x < g_w; ++x) g_img[y][x] = kBack;
    // Border along the rounded outline.
    for (int y = 0; y < g_h; ++y) {
        const int in = g_inset[y];
        const int prev = y == 0 || y == g_h - 1 ? g_w / 2 : (y < g_h / 2 ? g_inset[y - 1] : g_inset[y + 1]);
        const int span = prev > in + 1 ? prev - in : 1;
        for (int k = 0; k < span; ++k) {
            g_img[y][in + k] = kBorder;
            g_img[y][g_w - 1 - in - k] = kBorder;
        }
    }
    // Rows like RTSS's: a coloured label on the left, then values right-aligned
    // in two columns, each with its unit after it.
    //   CPU      30 %
    //   GPU      75 %
    //   VRAM    5.2 GB
    //   D3D11    61 FPS   16.4 ms
    if (g_fonts) {
        const int col1 = g_pad + (g_w - 2 * g_pad) * 60 / 100, col2 = g_w - g_pad;
        const auto value = [](int right, int base, const char* v, const char* unit) {
            const int uw = unit[0] ? text_width(g_small, unit) : 0;
            const int sp = unit[0] ? g_small.px / 4 : 0;
            if (unit[0]) put_text(g_small, right - uw, base - g_small.ascent, unit, kLabel);
            put_text(g_medium, right - uw - sp - text_width(g_medium, v), base - g_medium.ascent, v, kText);
        };
        const auto label = [](int base, const char* s, uint8_t ink) {
            put_text(g_medium, g_pad, base - g_medium.ascent, s, ink);
        };
        int base = g_pad - g_medium.ink_top + g_medium.ascent;
        for (const Cell& c : g_cells) {
            label(base, c.label, c.ink);
            value(col1, base, c.value, c.unit);
            base += g_row_h;
        }
        label(base, g_api[0] ? g_api : "FPS", kApiInk);
        value(col1, base, g_fps, g_fps[0] != '-' && g_api[0] ? "FPS" : "");
        value(col2, base, g_ms, g_ms[0] != '-' ? "ms" : "");
    }
    // Scale: two and a half average frames tall; frames over twice the
    // average are spikes (the stutters a player notices).
    g_top = (g_avg_us * 2.5 > 10000.0 ? g_avg_us * 2.5 : 10000.0);
    g_mid = g_gy + g_gh - 1 - static_cast<int>(g_avg_us / g_top * (g_gh - 1));
    for (int x = 0; x < g_gw; ++x) clear_column(g_gx + x);
    for (int i = 0; i < g_gw; ++i) draw_column(g_gx + g_gw - 1 - i, i);
}

// The graph moves left by `k` frames; the new ones are drawn at the right.
void compose_scroll(int k) {
    if (k >= g_gw) {
        for (int x = 0; x < g_gw; ++x) clear_column(g_gx + x);
    } else {
        for (int y = g_gy; y < g_gy + g_gh; ++y)
            memmove(&g_img[y][g_gx], &g_img[y][g_gx + k], static_cast<size_t>(g_gw - k));
        for (int x = g_gw - k; x < g_gw; ++x) clear_column(g_gx + x);
        // The grid's dots stay put rather than scroll.
        for (int x = 0; x < g_gw - k; ++x) {
            uint8_t& p = g_img[g_mid][g_gx + x];
            if (p == kBack || p == kGrid) p = ((g_gx + x) & 2) ? kGrid : kBack;
        }
    }
    const int m = k < g_gw ? k : g_gw;
    for (int i = 0; i < m; ++i) draw_column(g_gx + g_gw - 1 - i, i);
}

// Size, fonts and corners for a scale.
void layout(double f) {
    g_f = f;
    g_w = static_cast<int>(kBaseW * f + 0.5);
    g_pad = static_cast<int>(10 * f + 0.5);
    g_fonts = make_font(g_medium, static_cast<int>(15 * f + 0.5), true) &&
              make_font(g_small, static_cast<int>(11 * f + 0.5), true);
    if (!g_fonts) logf("osd: fonts could not be made; no text");
    // Four text rows (digits' top to baseline, then a gap), the graph, the padding.
    const int text_h = g_fonts ? g_medium.ascent - g_medium.ink_top : static_cast<int>(11 * f);
    g_row_h = text_h + static_cast<int>(5 * f + 0.5);
    g_gx = g_pad;
    g_gw = g_w - 2 * g_pad;
    g_gy = g_pad + 3 * g_row_h + text_h + static_cast<int>(8 * f + 0.5);
    g_gh = static_cast<int>(28 * f + 0.5);
    g_h = g_gy + g_gh + g_pad;
    if (g_h > kMaxH) g_h = kMaxH;
    // Rounded corners of radius 7 (scaled): the pixels outside the circle per row.
    const double r = 7.0 * f;
    const int rows = static_cast<int>(r) < kMaxRows / 2 ? static_cast<int>(r) : kMaxRows / 2;
    for (int y = 0; y < g_h; ++y) g_inset[y] = 0;
    for (int i = 0; i < rows; ++i) {
        const double dy = r - (i + 0.5);
        const int in = static_cast<int>(r - sqrt(r * r - dy * dy) + 0.5);
        g_inset[i] = g_inset[g_h - 1 - i] = in;
    }
}

uint16_t to_half(float f) {  // 0..1, positive only
    if (f <= 0.0f) return 0;
    uint32_t u;
    memcpy(&u, &f, 4);
    const int e = static_cast<int>((u >> 23) & 0xFF) - 127 + 15;
    if (e <= 0) return 0;
    return static_cast<uint16_t>((e << 10) | ((u >> 13) & 0x3FF));
}

float linear(uint8_t v) {
    const float c = v / 255.0f;
    return c <= 0.04045f ? c / 12.92f : static_cast<float>(pow((c + 0.055) / 1.055, 2.4));
}

// SMPTE ST.2084 code (0..1023) for an sRGB value shown at up to 200 nits.
uint32_t pq10(uint8_t v) {
    const double y = linear(v) * 200.0 / 10000.0;
    const double p = pow(y, 0.1593017578125);
    const double e = pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375);
    return static_cast<uint32_t>(e * 1023.0 + 0.5);
}

bool hotkey_pressed() {
    const int key = config().osd_key;
    if (!key) return false;
    const bool down = (GetAsyncKeyState(key) & 0x8000) != 0;
    const bool rising = down && !g_key_down;
    g_key_down = down;
    if (!rising) return false;
    const int mods = config().osd_mods;
    auto held = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    if (((mods & 1) != 0) != held(VK_SHIFT) || ((mods & 2) != 0) != held(VK_CONTROL) ||
        ((mods & 4) != 0) != held(VK_MENU))
        return false;
    // Only while the game has the keyboard.
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}
}  // namespace

namespace {
uint32_t to_us(int64_t ticks) {
    const int64_t us = ticks * 1000000 / g_freq;
    return us < 0 ? 0u : us > 0x7FFFFFFF ? 0x7FFFFFFFu : static_cast<uint32_t>(us);
}

// The frame's time on screen, as the app's Session tab estimates it.
void resolve(const Pending& f) {
    int64_t ready = f.present + g_lag;
    if (f.have) {
        g_lag = f.done > f.present ? f.done - f.present : 0;
        ready = f.done > f.present ? f.done : f.present;
    }
    // A longer gap (loading, alt-tab) is not a frame: the graph starts over from here.
    if (!g_p_present || f.present < g_p_present || f.present - g_p_present > g_freq) {
        g_p_present = f.present;
        g_p_shown = ready;
        return;
    }
    const int mhz = g_refresh_mhz.load(std::memory_order_relaxed);
    int64_t shown = ready > g_p_shown ? ready : g_p_shown;
    if (f.sync > 0 && mhz > 0) {
        const int64_t floor = g_p_shown + static_cast<int64_t>(f.sync * (g_freq * 1000.0 / mhz));
        shown = floor > shown ? floor : shown;
    }
    // The display's own times stand in while they come (display_stats()).
    if (!g_stats_at || f.present - g_stats_at > g_freq / 2) {
        g_ring[g_at] = to_us(shown - g_p_shown);
        g_cring[g_at] = to_us(f.present - g_p_present);
        g_at = (g_at + 1) % kRing;
        if (g_count < kRing) ++g_count;
        if (g_new_frames < kMaxW) ++g_new_frames;
    }
    ++g_text_frames;
    g_p_present = f.present;
    g_p_shown = shown;
}
}  // namespace

void present_mark(uint64_t index, uint32_t flags, bool gpu) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!g_freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_freq = f.QuadPart;
        g_text_at = now.QuadPart;
    }
    if (g_pend_n == kPending) {  // never left waiting longer than this
        resolve(g_pend[g_pend_head]);
        g_pend_head = (g_pend_head + 1) % kPending;
        --g_pend_n;
    }
    g_mark_qpc = now.QuadPart;
    Pending& p = g_pend[(g_pend_head + g_pend_n++) % kPending];
    p = {index, now.QuadPart, 0, (flags & TESSERA_FRAME_SYNC_KNOWN) ? static_cast<int>(flags & TESSERA_FRAME_SYNC_MASK) : 0,
         gpu && index, false};
    // GPU finishes so far (after adding this frame: its own may already be in).
    const uint32_t put = g_note_put.load(std::memory_order_acquire);
    if (put - g_note_get > kNotes) g_note_get = put - kNotes;
    for (; g_note_get != put; ++g_note_get) {
        const GpuNote& n = g_notes[g_note_get % kNotes];
        for (int i = 0; i < g_pend_n; ++i) {
            Pending& q = g_pend[(g_pend_head + i) % kPending];
            if (q.index == n.index && q.gpu) {
                q.have = n.exact;
                q.done = n.qpc;
                q.gpu = false;  // known: exact, or not (the lag stands in)
            }
        }
    }
    // Oldest first, each once its GPU finish is in (or late: six frames or a quarter second).
    while (g_pend_n > 0) {
        const Pending& f = g_pend[g_pend_head];
        if (f.gpu && g_pend_n <= 6 && now.QuadPart - f.present < g_freq / 4) break;
        resolve(f);
        g_pend_head = (g_pend_head + 1) % kPending;
        --g_pend_n;
    }
}

void display_stats(uint32_t count, uint32_t shown_count, int64_t shown_qpc, uint32_t shown_refresh, bool tear) {
    if (!g_freq || !count) return;
    g_counted[count % kCounted] = {count, g_mark_qpc};
    if (!shown_count || shown_qpc <= 0 || shown_count == g_s_count) return;
    // A new present on screen: the one before stayed from its refresh to this one.
    if (g_s_count && shown_count > g_s_count && shown_qpc > g_s_qpc && shown_qpc - g_s_qpc < g_freq) {
        // Several presents reached the screen since the last look (a frame
        // waits in the queue): the statistics name only the last, so the time
        // is shared between them, not drawn as one long frame. Only when as
        // many refreshes passed (each shown frame holds one at least): fewer,
        // and presents were dropped (RESTART, sync 0), so the frame before
        // really stayed that long.
        uint32_t k = shown_count - g_s_count < 8 ? shown_count - g_s_count : 8;
        if (shown_refresh - g_s_refresh < k) k = 1;
        const int64_t each = (shown_qpc - g_s_qpc) / k;
        for (uint32_t j = k; j-- > 0;) {
            const uint32_t c = shown_count - j;
            const Counted& a = g_counted[c % kCounted];
            const Counted& b = g_counted[(c - 1) % kCounted];
            const bool both = a.count == c && b.count == c - 1 && a.present > b.present;
            // Scan line sync puts the flip at the start of a blank: the statistics
            // round it to either refresh (a refresh up, then down, in the graph).
            g_ring[g_at] = tear && both ? to_us(a.present - b.present) : to_us(each);
            g_cring[g_at] = both ? to_us(a.present - b.present) : g_ring[g_at];
            g_at = (g_at + 1) % kRing;
            if (g_count < kRing) ++g_count;
            if (g_new_frames < kMaxW) ++g_new_frames;
        }
        g_stats_at = g_mark_qpc;
    }
    g_s_count = shown_count;
    g_s_qpc = shown_qpc;
    g_s_refresh = shown_refresh;
}

void gpu_done(uint64_t index, int64_t qpc, bool exact) {
    const uint32_t put = g_note_put.load(std::memory_order_relaxed);
    g_notes[put % kNotes] = {index, qpc, exact};
    g_note_put.store(put + 1, std::memory_order_release);
}

void set_refresh(int mhz) { g_refresh_mhz.store(mhz > 0 ? mhz : 0, std::memory_order_relaxed); }

bool frame(int width, int height, const char* api, Box& box) {
    if (api != g_api) {
        g_api = api;
        g_full = true;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!g_freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_freq = f.QuadPart;
        g_text_at = now.QuadPart;
    }
    const int64_t since = now.QuadPart - g_text_at;
    if (since >= g_freq / 2) {
        if (g_text_frames > 0) {
            const double s = static_cast<double>(since) / g_freq;
            g_avg_us = static_cast<uint32_t>(s * 1e6 / g_text_frames);
            snprintf(g_fps, sizeof g_fps, "%d", static_cast<int>(g_text_frames / s + 0.5));
            snprintf(g_ms, sizeof g_ms, "%.1f", g_avg_us / 1000.0);
        } else {
            snprintf(g_fps, sizeof g_fps, "-");
            snprintf(g_ms, sizeof g_ms, "-");
        }
        // GPU, CPU and VRAM from the statistics thread (started with the box).
        sysstats::start();
        const sysstats::Stats st = sysstats::get();
        const int pct[2] = {st.cpu, st.gpu};
        for (int i = 0; i < 2; ++i) {
            Cell& c = g_cells[i];
            if (pct[i] < 0) {
                snprintf(c.value, sizeof c.value, "-");
                c.unit = "";
            } else {
                snprintf(c.value, sizeof c.value, "%d", pct[i]);
                c.unit = "%";
            }
        }
        Cell& v = g_cells[2];
        if (!st.vram_mb) {
            snprintf(v.value, sizeof v.value, "-");
            v.unit = "";
        } else {
            if (st.vram_mb >= 1024) {
                snprintf(v.value, sizeof v.value, "%.1f", st.vram_mb / 1024.0);
                v.unit = "GB";
            } else {
                snprintf(v.value, sizeof v.value, "%u", st.vram_mb);
                v.unit = "MB";
            }
        }
        g_text_at = now.QuadPart;
        g_text_frames = 0;
        g_full = true;  // new text and scale
    }
    if (hotkey_pressed()) {
        g_visible = !g_visible;
        g_full = true;
    }
    if (!g_visible) return false;
    double f = height / 1080.0;
    f = f < 1.0 ? 1.0 : f > kMaxScale ? kMaxScale : f;
    f = static_cast<int>(f * 4 + 0.5) / 4.0;  // quarter steps: 1440p is 1.25x, 2160p 2x
    if (f != g_f || !g_w) {
        layout(f);  // fonts made here: once per size
        g_full = true;
    }
    const int m = static_cast<int>(12 * f + 0.5);
    if (width < g_w + 2 * m || height < g_h + 2 * m) return false;
    const int corner = config().osd_corner;
    box.w = g_w;
    box.h = g_h;
    box.x = (corner & 1) ? width - g_w - m : m;
    box.y = (corner & 2) ? height - g_h - m : m;
    if (g_full) {
        compose_full();
    } else if (g_new_frames > 0 && now.QuadPart - g_composed_at >= g_freq / 60) {
        compose_scroll(g_new_frames);
    } else {
        return true;  // the last picture
    }
    g_full = false;
    g_new_frames = 0;
    g_composed_at = now.QuadPart;
    if (++g_version == 0) g_version = 1;
    return true;
}

uint32_t version() { return g_version; }

int rects(Rect* out) {
    // Rows with the same inset make one rectangle; the corners stay the game's.
    int n = 0, y = 0;
    while (y < g_h && n < kMaxRects) {
        int e = y + 1;
        while (e < g_h && g_inset[e] == g_inset[y]) ++e;
        out[n++] = {g_inset[y], y, g_w - 2 * g_inset[y], e - y};
        y = e;
    }
    return n;
}

void write(PixelKind kind, void* dst, size_t pitch, bool pq) {
    // The inks change only with the format: kept between frames.
    static uint64_t ink[kInks];
    static int ink_kind = -1;
    const int key = kind * 2 + (pq ? 1 : 0);
    if (ink_kind != key) {
        uint8_t rgb[kInks][3];
        palette(rgb);
        for (int i = 0; i < kInks; ++i) {
            const uint8_t r = rgb[i][0], g = rgb[i][1], b = rgb[i][2];
            switch (kind) {
                case kRGBA8: ink[i] = r | g << 8 | b << 16 | 0xFFu << 24; break;
                case kBGRA8: ink[i] = b | g << 8 | r << 16 | 0xFFu << 24; break;
                case kRGB10A2:
                    ink[i] = pq ? pq10(r) | pq10(g) << 10 | pq10(b) << 20 | 3u << 30
                                : (r * 1023u / 255u) | (g * 1023u / 255u) << 10 | (b * 1023u / 255u) << 20 | 3u << 30;
                    break;
                case kRGBA16F:
                    ink[i] = static_cast<uint64_t>(to_half(linear(r))) | static_cast<uint64_t>(to_half(linear(g))) << 16 |
                             static_cast<uint64_t>(to_half(linear(b))) << 32 | static_cast<uint64_t>(0x3C00) << 48;
                    break;
                default: return;
            }
        }
        ink_kind = key;
    }
    for (int y = 0; y < g_h; ++y) {
        const uint8_t* src = g_img[y];
        uint8_t* row = static_cast<uint8_t*>(dst) + pitch * static_cast<size_t>(y);
        if (kind == kRGBA16F) {
            uint64_t* o = reinterpret_cast<uint64_t*>(row);
            for (int x = 0; x < g_w; ++x) o[x] = ink[src[x]];
        } else {
            uint32_t* o = reinterpret_cast<uint32_t*>(row);
            for (int x = 0; x < g_w; ++x) o[x] = static_cast<uint32_t>(ink[src[x]]);
        }
    }
}
}  // namespace overlay

namespace {
using overlay::PixelKind;

PixelKind kind_of(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return overlay::kRGBA8;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return overlay::kBGRA8;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return overlay::kRGB10A2;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return overlay::kRGBA16F;
        default: return overlay::kNone;
    }
}

uint8_t g_buf[overlay::kMaxBytes];  // D3D11 upload source (one presenting thread at a time)
std::atomic<bool> g_logged{false};

constexpr int kSlots = 3;        // D3D12 upload buffers
constexpr int kBackBuffers = 16;  // DXGI's most
// {3b9e61d2-0f47-4c8a-9d15-62a7e4c0b8f3}: our tag on a back buffer, so a new
// resource at a freed one's address is never taken for it.
constexpr GUID kBackBufferTag = {0x3b9e61d2, 0x0f47, 0x4c8a, {0x9d, 0x15, 0x62, 0xa7, 0xe4, 0xc0, 0xb8, 0xf3}};
std::atomic<uint32_t> g_tag{0};
constexpr UINT kUpPitch = (692 * 8 + 255) & ~255u;
constexpr UINT64 kUpSize = static_cast<UINT64>(kUpPitch) * 260;

// {8f2c4a17-5d3e-4b61-a0c9-7e1b3d6f2a58}
constexpr GUID kOverlayGuid = {0x8f2c4a17, 0x5d3e, 0x4b61, {0xa0, 0xc9, 0x7e, 0x1b, 0x3d, 0x6f, 0x2a, 0x58}};

// The box's GPU objects for one swap chain, in its private data: freed with it.
struct OverlayRes final : IUnknown {
    std::atomic<long> refs{1};
    bool bad = false;  // could not make them: no box on this chain
    int pq = -1;       // 10-bit chain on an HDR10 output: 1; checked once
    // Found once: the chain's API and, on D3D12, its queue (not owned: the
    // swap chain holds it and outlives us).
    int api = 0;  // 0 unknown, 11, 12
    ID3D12CommandQueue* q12 = nullptr;
    uint32_t ver = 0;  // picture in tex / up[cur]
    // D3D11
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Texture2D* tex = nullptr;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    int w = 0, h = 0;
    // D3D12
    bool made12 = false;
    D3D12_COMMAND_LIST_TYPE type12 = D3D12_COMMAND_LIST_TYPE_DIRECT;
    // One list per back buffer and upload buffer, recorded once and executed
    // again while the back buffer (its tag), box and format stay the same.
    struct Rec {
        ID3D12CommandAllocator* alloc;
        ID3D12GraphicsCommandList* list;
        uint32_t tag;  // the back buffer's tag when recorded
        uint64_t key;  // box and format when recorded
        uint64_t val;  // fence value of its last execution
    };
    // Two per back buffer and upload buffer: one may still run while the
    // other goes (2 back buffers, the CPU frames ahead of a busy GPU).
    Rec rec[kBackBuffers][kSlots][2] = {};
    uint32_t skipped = 0;  // frames without the box: every list or buffer in use
    ID3D12Resource* up[kSlots] = {};
    uint8_t* map[kSlots] = {};
    ID3D12Fence* fence = nullptr;
    uint64_t buf_val[kSlots] = {};  // fence value of the last copy reading up[i]
    int cur = -1;                   // upload buffer holding the picture
    int cur_w = 0;                  // its width in pixels
    DXGI_FORMAT cur_fmt = DXGI_FORMAT_UNKNOWN;  // and format
    uint64_t next = 0;
    HANDLE event = nullptr;

    ~OverlayRes() {
        // Our copies must be done before their allocators and buffers go.
        if (fence && next && fence->GetCompletedValue() < next && event &&
            SUCCEEDED(fence->SetEventOnCompletion(next, event)))
            WaitForSingleObject(event, 1000);
        if (tex) tex->Release();
        if (ctx) ctx->Release();
        for (int i = 0; i < kSlots; ++i)
            if (up[i]) up[i]->Release();
        for (auto& row : rec)
            for (auto& pair : row)
                for (Rec& c : pair) {
                    if (c.list) c.list->Release();
                    if (c.alloc) c.alloc->Release();
                }
        if (skipped) logf("osd: box left out of %u D3D12 frames (its copies still in use)", skipped);
        if (fence) fence->Release();
        if (event) CloseHandle(event);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        if (id != __uuidof(IUnknown)) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        *out = static_cast<IUnknown*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        const long n = --refs;
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }

    bool make12(ID3D12CommandQueue* q) {
        made12 = true;
        ID3D12Device* dev = nullptr;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return false;
        type12 = q->GetDesc().Type;
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = kUpSize;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bool ok = SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        for (int i = 0; ok && i < kSlots; ++i) {
            D3D12_RANGE none = {0, 0};
            void* p = nullptr;
            ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&up[i]))) &&
                 SUCCEEDED(up[i]->Map(0, &none, &p));
            map[i] = static_cast<uint8_t*>(p);
        }
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        dev->Release();
        return ok && event;
    }
};

OverlayRes* res_of(IDXGISwapChain* sc) {
    IUnknown* u = nullptr;
    UINT size = sizeof(u);
    if (SUCCEEDED(sc->GetPrivateData(kOverlayGuid, &size, &u)) && u) return static_cast<OverlayRes*>(u);
    auto* r = new (std::nothrow) OverlayRes;
    if (!r) return nullptr;
    if (FAILED(sc->SetPrivateDataInterface(kOverlayGuid, r))) {
        r->Release();
        return nullptr;
    }
    return r;  // our reference; the swap chain holds another
}

void log_once(const char* api, DXGI_FORMAT f, bool ok) {
    if (g_logged.exchange(true)) return;
    logf("osd: %s (%s, back buffer format %d)", ok ? "drawing" : "not drawn, unsupported back buffer", api,
         static_cast<int>(f));
}

// A 10-bit swap chain on an output in HDR10 mode is taken as ST.2084 (the
// game's SetColorSpace1 is not tracked). Once per chain.
bool pq_of(IDXGISwapChain* sc, OverlayRes& r, PixelKind kind) {
    if (kind != overlay::kRGB10A2) return false;
    if (r.pq < 0) {
        r.pq = 0;
        IDXGIOutput* o = nullptr;
        if (SUCCEEDED(sc->GetContainingOutput(&o)) && o) {
            IDXGIOutput6* o6 = nullptr;
            DXGI_OUTPUT_DESC1 d;
            if (SUCCEEDED(o->QueryInterface(IID_PPV_ARGS(&o6))) && o6) {
                if (SUCCEEDED(o6->GetDesc1(&d)) && d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) r.pq = 1;
                o6->Release();
            }
            o->Release();
        }
    }
    return r.pq == 1;
}

void draw11(IDXGISwapChain* sc, OverlayRes& r) {
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) return;
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    overlay::Box b;
    const PixelKind kind = kind_of(d.Format);
    const bool fits = overlay::frame(static_cast<int>(d.Width), static_cast<int>(d.Height), "D3D11", b);
    if (fits && (kind == overlay::kNone || d.SampleDesc.Count != 1)) log_once("D3D11", d.Format, false);
    if (fits && kind != overlay::kNone && d.SampleDesc.Count == 1) {
        if (!r.tex || r.fmt != d.Format || r.w != b.w || r.h != b.h) {
            if (r.tex) r.tex->Release();
            r.tex = nullptr;
            r.ver = 0;
            ID3D11Device* dev = nullptr;
            r.ctx->GetDevice(&dev);
            D3D11_TEXTURE2D_DESC t = {};
            t.Width = static_cast<UINT>(b.w);
            t.Height = static_cast<UINT>(b.h);
            t.MipLevels = t.ArraySize = 1;
            t.Format = d.Format;
            t.SampleDesc.Count = 1;
            t.Usage = D3D11_USAGE_DEFAULT;
            if (FAILED(dev->CreateTexture2D(&t, nullptr, &r.tex))) r.tex = nullptr;
            dev->Release();
            r.fmt = d.Format;
            r.w = b.w;
            r.h = b.h;
        }
        if (r.tex) {
            // Uploaded only when the picture changed; copied every frame.
            if (r.ver != overlay::version()) {
                const UINT pitch = static_cast<UINT>(b.w) * (kind == overlay::kRGBA16F ? 8 : 4);
                overlay::write(kind, g_buf, pitch, pq_of(sc, r, kind));
                r.ctx->UpdateSubresource(r.tex, 0, nullptr, g_buf, pitch, 0);
                r.ver = overlay::version();
            }
            overlay::Rect rc[overlay::kMaxRects];
            const int n = overlay::rects(rc);
            for (int i = 0; i < n; ++i) {
                const D3D11_BOX sb = {static_cast<UINT>(rc[i].x), static_cast<UINT>(rc[i].y), 0,
                                      static_cast<UINT>(rc[i].x + rc[i].w), static_cast<UINT>(rc[i].y + rc[i].h), 1};
                r.ctx->CopySubresourceRegion(bb, 0, static_cast<UINT>(b.x + rc[i].x), static_cast<UINT>(b.y + rc[i].y),
                                             0, r.tex, 0, &sb);
            }
            log_once("D3D11", d.Format, true);
        }
    }
    bb->Release();
}

// Records list `c`: back buffer PRESENT -> COPY_DEST, the copy, back to PRESENT.
bool record12(OverlayRes& r, OverlayRes::Rec& c, ID3D12Resource* bb, ID3D12Resource* up, DXGI_FORMAT fmt,
              const overlay::Box& b, UINT pitch) {
    if (!c.alloc) {
        ID3D12Device* dev = nullptr;
        if (FAILED(r.q12->GetDevice(IID_PPV_ARGS(&dev)))) return false;
        const bool ok = SUCCEEDED(dev->CreateCommandAllocator(r.type12, IID_PPV_ARGS(&c.alloc))) &&
                        SUCCEEDED(dev->CreateCommandList(0, r.type12, c.alloc, nullptr, IID_PPV_ARGS(&c.list)));
        dev->Release();
        if (!ok) return false;
    } else if (FAILED(c.alloc->Reset()) || FAILED(c.list->Reset(c.alloc, nullptr))) {
        return false;
    }
    D3D12_RESOURCE_BARRIER bar = {};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = bb;
    bar.Transition.Subresource = 0;
    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    c.list->ResourceBarrier(1, &bar);
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = bb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = up;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format = fmt;
    src.PlacedFootprint.Footprint.Width = static_cast<UINT>(b.w);
    src.PlacedFootprint.Footprint.Height = static_cast<UINT>(b.h);
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    overlay::Rect rc[overlay::kMaxRects];
    const int n = overlay::rects(rc);
    for (int i = 0; i < n; ++i) {
        const D3D12_BOX sb = {static_cast<UINT>(rc[i].x), static_cast<UINT>(rc[i].y), 0,
                              static_cast<UINT>(rc[i].x + rc[i].w), static_cast<UINT>(rc[i].y + rc[i].h), 1};
        c.list->CopyTextureRegion(&dst, static_cast<UINT>(b.x + rc[i].x), static_cast<UINT>(b.y + rc[i].y), 0, &src,
                                  &sb);
    }
    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    c.list->ResourceBarrier(1, &bar);
    return SUCCEEDED(c.list->Close());
}

void draw12(IDXGISwapChain* sc, OverlayRes& r) {
    ID3D12CommandQueue* q = r.q12;
    // Asked each frame: a wrapper of another tool may hand out a tear-off.
    IDXGISwapChain3* s3 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&s3)))) return;
    const UINT bbi = s3->GetCurrentBackBufferIndex();
    s3->Release();
    ID3D12Resource* bb = nullptr;
    if (bbi >= static_cast<UINT>(kBackBuffers) || FAILED(sc->GetBuffer(bbi, IID_PPV_ARGS(&bb)))) return;
    const D3D12_RESOURCE_DESC d = bb->GetDesc();
    overlay::Box b;
    const PixelKind kind = kind_of(d.Format);
    const bool fits = overlay::frame(static_cast<int>(d.Width), static_cast<int>(d.Height), "D3D12", b);
    const bool usable = kind != overlay::kNone && d.SampleDesc.Count == 1 &&
                        d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    if (fits && !usable) log_once("D3D12", d.Format, false);
    if (fits && usable && !r.made12 && !r.make12(q)) {
        r.bad = true;
        logf("osd: D3D12 objects could not be made, no box on this swap chain");
    }
    // Never wait: a list or buffer still in use (GPU far behind) skips the box.
    const bool go = fits && usable && !r.bad;
    const uint64_t done = go ? r.fence->GetCompletedValue() : 0;
    const UINT bpp = kind == overlay::kRGBA16F ? 8 : 4;
    const UINT pitch = (static_cast<UINT>(b.w) * bpp + 255) & ~255u;
    // A changed picture goes into the next upload buffer that no copy still reads.
    int src_buf = r.cur;
    const bool stale = r.cur_w != b.w || r.cur_fmt != d.Format;  // the last picture's size or format
    if (go && (r.cur < 0 || r.ver != overlay::version() || stale)) {
        // All busy (GPU far behind): the last picture again, never a wait.
        const int j = (r.cur + 1) % kSlots;
        if (done >= r.buf_val[j]) {
            overlay::write(kind, r.map[j], pitch, pq_of(sc, r, kind));
            r.cur = src_buf = j;
            r.cur_w = b.w;
            r.cur_fmt = d.Format;
            r.ver = overlay::version();
        } else if (stale) {
            src_buf = -1;
        }
    }
    const uint64_t key = static_cast<uint64_t>(b.x) | static_cast<uint64_t>(b.y) << 16 |
                         static_cast<uint64_t>(b.w) << 32 | static_cast<uint64_t>(b.h) << 44 |
                         static_cast<uint64_t>(d.Format) << 56;
    uint32_t tag = 0;
    OverlayRes::Rec* c = nullptr;
    bool ready = false;
    if (go && src_buf >= 0) {
        UINT size = sizeof(tag);
        if (FAILED(bb->GetPrivateData(kBackBufferTag, &size, &tag)) || size != sizeof(tag)) tag = 0;
        // A finished list already recorded for this back buffer, else a finished one to record.
        for (OverlayRes::Rec& e : r.rec[bbi][src_buf]) {
            if (done < e.val) continue;
            if (e.list && tag && e.tag == tag && e.key == key) {
                c = &e;
                ready = true;
                break;
            }
            if (!c) c = &e;
        }
        if (!c) ++r.skipped;
    }
    if (c) {
        if (!ready) {
            if (!tag) {
                tag = ++g_tag;
                if (!tag) tag = ++g_tag;
                if (FAILED(bb->SetPrivateData(kBackBufferTag, sizeof(tag), &tag))) tag = 0;
            }
            ready = tag && record12(r, *c, bb, r.up[src_buf], d.Format, b, pitch);
            c->tag = ready ? tag : 0;
            c->key = key;
            if (!ready && !c->list) {
                r.bad = true;
                logf("osd: D3D12 command list could not be made, no box on this swap chain");
            }
        }
        if (ready) {
            ID3D12CommandList* lists[] = {c->list};
            q->ExecuteCommandLists(1, lists);
            if (SUCCEEDED(q->Signal(r.fence, r.next + 1))) {
                ++r.next;
                c->val = r.next;
                r.buf_val[src_buf] = r.next;
            } else {
                r.bad = true;  // the list can't be known free again
                logf("osd: D3D12 Signal failed, no box on this swap chain");
            }
            log_once("D3D12", d.Format, true);
        }
    }
    bb->Release();
}
}  // namespace

void overlay_present_dxgi(IDXGISwapChain* sc) {
    OverlayRes* r = res_of(sc);
    if (!r) return;
    if (!r->bad && !r->api) {
        // D3D12: the queue the chain was made for (GetDevice does not give it).
        ID3D11Device* dev = nullptr;
        if (ID3D12CommandQueue* q = pacing_queue(sc)) {
            r->q12 = q;
            r->api = 12;
        } else if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&dev)))) {
            dev->GetImmediateContext(&r->ctx);
            dev->Release();
            if (r->ctx) r->api = 11;
        }
        if (!r->api) r->bad = true;
    }
    if (!r->bad) {
        if (r->api == 12) draw12(sc, *r);
        else draw11(sc, *r);
    }
    r->Release();
}
}  // namespace tessera
