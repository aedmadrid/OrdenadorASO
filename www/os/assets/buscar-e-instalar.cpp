// buscar-e-instalar — spotlight de ASOLinux en Skia + SDL2.
//
// Busca archivos (índice en memoria, sin recorrer el disco en cada tecla) y
// apps instaladas; instala AppImages y Flatpaks en ámbito usuario mostrando
// el progreso como un quesito de porcentaje; abre apps web con User-Agent
// propio; integra ArtCraft Launcher y Duck.ai; menú contextual (abrir,
// accesos directos del .desktop, añadir/quitar del dock), recientes arriba de
// un divisor y descargas con «instalar y abrir» o «solo instalar».
//
// Permanece residente en segundo plano escuchando en /tmp/aso-buscar-<uid>.sock
// (lo abre/cierra Win/Cmd+Espacio a través de aso-hotkey).

#include <SDL.h>

#include <fontconfig/fontconfig.h>
#include <cairo.h>
#include <librsvg/rsvg.h>

#include <core/SkBitmap.h>
#include <core/SkCanvas.h>
#include <core/SkColor.h>
#include <core/SkData.h>
#include <core/SkFont.h>
#include <core/SkFontMgr.h>
#include <core/SkImage.h>
#include <core/SkImageInfo.h>
#include <core/SkPaint.h>
#include <core/SkPath.h>
#include <core/SkPathBuilder.h>
#include <core/SkRRect.h>
#include <core/SkRect.h>
#include <core/SkSamplingOptions.h>
#include <core/SkTextBlob.h>
#include <core/SkTypeface.h>
#include <ports/SkFontMgr_data.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <malloc.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#ifndef ASO_FONT_MAIN
#define ASO_FONT_MAIN "/run/current-system/sw/share/fonts/truetype/DejaVuSans.ttf"
#endif
#ifndef ASO_FONT_TITLE
#define ASO_FONT_TITLE "/run/current-system/sw/share/fonts/truetype/DejaVuSans-Bold.ttf"
#endif

using json = nlohmann::json;
namespace fs = std::filesystem;

// Paleta AEDM / spotlight oscuro.
static const SkColor COL_VERDE = SkColorSetRGB(0x36, 0xe4, 0x52);
static const SkColor COL_VERDE_OSC = SkColorSetRGB(0x1f, 0x9e, 0x38);
static const SkColor COL_ROJO = SkColorSetRGB(0xfe, 0x3d, 0x46);
static const SkColor COL_NEGRO = SkColorSetRGB(0x04, 0x04, 0x06);
static const SkColor COL_BLANCO = SkColorSetRGB(0xfd, 0xfd, 0xfd);
static const SkColor COL_FONDO = SkColorSetRGB(0x0b, 0x0d, 0x13);
static const SkColor COL_PANEL = SkColorSetRGB(0x11, 0x15, 0x1f);
static const SkColor COL_PANEL_BORDE = SkColorSetRGB(0x25, 0x2c, 0x3b);
static const SkColor COL_CAJA = SkColorSetRGB(0x16, 0x1b, 0x26);
static const SkColor COL_CAJA_BORDE = SkColorSetRGB(0x2a, 0x32, 0x42);
static const SkColor COL_TEXTO = SkColorSetRGB(0xf5, 0xf7, 0xfa);
static const SkColor COL_TEXTO2 = SkColorSetRGB(0x9a, 0xa3, 0xb2);
static const SkColor COL_TEXTO3 = SkColorSetRGB(0x6b, 0x74, 0x85);
static const SkColor COL_SEL = SkColorSetRGB(0x1c, 0x2b, 0x22);

struct DesktopAction {
    std::string key;
    std::string name;
    std::string exec;
};

struct InstalledApp {
    std::string id;
    std::string name;
    std::string exec;
    std::string icon;
    std::string source; // desktop | flatpak | appimage
    std::string desktop_path;
    std::vector<DesktopAction> actions;
};

struct AppImageEnt {
    std::string id, name, desc, url, github, asset, icon;
};

struct WebEnt {
    std::string id, name, desc, url, user_agent, icon;
};

struct FlatpakEnt {
    std::string id, name, desc, icon;
};

struct ArtcraftEnt {
    std::string id, name, desc, icon;
};

struct Catalog {
    std::vector<AppImageEnt> appimages;
    std::vector<WebEnt> web;
    std::vector<FlatpakEnt> flatpaks;
    std::vector<ArtcraftEnt> artcraft;
};

enum ResType {
    RES_APP,
    RES_FILE,
    RES_APPIMAGE,
    RES_WEB,
    RES_FLATPAK,
    RES_AI,
    RES_ARTCRAFT,
    RES_DIVIDER,
};

struct Result {
    int type = RES_APP;
    std::string key;
    std::string title;
    std::string subtitle;
    std::string badge;
    std::string data;    // exec / path / url / id
    std::string aux;     // user agent
    std::string icon_path;
    std::string desktop_id;
    std::string desktop_path;
    std::vector<DesktopAction> actions;
    bool installed = true;
    bool pinned = false;
    std::string catalog_id;
    std::string appimage_path;
    long long download_size = 0;
};

struct InstallState {
    bool active = false;
    int progress = 0;
    std::string phase;
};

struct ContextItem {
    std::string label;
    std::string action;
    bool separator = false;
};

struct FileEntry {
    std::string path;
    std::string name_lower;
    std::string path_lower;
};

struct UI {
    bool visible = false;
    std::string query;
    std::vector<Result> results;
    int selected = 0;
    int scroll = 0;
    std::string status;
    bool status_error = false;
    std::chrono::steady_clock::time_point status_time{};

    std::string hover_action;

    bool ctx_open = false;
    Result ctx_result;
    std::vector<ContextItem> ctx_items;
    int ctx_sel = -1;
    float ctx_x = 0.0f, ctx_y = 0.0f;
};

struct Hit {
    float x, y, w, h;
    std::string action;
};

static UI g_ui;
static Catalog g_catalog;
static std::vector<InstalledApp> g_apps;
static std::set<std::string> g_installed_flatpaks;
static std::set<std::string> g_pinned;
static std::vector<std::string> g_recent;
static fs::path g_home;
static fs::path g_catalog_icons_dir;
static std::string g_sock_path;
static int g_sock_fd = -1;
static bool g_daemon_mode = false;

static SDL_Window *g_win = nullptr;
static SDL_Renderer *g_ren = nullptr;
static SDL_Texture *g_tex = nullptr;
static int g_tex_w = 0, g_tex_h = 0;
static std::vector<uint32_t> g_pixels;
static sk_sp<SkTypeface> g_face_main, g_face_title;
static bool g_sdl_inited = false;

static std::atomic<bool> g_dirty{true};
static std::atomic<bool> g_quit{false};
static std::mutex g_task_mtx;
static std::vector<std::function<void()>> g_tasks;

static std::mutex g_installs_mtx;
static std::map<std::string, InstallState> g_installs;

static std::mutex g_files_mtx;
static std::vector<FileEntry> g_files;
static std::atomic<bool> g_files_scanning{false};
static std::atomic<int> g_files_version{1};
static int g_seen_files_version = 1;
static std::chrono::steady_clock::time_point g_files_scanned_at{};

static std::map<std::string, sk_sp<SkImage>> g_icon_cache;
static std::map<std::string, std::string> g_icon_path_cache;
static std::vector<Hit> g_hits;
static int g_grid_cols = 7;
static int g_grid_total_rows = 1;
static std::string g_bg_path;
static sk_sp<SkImage> g_bg_image;

static void mark_dirty() { g_dirty.store(true); }

static void post_task(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(g_task_mtx);
    g_tasks.push_back(std::move(fn));
    g_dirty.store(true);
}

static void set_status(const std::string &text, bool is_error = false) {
    g_ui.status = text;
    g_ui.status_error = is_error;
    g_ui.status_time = std::chrono::steady_clock::now();
    mark_dirty();
}

static std::string lower_str(std::string s) {
    for (auto &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static std::string trim_str(std::string s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

static std::string shell_quote(const std::string &s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out += "'";
    return out;
}

static std::string url_encode(const std::string &s) {
    std::string out;
    char buf[8];
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out.push_back(static_cast<char>(c));
        else {
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

static void run_background(const std::string &cmd) {
    // Doble fork: el nieto queda adoptado por init/systemd y no deja zombis.
    pid_t pid = fork();
    if (pid == 0) {
        pid_t p2 = fork();
        if (p2 == 0) {
            setsid();
            freopen("/dev/null", "r", stdin);
            freopen("/dev/null", "w", stdout);
            freopen("/dev/null", "w", stderr);
            execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char *>(nullptr));
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0) {
        int st = 0;
        waitpid(pid, &st, 0);
    }
}

static std::string run_capture(const std::string &cmd) {
    std::string out;
    FILE *f = popen(cmd.c_str(), "r");
    if (!f) return out;
    char buf[4096];
    while (fgets(buf, sizeof(buf), f)) out += buf;
    pclose(f);
    return out;
}

static void signal_handler(int) { g_quit.store(true); }

// ── Skia helpers ─────────────────────────────────────────────────────────────

static SkFont make_font(float size, bool title) {
    SkFont f(title ? g_face_title : g_face_main, size);
    f.setEdging(SkFont::Edging::kAntiAlias);
    return f;
}

static float measure_text(const std::string &text, float size, bool title) {
    if (text.empty()) return 0.0f;
    SkFont f = make_font(size, title);
    return f.measureText(text.c_str(), text.size(), SkTextEncoding::kUTF8);
}

static std::string elide_text(const std::string &text, float size, bool title, float max_w) {
    if (max_w <= 0.0f || measure_text(text, size, title) <= max_w) return text;
    const std::string ell = "…";
    std::string s = text;
    while (!s.empty()) {
        size_t i = s.size();
        do { --i; } while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80);
        s.erase(i);
        if (measure_text(s + ell, size, title) <= max_w) return s + ell;
    }
    return ell;
}

static float draw_text(SkCanvas *c, const std::string &text, float x, float y, float size, SkColor color,
                       int align = 0, float max_w = 0.0f, bool title = false) {
    if (text.empty()) return 0.0f;
    std::string shown = max_w > 0.0f ? elide_text(text, size, title, max_w) : text;
    SkFont f = make_font(size, title);
    SkPaint p;
    p.setAntiAlias(true);
    p.setColor(color);
    float w = f.measureText(shown.c_str(), shown.size(), SkTextEncoding::kUTF8);
    float px = x;
    if (align == 1) px = x - w / 2.0f;
    else if (align == 2) px = x - w;
    auto blob = SkTextBlob::MakeFromString(shown.c_str(), f);
    if (blob) c->drawTextBlob(blob, px, y, p);
    return w;
}

static void fill_round(SkCanvas *c, float x, float y, float w, float h, float r, SkColor color) {
    SkPaint p;
    p.setAntiAlias(true);
    p.setColor(color);
    c->drawRoundRect(SkRect::MakeXYWH(x, y, w, h), r, r, p);
}

static void stroke_round(SkCanvas *c, float x, float y, float w, float h, float r, SkColor color, float sw = 1.0f) {
    SkPaint p;
    p.setAntiAlias(true);
    p.setStyle(SkPaint::kStroke_Style);
    p.setStrokeWidth(sw);
    p.setColor(color);
    c->drawRoundRect(SkRect::MakeXYWH(x + sw / 2.0f, y + sw / 2.0f, w - sw, h - sw), r, r, p);
}

static void remove_last_utf8(std::string &s) {
    if (s.empty()) return;
    size_t i = s.size();
    do { --i; } while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80);
    s.erase(i);
}

static sk_sp<SkImage> load_svg_image(const std::string &path, int size) {
    GError *error = nullptr;
    RsvgHandle *handle = rsvg_handle_new_from_file(path.c_str(), &error);
    if (!handle) {
        if (error) g_error_free(error);
        return nullptr;
    }
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
    if (!surface || cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        if (surface) cairo_surface_destroy(surface);
        g_object_unref(handle);
        return nullptr;
    }
    cairo_t *cr = cairo_create(surface);
    RsvgRectangle viewport{0, 0, static_cast<double>(size), static_cast<double>(size)};
    gboolean ok = rsvg_handle_render_document(handle, cr, &viewport, &error);
    cairo_surface_flush(surface);
    sk_sp<SkImage> result;
    if (ok && cairo_surface_status(surface) == CAIRO_STATUS_SUCCESS) {
        int stride = cairo_image_surface_get_stride(surface);
        unsigned char *data = cairo_image_surface_get_data(surface);
        SkImageInfo info = SkImageInfo::Make(size, size, kBGRA_8888_SkColorType, kPremul_SkAlphaType);
        SkBitmap bitmap;
        if (bitmap.tryAllocPixels(info)) {
            unsigned char *dst = static_cast<unsigned char *>(bitmap.getPixels());
            for (int y = 0; y < size; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * bitmap.rowBytes(),
                            data + static_cast<size_t>(y) * stride, static_cast<size_t>(size) * 4);
            }
            result = SkImages::RasterFromBitmap(bitmap);
        }
    }
    if (error) g_error_free(error);
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    g_object_unref(handle);
    return result;
}

static sk_sp<SkImage> load_icon_image(const std::string &path) {
    if (path.empty()) return nullptr;
    auto it = g_icon_cache.find(path);
    if (it != g_icon_cache.end()) return it->second;
    sk_sp<SkImage> img;
    std::string lower = lower_str(path);
    if (lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".svg") == 0) {
        img = load_svg_image(path, 192);
    } else {
        sk_sp<SkData> data = SkData::MakeFromFileName(path.c_str());
        if (data) img = SkImages::DeferredFromEncodedData(data);
    }
    g_icon_cache[path] = img;
    return img;
}

static void draw_icon_image(SkCanvas *c, const std::string &path, float x, float y, float size, float radius) {
    auto img = load_icon_image(path);
    if (!img) return;
    c->save();
    c->clipRRect(SkRRect::MakeRectXY(SkRect::MakeXYWH(x, y, size, size), radius, radius), true);
    SkPaint p;
    p.setAntiAlias(true);
    c->drawImageRect(img.get(), SkRect::MakeXYWH(x, y, size, size),
                     SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kLinear), &p);
    c->restore();
}

static void draw_pie_progress(SkCanvas *c, float cx, float cy, float r, int pct) {
    SkPaint bg;
    bg.setAntiAlias(true);
    bg.setColor(SkColorSetRGB(0x2a, 0x33, 0x45));
    c->drawCircle(cx, cy, r, bg);
    int p = std::max(0, std::min(100, pct));
    if (p > 0) {
        SkPathBuilder pb;
        pb.moveTo(cx, cy);
        pb.arcTo(SkRect::MakeXYWH(cx - r + 2.0f, cy - r + 2.0f, (r - 2.0f) * 2.0f, (r - 2.0f) * 2.0f),
                 -90.0f, 360.0f * static_cast<float>(p) / 100.0f, false);
        pb.close();
        SkPath pie = pb.detach();
        SkPaint fg;
        fg.setAntiAlias(true);
        fg.setColor(COL_VERDE);
        c->drawPath(pie, fg);
    }
    SkPaint ring;
    ring.setAntiAlias(true);
    ring.setStyle(SkPaint::kStroke_Style);
    ring.setStrokeWidth(1.5f);
    ring.setColor(SkColorSetRGB(0x3a, 0x44, 0x58));
    c->drawCircle(cx, cy, r, ring);
    std::string label = std::to_string(p) + "%";
    float fs = p >= 100 ? 10.0f : (p >= 10 ? 11.0f : 12.0f);
    draw_text(c, label, cx, cy + 4.0f, fs, COL_BLANCO, 1, 0.0f, true);
}

static void draw_crossed_download(SkCanvas *c, float x, float y, float s) {
    // Icono de descarga tachado para apps no instaladas (apps no web).
    SkPaint p;
    p.setAntiAlias(true);
    p.setColor(COL_TEXTO3);
    p.setStrokeWidth(1.5f);
    p.setStyle(SkPaint::kStroke_Style);
    // Flecha hacia abajo.
    c->drawLine(x + s * 0.45f, y + s * 0.12f, x + s * 0.45f, y + s * 0.58f, p);
    c->drawLine(x + s * 0.28f, y + s * 0.42f, x + s * 0.45f, y + s * 0.60f, p);
    c->drawLine(x + s * 0.62f, y + s * 0.42f, x + s * 0.45f, y + s * 0.60f, p);
    // Bandeja.
    c->drawLine(x + s * 0.18f, y + s * 0.72f, x + s * 0.18f, y + s * 0.86f, p);
    c->drawLine(x + s * 0.18f, y + s * 0.86f, x + s * 0.76f, y + s * 0.86f, p);
    c->drawLine(x + s * 0.76f, y + s * 0.86f, x + s * 0.76f, y + s * 0.72f, p);
    // Tachado.
    SkPaint slash;
    slash.setAntiAlias(true);
    slash.setColor(SkColorSetRGB(0xa1, 0x5a, 0x60));
    slash.setStrokeWidth(1.8f);
    slash.setStyle(SkPaint::kStroke_Style);
    c->drawLine(x + s * 0.12f, y + s * 0.90f, x + s * 0.84f, y + s * 0.08f, slash);
}

static SkColor color_for_key(const std::string &key) {
    static const SkColor palette[] = {
        SkColorSetRGB(0x3c, 0xad, 0xff), SkColorSetRGB(0x8b, 0x5c, 0xf6), SkColorSetRGB(0xf9, 0x73, 0x16),
        SkColorSetRGB(0x10, 0xb9, 0x81), SkColorSetRGB(0xec, 0x48, 0x99), SkColorSetRGB(0xf5, 0x9e, 0x0b),
    };
    size_t h = std::hash<std::string>{}(key);
    return palette[h % (sizeof(palette) / sizeof(palette[0]))];
}

// ── Catálogo, apps, iconos y dock ────────────────────────────────────────────

static std::string catalog_icon_path(const std::string &icon) {
    if (icon.empty()) return "";
    if (icon[0] == '/') return fs::exists(icon) ? icon : "";
    std::error_code ec;
    fs::path p = g_catalog_icons_dir / icon;
    if (fs::exists(p, ec)) return p.string();
    return "";
}

static void load_catalog() {
    g_catalog = Catalog{};
    const char *paths[] = {
        "/etc/aso-buscar/apps.json",
        "/run/current-system/sw/share/aso-buscar/apps.json",
        "/etc/nixos/assets/buscar-apps.json",
    };
    for (const char *path : paths) {
        std::ifstream in(path);
        if (!in) continue;
        try {
            json j = json::parse(in);
            g_catalog_icons_dir = fs::path(path).parent_path() / "icons";
            if (!fs::is_directory(g_catalog_icons_dir)) {
                g_catalog_icons_dir = fs::path(path).parent_path() / "buscar-icons";
            }
            if (j.contains("appimages") && j["appimages"].is_array()) {
                for (const auto &e : j["appimages"]) {
                    AppImageEnt a;
                    a.id = e.value("id", std::string("app"));
                    a.name = e.value("name", a.id);
                    a.desc = e.value("description", std::string());
                    a.url = e.value("url", std::string());
                    a.github = e.value("github", std::string());
                    a.asset = e.value("asset", std::string(".AppImage"));
                    a.icon = e.value("icon", std::string());
                    g_catalog.appimages.push_back(a);
                }
            }
            if (j.contains("web") && j["web"].is_array()) {
                for (const auto &e : j["web"]) {
                    WebEnt w;
                    w.id = e.value("id", std::string("web"));
                    w.name = e.value("name", w.id);
                    w.desc = e.value("description", std::string());
                    w.url = e.value("url", std::string());
                    w.user_agent = e.value("user_agent", std::string());
                    w.icon = e.value("icon", std::string());
                    if (!w.url.empty()) g_catalog.web.push_back(w);
                }
            }
            if (j.contains("flatpaks") && j["flatpaks"].is_array()) {
                for (const auto &e : j["flatpaks"]) {
                    FlatpakEnt f;
                    f.id = e.value("id", std::string());
                    f.name = e.value("name", f.id);
                    f.desc = e.value("description", std::string());
                    f.icon = e.value("icon", std::string());
                    if (!f.id.empty()) g_catalog.flatpaks.push_back(f);
                }
            }
            if (j.contains("artcraft") && j["artcraft"].is_array()) {
                for (const auto &e : j["artcraft"]) {
                    ArtcraftEnt a;
                    a.id = e.value("id", std::string());
                    a.name = e.value("name", a.id);
                    a.desc = e.value("description", std::string());
                    a.icon = e.value("icon", std::string());
                    if (!a.id.empty()) g_catalog.artcraft.push_back(a);
                }
            }
            break;
        } catch (...) {
        }
    }
}

static std::string resolve_icon(const std::string &name) {
    if (name.empty()) return "";
    auto cached = g_icon_path_cache.find(name);
    if (cached != g_icon_path_cache.end()) return cached->second;
    std::string found;
    std::error_code ec;
    if (name.front() == '/') {
        if (fs::exists(name, ec)) found = name;
    } else {
        std::vector<fs::path> roots = {
            g_home / ".local/share/icons/hicolor",
            g_home / ".local/share/icons/Cutefish",
            "/run/current-system/sw/share/icons/hicolor",
            "/run/current-system/sw/share/icons/Cutefish",
            "/run/current-system/sw/share/icons/Adwaita",
            "/run/current-system/sw/share/icons/breeze",
            "/run/current-system/sw/share/icons",
        };
        const char *sizes[] = {"256x256", "512x512", "128x128", "96x96", "64x64", "48x48", "32x32"};
        const char *cats[] = {"apps", "devices", "places", "mimetypes", "actions", "status"};
        for (const auto &root : roots) {
            for (const char *sz : sizes) {
                for (const char *cat : cats) {
                    fs::path p = root / sz / cat / (name + ".png");
                    if (fs::exists(p, ec)) { found = p.string(); goto done; }
                }
            }
            // Temas tipo Cutefish: <tema>/apps/scalable/<icono>.svg
            for (const char *cat : cats) {
                fs::path p = root / cat / "scalable" / (name + ".svg");
                if (fs::exists(p, ec)) { found = p.string(); goto done; }
                fs::path p2 = root / cat / (name + ".svg");
                if (fs::exists(p2, ec)) { found = p2.string(); goto done; }
                fs::path p3 = root / "scalable" / cat / (name + ".svg");
                if (fs::exists(p3, ec)) { found = p3.string(); goto done; }
                fs::path p4 = root / cat / "64" / (name + ".svg");
                if (fs::exists(p4, ec)) { found = p4.string(); goto done; }
            }
            fs::path p = root / (name + ".png");
            if (fs::exists(p, ec)) { found = p.string(); goto done; }
        }
        for (const char *pix : {"/run/current-system/sw/share/pixmaps", "/run/current-system/sw/share/icons"}) {
            fs::path p = fs::path(pix) / (name + ".png");
            if (fs::exists(p, ec)) { found = p.string(); break; }
        }
    }
done:
    g_icon_path_cache[name] = found;
    return found;
}

static std::string catalog_icon_or_resolve(const std::string &icon) {
    std::string p = catalog_icon_path(icon);
    if (!p.empty()) return p;
    std::string stem = icon;
    if (stem.size() > 4 && stem.substr(stem.size() - 4) == ".png") stem.resize(stem.size() - 4);
    return resolve_icon(stem);
}

static std::string unescape_desktop_exec(const std::string &exec) {
    std::string out;
    for (size_t i = 0; i < exec.size(); ++i) {
        if (exec[i] == '\\' && i + 1 < exec.size()) {
            char n = exec[i + 1];
            if (n == 's') out.push_back(' ');
            else if (n == 'n') out.push_back('\n');
            else if (n == 't') out.push_back('\t');
            else if (n == '\\') out.push_back('\\');
            else { out.push_back('\\'); out.push_back(n); }
            ++i;
        } else {
            out.push_back(exec[i]);
        }
    }
    return out;
}

static InstalledApp parse_desktop_file(const fs::path &path) {
    std::ifstream in(path);
    if (!in) return {};
    InstalledApp app;
    app.desktop_path = path.string();
    app.source = "desktop";
    app.id = path.stem().string();
    std::string section;
    std::string name, name_es, exec, icon, type, hidden = "false", nodisplay = "false", onlyshowin, notshowin;
    std::string actions_list;
    struct RawAction { std::string key, name, name_es, exec; };
    std::vector<RawAction> raw_actions;
    std::string cur_action_key;
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '[') {
            if (line == "[Desktop Entry]") {
                section = "main";
                cur_action_key.clear();
            } else if (line.rfind("[Desktop Action ", 0) == 0 && line.back() == ']') {
                section = "action";
                cur_action_key = line.substr(16, line.size() - 17);
                raw_actions.push_back({cur_action_key, "", "", ""});
            } else {
                section = "other";
            }
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (section == "main") {
            if (k == "Type") type = v;
            else if (k == "Name") name = v;
            else if (k == "Name[es]") name_es = v;
            else if (k == "Exec") exec = v;
            else if (k == "Icon") icon = v;
            else if (k == "Hidden") hidden = lower_str(v);
            else if (k == "NoDisplay") nodisplay = lower_str(v);
            else if (k == "OnlyShowIn") onlyshowin = v;
            else if (k == "NotShowIn") notshowin = v;
            else if (k == "Actions") actions_list = v;
        } else if (section == "action" && !raw_actions.empty()) {
            auto &a = raw_actions.back();
            if (k == "Name") a.name = v;
            else if (k == "Name[es]") a.name_es = v;
            else if (k == "Exec") a.exec = v;
        }
    }
    if (type != "Application" || exec.empty()) return {};
    if (hidden == "true" || nodisplay == "true") return {};
    app.name = name_es.empty() ? name : name_es;
    if (app.name.empty()) return {};
    app.exec = exec;
    app.icon = icon;
    // Acciones referenciadas por Actions=...
    std::set<std::string> wanted;
    {
        std::stringstream ss(actions_list);
        std::string item;
        while (std::getline(ss, item, ';')) {
            item = trim_str(item);
            if (!item.empty()) wanted.insert(item);
        }
    }
    for (const auto &a : raw_actions) {
        if (!wanted.empty() && !wanted.count(a.key)) continue;
        std::string an = a.name_es.empty() ? a.name : a.name_es;
        if (an.empty() || a.exec.empty()) continue;
        app.actions.push_back({a.key, an, a.exec});
    }
    return app;
}

static void scan_desktop_dir(const fs::path &dir, std::vector<InstalledApp> &out, bool flatpak_exports = false) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return;
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() != ".desktop") continue;
        std::string stem = entry.path().stem().string();
        if (stem.rfind("aso-web-", 0) == 0) continue;
        if (stem == "buscar-e-instalar") continue;
        InstalledApp app = parse_desktop_file(entry.path());
        if (app.name.empty()) continue;
        if (flatpak_exports) {
            app.source = "flatpak";
            if (app.exec.rfind("/usr/bin/flatpak", 0) == 0) {
                app.exec = "flatpak" + app.exec.substr(std::string("/usr/bin/flatpak").size());
            }
        } else if (stem.rfind("aso-appimage-", 0) == 0) {
            app.source = "appimage";
        }
        out.push_back(std::move(app));
    }
}

static void scan_flatpak_user() {
    g_installed_flatpaks.clear();
    std::string out = run_capture("flatpak --user list --app --columns=application,name 2>/dev/null");
    std::stringstream ss(out);
    std::string line;
    while (std::getline(ss, line)) {
        line = trim_str(line);
        if (line.empty()) continue;
        auto tab = line.find('\t');
        std::string id = tab == std::string::npos ? line : line.substr(0, tab);
        std::string name = tab == std::string::npos ? id : line.substr(tab + 1);
        if (!id.empty()) g_installed_flatpaks.insert(id);
        bool present = false;
        for (const auto &a : g_apps) {
            if (a.id == id || lower_str(a.name) == lower_str(name)) { present = true; break; }
        }
        if (!present && !name.empty()) {
            InstalledApp a;
            a.id = id;
            a.name = name;
            a.exec = "flatpak run " + id;
            a.source = "flatpak";
            for (const auto &f : g_catalog.flatpaks) {
                if (f.id == id) {
                    a.icon = catalog_icon_or_resolve(f.icon);
                    break;
                }
            }
            g_apps.push_back(std::move(a));
        }
    }
}

static void scan_apps() {
    std::vector<InstalledApp> apps;
    scan_desktop_dir("/run/current-system/sw/share/applications", apps);
    scan_desktop_dir(g_home / ".local/share/applications", apps);
    scan_desktop_dir(g_home / ".local/share/flatpak/exports/share/applications", apps, true);
    g_apps = std::move(apps);
    scan_flatpak_user();
    // AppImages en ~/Aplicaciones sin entrada .desktop propia.
    std::error_code ec;
    fs::path appdir = g_home / "Aplicaciones";
    if (fs::is_directory(appdir, ec)) {
        for (const auto &entry : fs::directory_iterator(appdir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() != ".AppImage") continue;
            std::string stem = entry.path().stem().string();
            bool present = false;
            for (const auto &a : g_apps) {
                if (a.id == "aso-appimage-" + stem || lower_str(a.name) == lower_str(stem)) { present = true; break; }
            }
            if (present) continue;
            InstalledApp a;
            a.id = "aso-appimage-" + stem;
            a.name = stem;
            a.exec = "appimage-run " + shell_quote(entry.path().string());
            a.source = "appimage";
            for (const auto &ci : g_catalog.appimages) {
                if (ci.id == stem) {
                    a.name = ci.name;
                    a.icon = catalog_icon_or_resolve(ci.icon);
                    break;
                }
            }
            g_apps.push_back(std::move(a));
        }
    }
    // Deduplicar por nombre (quedan antes las apps del sistema/usuario).
    std::set<std::string> seen;
    std::vector<InstalledApp> uniq;
    for (auto &a : g_apps) {
        std::string key = lower_str(a.name);
        if (seen.insert(key).second) uniq.push_back(std::move(a));
    }
    std::sort(uniq.begin(), uniq.end(), [](const InstalledApp &a, const InstalledApp &b) {
        return lower_str(a.name) < lower_str(b.name);
    });
    g_apps = std::move(uniq);
    g_icon_path_cache.clear();
}

// ── Preferencias del dock y recientes ────────────────────────────────────────

static std::set<std::string> load_pinned() {
    std::set<std::string> out = {
        "cutefish-filemanager", "google-chrome", "notion-electron", "affinity-studio", "cutefish-settings",
    };
    std::ifstream in(g_home / ".config/cutefish/shell.conf");
    if (!in) return out;
    std::string section, line;
    bool found_list = false;
    std::set<std::string> listed;
    while (std::getline(in, line)) {
        line = trim_str(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_str(line.substr(0, eq));
        std::string v = trim_str(line.substr(eq + 1));
        if ((section == "Dock" && k == "Pinned") || k == "Dock/Pinned") {
            found_list = true;
            std::stringstream ss(v);
            std::string item;
            while (std::getline(ss, item, ',')) {
                item = trim_str(item);
                if (!item.empty()) listed.insert(item);
            }
        }
    }
    return found_list ? listed : out;
}

static bool dock_pin_dbus(const std::string &desktop_id, bool add) {
    if (desktop_id.empty()) return false;
    std::string method = add ? "pinApplication" : "unpinApplication";
    std::string cmd = "gdbus call --session --dest org.cutefish.Dock --object-path /Dock --method org.cutefish.Dock." +
                      method + " " + shell_quote(desktop_id) + " >/dev/null 2>&1";
    int rc = std::system(cmd.c_str());
    return rc == 0;
}

static void load_history() {
    g_recent.clear();
    std::ifstream in(g_home / ".config/aso-buscar/history.json");
    if (!in) return;
    try {
        json j = json::parse(in);
        if (j.contains("recent") && j["recent"].is_array()) {
            for (const auto &r : j["recent"]) {
                if (r.is_string()) g_recent.push_back(r.get<std::string>());
                if (g_recent.size() >= 8) break;
            }
        }
    } catch (...) {
    }
}

static void save_history() {
    std::error_code ec;
    fs::create_directories(g_home / ".config/aso-buscar", ec);
    std::ofstream out(g_home / ".config/aso-buscar/history.json");
    if (!out) return;
    json j;
    j["recent"] = g_recent;
    out << j.dump(2) << "\n";
}

static void record_recent(const std::string &key) {
    if (key.empty()) return;
    g_recent.erase(std::remove(g_recent.begin(), g_recent.end(), key), g_recent.end());
    g_recent.insert(g_recent.begin(), key);
    if (g_recent.size() > 8) g_recent.resize(8);
    save_history();
}

// ── Apps web: lanzamiento y .desktop para dock/launchpad ─────────────────────

static void launch_web(const WebEnt &w, const std::string &query) {
    std::string url = w.url;
    if (w.id == "duck-ai" && !query.empty()) {
        url = "https://duck.ai/chat?ia=chat&home=1&prompt=1&q=" + url_encode(query);
    }
    std::string prof = (g_home / ".config/aso-webapps" / w.id).string();
    std::error_code ec;
    fs::create_directories(prof, ec);
    std::string cmd = "google-chrome-aso --app=" + shell_quote(url) + " --user-data-dir=" + shell_quote(prof);
    if (!w.user_agent.empty()) cmd += " --user-agent=" + shell_quote(w.user_agent);
    run_background(cmd);
}

static bool launch_web_by_id(const std::string &id) {
    for (const auto &w : g_catalog.web) {
        if (w.id == id) {
            launch_web(w, "");
            return true;
        }
    }
    return false;
}

static std::string ensure_web_desktop(const WebEnt &w) {
    std::string desktop_id = "aso-web-" + w.id;
    std::error_code ec;
    fs::create_directories(g_home / ".local/share/applications", ec);
    std::string icon = catalog_icon_or_resolve(w.icon);
    if (icon.empty()) icon = "google-chrome";
    std::ofstream out(g_home / ".local/share/applications" / (desktop_id + ".desktop"));
    if (!out) return "";
    out << "[Desktop Entry]\n"
        << "Type=Application\n"
        << "Name=" << w.name << "\n"
        << "Comment=" << w.desc << "\n"
        << "Exec=buscar-e-instalar --open-web " << w.id << "\n"
        << "Icon=" << icon << "\n"
        << "Terminal=false\n"
        << "Categories=Network;WebBrowser;\n"
        << "StartupNotify=true\n"
        << "X-ASO-WebApp=true\n";
    out.close();
    return desktop_id;
}

static void ensure_all_web_apps() {
    for (const auto &w : g_catalog.web) ensure_web_desktop(w);
}

// ── Índice eficiente de archivos ─────────────────────────────────────────────

static bool skip_file_search_dir(const std::string &name, const fs::path &path) {
    if (!name.empty() && name[0] == '.') return true;
    if (name == "node_modules" || name == "Aplicaciones" || name == "flatpak" || name == "Trash" ||
        name == "GPUCache" || name == "Cache" || name == "Code Cache" || name == "Crashpad" ||
        name == "GPUPersistentCache" || name == "CacheStorage" || name == "Service Worker") {
        return true;
    }
    std::string ps = path.string();
    if (ps.find("/.local/share/flatpak") != std::string::npos ||
        ps.find("/.local/share/Trash") != std::string::npos ||
        ps.find("/.var/app") != std::string::npos) {
        return true;
    }
    return false;
}

static void start_file_index_scan(bool force) {
    if (g_files_scanning.load()) return;
    auto now = std::chrono::steady_clock::now();
    if (!force && g_files_scanned_at.time_since_epoch().count() != 0 &&
        std::chrono::duration_cast<std::chrono::seconds>(now - g_files_scanned_at).count() < 4) {
        return;
    }
    g_files_scanning.store(true);
    std::thread([]() {
        std::vector<FileEntry> found;
        found.reserve(4096);
        std::error_code ec;
        try {
            fs::recursive_directory_iterator it(g_home, fs::directory_options::skip_permission_denied, ec), end;
            for (; it != end && !ec && found.size() < 80000; it.increment(ec)) {
                const fs::path &p = it->path();
                std::string name = p.filename().string();
                if (it->is_directory(ec)) {
                    if (skip_file_search_dir(name, p)) it.disable_recursion_pending();
                    continue;
                }
                if (it->is_symlink(ec) || !it->is_regular_file(ec)) continue;
                FileEntry fe;
                fe.path = p.string();
                fe.name_lower = lower_str(name);
                fe.path_lower = lower_str(fe.path);
                found.push_back(std::move(fe));
            }
        } catch (...) {
        }
        {
            std::lock_guard<std::mutex> lk(g_files_mtx);
            g_files = std::move(found);
        }
        g_files_scanned_at = std::chrono::steady_clock::now();
        g_files_version.fetch_add(1);
        g_files_scanning.store(false);
        mark_dirty();
    }).detach();
}

static std::vector<FileEntry> search_files(const std::string &query) {
    std::vector<FileEntry> out;
    std::string q = lower_str(trim_str(query));
    if (q.size() < 2) return out;
    std::lock_guard<std::mutex> lk(g_files_mtx);
    struct Scored { int score; size_t pos; const FileEntry *e; };
    std::vector<Scored> hits;
    hits.reserve(64);
    for (const auto &e : g_files) {
        size_t idx = e.name_lower.find(q);
        if (idx == std::string::npos) {
            if (q.find('/') == std::string::npos) continue;
            idx = e.path_lower.find(q);
            if (idx == std::string::npos) continue;
        }
        int score = idx == 0 ? 0 : (e.name_lower.rfind(q, 0) == 0 ? 1 : 2);
        if (e.path_lower.find("/escritorio/") != std::string::npos ||
            e.path_lower.find("/documentos/") != std::string::npos ||
            e.path_lower.find("/descargas/") != std::string::npos) {
            score += 3;
        }
        hits.push_back({score, e.path.size(), &e});
    }
    std::sort(hits.begin(), hits.end(), [](const Scored &a, const Scored &b) {
        if (a.score != b.score) return a.score < b.score;
        return a.pos < b.pos;
    });
    for (size_t i = 0; i < hits.size() && i < 30; ++i) out.push_back(*hits[i].e);
    return out;
}

// ── Construcción de resultados ───────────────────────────────────────────────

static bool app_matches(const std::string &q, const std::string &a, const std::string &b = "") {
    if (q.empty()) return true;
    return lower_str(a).find(q) != std::string::npos || lower_str(b).find(q) != std::string::npos;
}

static bool artcraft_installed(const ArtcraftEnt &a) {
    std::string n = lower_str(a.name);
    std::string id = lower_str(a.id);
    for (const auto &app : g_apps) {
        std::string an = lower_str(app.name);
        std::string aid = lower_str(app.id);
        if (an == n || aid == id || aid.find(id) != std::string::npos || an.find(n) != std::string::npos) return true;
    }
    return false;
}

static std::vector<Result> build_results() {
    std::vector<Result> all;
    std::string q = lower_str(trim_str(g_ui.query));

    // Opción de IA (Duck.ai).
    {
        Result ai;
        ai.type = RES_AI;
        ai.key = "ai:duck";
        ai.catalog_id = "duck-ai";
        ai.title = q.empty() ? "Duck.ai" : ("Preguntar a Duck.ai: " + trim_str(g_ui.query));
        ai.subtitle = q.empty() ? "Asistente de IA de DuckDuckGo" : "Abrir Duck.ai con esta pregunta";
        ai.badge = "IA";
        for (const auto &w : g_catalog.web) {
            if (w.id == "duck-ai") {
                ai.icon_path = catalog_icon_or_resolve(w.icon);
                ai.desktop_id = "aso-web-duck-ai";
                ai.pinned = g_pinned.count(ai.desktop_id) > 0;
                break;
            }
        }
        ai.installed = true;
        all.push_back(std::move(ai));
    }

    // Apps instaladas.
    for (const auto &a : g_apps) {
        if (!app_matches(q, a.name, a.exec)) continue;
        Result r;
        r.type = RES_APP;
        r.key = "app:" + a.id;
        r.title = a.name;
        r.subtitle = a.source == "flatpak" ? "Flatpak (usuario)"
                     : a.source == "appimage" ? "AppImage"
                                              : "Aplicación";
        r.badge = "Abrir";
        r.data = a.exec;
        r.icon_path = resolve_icon(a.icon);
        if (r.icon_path.empty()) {
            // Algunas apps de catálogo tienen icono propio (p. ej. flatpaks).
            for (const auto &f : g_catalog.flatpaks) {
                if (f.id == a.id || lower_str(f.name) == lower_str(a.name)) {
                    r.icon_path = catalog_icon_or_resolve(f.icon);
                    break;
                }
            }
        }
        r.desktop_id = a.id;
        r.desktop_path = a.desktop_path;
        r.actions = a.actions;
        r.installed = true;
        r.pinned = g_pinned.count(a.id) > 0;
        all.push_back(std::move(r));
        if (all.size() > 140) break;
    }

    // Archivos (búsqueda en el índice en memoria).
    if (q.size() >= 2) {
        if (g_files_scanned_at.time_since_epoch().count() == 0) start_file_index_scan(false);
        for (const auto &f : search_files(g_ui.query)) {
            Result r;
            r.type = RES_FILE;
            r.key = "file:" + f.path;
            r.title = fs::path(f.path).filename().string();
            std::string parent = fs::path(f.path).parent_path().string();
            std::string hs = g_home.string();
            if (parent.rfind(hs, 0) == 0) parent = "~" + parent.substr(hs.size());
            r.subtitle = parent;
            r.badge = "Archivo";
            r.data = f.path;
            all.push_back(std::move(r));
        }
    }

    // Apps web del catálogo (con su User-Agent propio).
    for (const auto &w : g_catalog.web) {
        if (!app_matches(q, w.name, w.desc + " " + w.url)) continue;
        Result r;
        r.type = RES_WEB;
        r.key = "web:" + w.id;
        r.title = w.name;
        r.subtitle = (w.desc.empty() ? w.url : w.desc) + " · Web";
        r.badge = "Abrir";
        r.data = w.id;
        r.aux = w.url;
        r.catalog_id = w.id;
        r.icon_path = catalog_icon_or_resolve(w.icon);
        r.desktop_id = "aso-web-" + w.id;
        r.pinned = g_pinned.count(r.desktop_id) > 0;
        r.installed = false; // web: no lleva icono de descarga tachado
        all.push_back(std::move(r));
    }

    // Catálogo de AppImages (solo las que faltan por instalar).
    for (const auto &a : g_catalog.appimages) {
        if (!app_matches(q, a.name, a.desc)) continue;
        fs::path target = g_home / "Aplicaciones" / (a.id + ".AppImage");
        std::error_code ec;
        bool installed = fs::exists(target, ec);
        if (installed) continue;
        Result r;
        r.type = RES_APPIMAGE;
        r.key = "appimage:" + a.id;
        r.title = a.name;
        r.subtitle = a.desc.empty() ? "AppImage" : a.desc + " · AppImage";
        r.badge = "Instalar";
        r.data = a.id;
        r.catalog_id = a.id;
        r.icon_path = catalog_icon_or_resolve(a.icon);
        r.appimage_path = target.string();
        r.installed = false;
        all.push_back(std::move(r));
    }

    // Flatpaks de catálogo (ámbito usuario, solo las que faltan).
    for (const auto &f : g_catalog.flatpaks) {
        if (!app_matches(q, f.name, f.desc + " " + f.id)) continue;
        if (g_installed_flatpaks.count(f.id)) continue;
        Result r;
        r.type = RES_FLATPAK;
        r.key = "flatpak:" + f.id;
        r.title = f.name;
        r.subtitle = f.desc.empty() ? f.id : f.desc + " · Flatpak (usuario)";
        r.badge = "Instalar";
        r.data = f.id;
        r.catalog_id = f.id;
        r.icon_path = catalog_icon_or_resolve(f.icon);
        r.installed = false;
        all.push_back(std::move(r));
    }

    // Apps de ArtCraft: si no están instaladas, abren ArtCraft Launcher.
    for (const auto &a : g_catalog.artcraft) {
        if (!app_matches(q, a.name, a.desc)) continue;
        if (artcraft_installed(a)) continue;
        Result r;
        r.type = RES_ARTCRAFT;
        r.key = "artcraft:" + a.id;
        r.title = a.name;
        r.subtitle = a.desc.empty() ? "ArtCraft" : a.desc + " · ArtCraft";
        r.badge = "ArtCraft";
        r.data = a.id;
        r.catalog_id = a.id;
        r.icon_path = catalog_icon_or_resolve(a.icon);
        r.installed = false;
        all.push_back(std::move(r));
    }

    // Recientes arriba de un divisor, sin duplicarse en la lista inferior.
    std::vector<Result> recent_results;
    std::set<std::string> recent_keys;
    for (const auto &rk : g_recent) {
        for (const auto &r : all) {
            if (r.key == rk && !recent_keys.count(rk) && r.type != RES_DIVIDER) {
                recent_results.push_back(r);
                recent_keys.insert(rk);
                break;
            }
        }
    }
    std::vector<Result> final_list;
    if (!recent_results.empty()) {
        for (auto &r : recent_results) final_list.push_back(std::move(r));
        Result div;
        div.type = RES_DIVIDER;
        div.key = "divider";
        final_list.push_back(std::move(div));
        for (auto &r : all) {
            if (recent_keys.count(r.key)) continue;
            final_list.push_back(std::move(r));
        }
    } else {
        final_list = std::move(all);
    }
    return final_list;
}

static void refresh_results() {
    int old_selected = g_ui.selected;
    std::string old_key;
    if (old_selected >= 0 && old_selected < static_cast<int>(g_ui.results.size())) {
        old_key = g_ui.results[static_cast<size_t>(old_selected)].key;
    }
    g_ui.results = build_results();
    g_ui.selected = -1;
    if (!old_key.empty()) {
        for (size_t i = 0; i < g_ui.results.size(); ++i) {
            if (g_ui.results[i].key == old_key) {
                g_ui.selected = static_cast<int>(i);
                break;
            }
        }
    }
    if (g_ui.selected < 0) {
        g_ui.selected = 0;
        for (size_t i = 0; i < g_ui.results.size(); ++i) {
            if (g_ui.results[i].type != RES_DIVIDER) {
                g_ui.selected = static_cast<int>(i);
                break;
            }
        }
        if (g_ui.results.empty()) g_ui.selected = -1;
    }
    g_ui.scroll = 0;
    if (g_ui.ctx_open) {
        g_ui.ctx_open = false;
        g_ui.ctx_items.clear();
    }
    mark_dirty();
}

// ── Instalaciones con progreso ───────────────────────────────────────────────

static void set_install_progress(const std::string &key, int pct, const std::string &phase) {
    {
        std::lock_guard<std::mutex> lk(g_installs_mtx);
        auto &st = g_installs[key];
        st.active = true;
        st.progress = std::max(0, std::min(100, pct));
        st.phase = phase;
    }
    mark_dirty();
}

static bool install_state_for(const std::string &key, InstallState &out) {
    std::lock_guard<std::mutex> lk(g_installs_mtx);
    auto it = g_installs.find(key);
    if (it == g_installs.end()) return false;
    out = it->second;
    return out.active;
}

static void clear_install_state(const std::string &key) {
    std::lock_guard<std::mutex> lk(g_installs_mtx);
    g_installs.erase(key);
    mark_dirty();
}

struct DownloadTarget {
    std::string url;
    long long size = 0;
};

static DownloadTarget resolve_appimage(const AppImageEnt &a) {
    DownloadTarget t;
    if (!a.url.empty()) {
        t.url = a.url;
        return t;
    }
    if (a.github.empty()) return t;
    std::string cmd = "curl -fsSL --max-time 25 -H 'User-Agent: ASOLinux-Buscar' " +
                      shell_quote("https://api.github.com/repos/" + a.github + "/releases/latest") + " 2>/dev/null";
    std::string raw = run_capture(cmd);
    if (raw.empty()) return t;
    try {
        json j = json::parse(raw);
        if (!j.contains("assets") || !j["assets"].is_array()) return t;
        std::string want = lower_str(a.asset.empty() ? ".AppImage" : a.asset);
        int best_score = -1;
        for (const auto &asset : j["assets"]) {
            std::string name = asset.value("name", std::string());
            std::string url = asset.value("browser_download_url", std::string());
            std::string nl = lower_str(name);
            if (url.empty()) continue;
            if (nl.find(".sha256") != std::string::npos || nl.find(".sig") != std::string::npos ||
                nl.find(".zsig") != std::string::npos || nl.find(".asc") != std::string::npos ||
                nl.find(".blockmap") != std::string::npos || nl.find(".deb") != std::string::npos ||
                nl.find(".rpm") != std::string::npos || nl.find(".dmg") != std::string::npos) {
                continue;
            }
            if (nl.find(want) == std::string::npos) continue;
            // Descartar binarios para ARM/RISC-V: el Mac mini 2014 es x86_64.
            if (nl.find("arm64") != std::string::npos || nl.find("aarch64") != std::string::npos ||
                nl.find("armv7") != std::string::npos || nl.find("armhf") != std::string::npos ||
                nl.find("riscv") != std::string::npos) {
                continue;
            }
            int score = 0;
            if (nl.find("x86_64") != std::string::npos || nl.find("amd64") != std::string::npos ||
                nl.find("x64") != std::string::npos) {
                score = 2;
            }
            if (score > best_score) {
                best_score = score;
                t.url = url;
                t.size = asset.value("size", static_cast<long long>(0));
            }
        }
        return t;
    } catch (...) {
    }
    return t;
}

static bool curl_download(const std::string &url, const std::string &part_path, long long expected,
                          const std::string &key) {
    std::string cmd = "curl -fL --retry 2 --connect-timeout 15 --max-time 1800 -o " + shell_quote(part_path) + " " +
                      shell_quote(url);
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        freopen("/dev/null", "r", stdin);
        freopen("/dev/null", "w", stdout);
        freopen("/dev/null", "w", stderr);
        execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char *>(nullptr));
        _exit(127);
    }
    int status = 0;
    int simulated = 0;
    auto start = std::chrono::steady_clock::now();
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0) break;
        int pct = simulated;
        struct stat st{};
        if (expected > 0 && stat(part_path.c_str(), &st) == 0) {
            pct = static_cast<int>((static_cast<long long>(st.st_size) * 100) / expected);
        } else if (expected <= 0) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            pct = static_cast<int>(std::min<long long>(90, ms / 300));
        }
        pct = std::max(0, std::min(99, pct));
        if (pct >= simulated) simulated = pct;
        set_install_progress(key, std::max(pct, 1), "Descargando");
        usleep(200000);
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void write_appimage_desktop(const AppImageEnt &a, const fs::path &target) {
    std::error_code ec;
    fs::create_directories(g_home / ".local/share/applications", ec);
    std::string desktop_id = "aso-appimage-" + a.id;
    std::ofstream out(g_home / ".local/share/applications" / (desktop_id + ".desktop"));
    if (!out) return;
    std::string icon = catalog_icon_or_resolve(a.icon);
    if (icon.empty()) icon = "application-x-executable";
    out << "[Desktop Entry]\n"
        << "Type=Application\n"
        << "Name=" << a.name << "\n"
        << "Comment=" << a.desc << "\n"
        << "Exec=appimage-run " << shell_quote(target.string()) << " %U\n"
        << "Icon=" << icon << "\n"
        << "Terminal=false\n"
        << "Categories=Utility;\n"
        << "StartupNotify=true\n";
}

static void release_ui_resources();

static void launch_result_after_scan(const Result &r, bool open_after) {
    scan_apps();
    if (open_after) {
        if (r.type == RES_APPIMAGE) {
            std::string cmd = "appimage-run " + shell_quote(r.appimage_path);
            run_background(cmd);
            record_recent("app:aso-appimage-" + r.catalog_id);
        } else if (r.type == RES_FLATPAK) {
            run_background("flatpak run " + shell_quote(r.data));
            std::string key = "app:flatpak:" + r.data;
            for (const auto &a : g_apps) {
                if (a.id == r.data || lower_str(a.name) == lower_str(r.title)) {
                    key = "app:" + a.id;
                    break;
                }
            }
            record_recent(key);
        }
        if (g_daemon_mode) {
            // Cerrar el spotlight tras abrir la app recién instalada.
            // (launcher_hide se define más abajo; se llama desde el hilo principal)
        }
        g_ui.visible = false;
        release_ui_resources();
        if (!g_daemon_mode) g_quit.store(true);
    }
    refresh_results();
}

static void start_appimage_install(const Result &r, bool open_after) {
    AppImageEnt ent;
    bool found = false;
    for (const auto &a : g_catalog.appimages) {
        if (a.id == r.catalog_id) { ent = a; found = true; break; }
    }
    if (!found) return;
    InstallState st;
    if (install_state_for(r.key, st)) return;
    set_install_progress(r.key, 1, "Resolviendo");
    std::string key = r.key;
    std::string icon = r.icon_path;
    Result rr = r;
    std::thread([ent, key, icon, rr, open_after]() {
        DownloadTarget target = resolve_appimage(ent);
        if (target.url.empty()) {
            clear_install_state(key);
            post_task([ent]() {
                set_status("No se encontró descarga AppImage para " + ent.name, true);
                refresh_results();
            });
            return;
        }
        std::error_code ec;
        fs::create_directories(g_home / "Aplicaciones", ec);
        fs::path dest = g_home / "Aplicaciones" / (ent.id + ".AppImage");
        std::string part = dest.string() + ".part";
        set_install_progress(key, 2, "Descargando");
        if (!curl_download(target.url, part, target.size, key)) {
            std::error_code ec2;
            fs::remove(part, ec2);
            clear_install_state(key);
            post_task([ent]() {
                set_status("Error descargando " + ent.name, true);
                refresh_results();
            });
            return;
        }
        set_install_progress(key, 99, "Instalando");
        chmod(part.c_str(), 0755);
        fs::rename(part, dest, ec);
        if (ec) {
            fs::remove(part, ec);
            clear_install_state(key);
            post_task([ent]() {
                set_status("Error instalando " + ent.name, true);
                refresh_results();
            });
            return;
        }
        write_appimage_desktop(ent, dest);
        clear_install_state(key);
        post_task([rr, ent, dest, open_after]() mutable {
            rr.appimage_path = dest.string();
            rr.installed = true;
            g_ui.status = "Instalado " + ent.name;
            g_ui.status_error = false;
            g_ui.status_time = std::chrono::steady_clock::now();
            launch_result_after_scan(rr, open_after);
            if (!open_after) refresh_results();
        });
    }).detach();
}

static void start_flatpak_install(const Result &r, bool open_after) {
    InstallState st;
    if (install_state_for(r.key, st)) return;
    set_install_progress(r.key, 1, "Instalando");
    std::string key = r.key;
    std::string id = r.data;
    Result rr = r;
    std::thread([id, key, rr, open_after]() {
        std::string cmd =
            "flatpak --user remote-add --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo "
            ">/dev/null 2>&1; flatpak --user install -y flathub " + shell_quote(id) + " >/tmp/aso-flatpak.log 2>&1";
        pid_t pid = fork();
        if (pid < 0) {
            clear_install_state(key);
            post_task([]() { set_status("No se pudo iniciar Flatpak", true); refresh_results(); });
            return;
        }
        if (pid == 0) {
            freopen("/dev/null", "r", stdin);
            freopen("/dev/null", "w", stdout);
            freopen("/dev/null", "w", stderr);
            execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char *>(nullptr));
            _exit(127);
        }
        int status = 0;
        int sim = 3;
        for (;;) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) break;
            if (w < 0) break;
            sim = std::min(92, sim + 2);
            set_install_progress(key, sim, "Descargando");
            usleep(300000);
        }
        bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        clear_install_state(key);
        if (!ok) {
            post_task([rr]() {
                set_status("Error instalando " + rr.title + " (Flatpak)", true);
                refresh_results();
            });
            return;
        }
        post_task([rr, open_after]() mutable {
            g_ui.status = "Instalado " + rr.title;
            g_ui.status_error = false;
            g_ui.status_time = std::chrono::steady_clock::now();
            launch_result_after_scan(rr, open_after);
            if (!open_after) refresh_results();
        });
    }).detach();
}

// ── Acciones de apertura ─────────────────────────────────────────────────────

static std::string strip_field_codes(const std::string &exec) {
    std::string cleaned;
    for (size_t i = 0; i < exec.size(); ++i) {
        if (exec[i] == '%' && i + 1 < exec.size()) {
            char n = exec[i + 1];
            if (n == 'U' || n == 'u' || n == 'F' || n == 'f' || n == 'D' || n == 'n' || n == 'N' || n == 'i' ||
                n == 'c' || n == 'k' || n == 'd' || n == 'v' || n == 'm') {
                ++i;
                continue;
            }
            if (n == '%') { cleaned.push_back('%'); ++i; continue; }
        }
        cleaned.push_back(exec[i]);
    }
    return cleaned;
}

static void launch_exec(const std::string &exec, const std::string &record_key) {
    std::string cleaned = strip_field_codes(unescape_desktop_exec(exec));
    if (cleaned.empty()) return;
    run_background(cleaned);
    if (!record_key.empty()) record_recent(record_key);
}

static void ensure_and_pin_web(const Result &r, bool add) {
    if (r.catalog_id.empty()) return;
    const WebEnt *found = nullptr;
    for (const auto &w : g_catalog.web) {
        if (w.id == r.catalog_id) { found = &w; break; }
    }
    if (!found) return;
    std::string desktop_id = ensure_web_desktop(*found);
    if (desktop_id.empty()) {
        set_status("No se pudo crear el acceso de " + r.title, true);
        return;
    }
    if (!dock_pin_dbus(desktop_id, add)) {
        set_status("No se pudo actualizar el dock", true);
        return;
    }
    if (add) g_pinned.insert(desktop_id);
    else g_pinned.erase(desktop_id);
    set_status(add ? (r.title + " añadido al dock") : (r.title + " eliminado del dock"));
    refresh_results();
}

static void dock_toggle_app(const Result &r, bool add) {
    std::string desktop_id = r.desktop_id;
    if (desktop_id.empty()) {
        set_status("Esta app no se puede añadir al dock", true);
        return;
    }
    if (!dock_pin_dbus(desktop_id, add)) {
        set_status("No se pudo actualizar el dock", true);
        return;
    }
    if (add) g_pinned.insert(desktop_id);
    else g_pinned.erase(desktop_id);
    set_status(add ? (r.title + " añadido al dock") : (r.title + " eliminado del dock"));
    refresh_results();
}

static void launcher_hide();

static void execute_result(const Result &r) {
    if (r.type == RES_DIVIDER) return;
    InstallState st;
    if (install_state_for(r.key, st)) {
        set_status(r.title + " se está instalando…");
        return;
    }
    switch (r.type) {
        case RES_APP:
            launch_exec(r.data, r.key);
            launcher_hide();
            break;
        case RES_FILE:
            run_background("xdg-open " + shell_quote(r.data));
            launcher_hide();
            break;
        case RES_WEB: {
            for (const auto &w : g_catalog.web) {
                if (w.id == r.catalog_id) {
                    launch_web(w, g_ui.query);
                    record_recent(r.key);
                    break;
                }
            }
            launcher_hide();
            break;
        }
        case RES_AI: {
            WebEnt w;
            w.id = "duck-ai";
            w.name = "Duck.ai";
            w.url = "https://duck.ai/";
            for (const auto &cw : g_catalog.web) {
                if (cw.id == "duck-ai") { w = cw; break; }
            }
            launch_web(w, g_ui.query);
            record_recent("ai:duck");
            launcher_hide();
            break;
        }
        case RES_APPIMAGE:
            if (!r.installed) start_appimage_install(r, true);
            else {
                run_background("appimage-run " + shell_quote(r.appimage_path));
                launcher_hide();
            }
            break;
        case RES_FLATPAK:
            if (!r.installed) start_flatpak_install(r, true);
            else {
                run_background(r.data);
                launcher_hide();
            }
            break;
        case RES_ARTCRAFT:
            // Si la app concreta no está instalada, abrir ArtCraft Launcher.
            run_background("artcraft-launcher");
            launcher_hide();
            break;
        default:
            break;
    }
}

static std::vector<ContextItem> build_context_items(const Result &r) {
    std::vector<ContextItem> items;
    if (r.type == RES_DIVIDER) return items;
    InstallState st;
    if (install_state_for(r.key, st)) {
        items.push_back({st.phase + "… " + std::to_string(st.progress) + " %", "", false});
        return items;
    }
    if (r.type == RES_APP) {
        items.push_back({"Abrir", "open", false});
        for (size_t i = 0; i < r.actions.size(); ++i) {
            items.push_back({r.actions[i].name, "action:" + std::to_string(i), false});
        }
        if (!r.desktop_id.empty()) {
            items.push_back({"", "", true});
            if (r.pinned) items.push_back({"Eliminar del dock", "dock_unpin", false});
            else items.push_back({"Añadir al dock", "dock_pin", false});
        }
    } else if (r.type == RES_WEB || r.type == RES_AI) {
        items.push_back({"Abrir", "open", false});
        if (r.type == RES_WEB && !r.desktop_id.empty()) {
            items.push_back({"", "", true});
            if (r.pinned) items.push_back({"Eliminar del dock", "dock_unpin", false});
            else items.push_back({"Añadir al dock", "dock_pin", false});
        } else if (r.type == RES_AI && !r.desktop_id.empty()) {
            items.push_back({"", "", true});
            if (r.pinned) items.push_back({"Eliminar del dock", "dock_unpin", false});
            else items.push_back({"Añadir al dock", "dock_pin", false});
        }
    } else if (r.type == RES_FILE) {
        items.push_back({"Abrir", "open", false});
        items.push_back({"Abrir carpeta contenedora", "open_parent", false});
    } else if (r.type == RES_APPIMAGE || r.type == RES_FLATPAK) {
        items.push_back({"Instalar y abrir", "install_open", false});
        items.push_back({"Solo instalar", "install_only", false});
    } else if (r.type == RES_ARTCRAFT) {
        items.push_back({"Instalar y abrir en ArtCraft", "artcraft_open", false});
        items.push_back({"Abrir ArtCraft Launcher", "artcraft_launcher", false});
    }
    return items;
}

static void open_context_menu(int row_idx, float lx, float ly) {
    if (row_idx < 0 || row_idx >= static_cast<int>(g_ui.results.size())) return;
    g_ui.selected = row_idx;
    g_ui.ctx_result = g_ui.results[static_cast<size_t>(row_idx)];
    g_ui.ctx_items = build_context_items(g_ui.ctx_result);
    if (g_ui.ctx_items.empty()) {
        g_ui.ctx_open = false;
        return;
    }
    g_ui.ctx_open = true;
    g_ui.ctx_sel = -1;
    g_ui.ctx_x = lx;
    g_ui.ctx_y = ly;
    mark_dirty();
}

static void execute_context_action(const Result &r, const std::string &action) {
    if (action.empty()) return;
    if (action == "open") {
        execute_result(r);
    } else if (action.rfind("action:", 0) == 0) {
        int idx = std::atoi(action.substr(7).c_str());
        if (idx >= 0 && idx < static_cast<int>(r.actions.size())) {
            launch_exec(r.actions[static_cast<size_t>(idx)].exec, r.key);
            launcher_hide();
        }
    } else if (action == "dock_pin" || action == "dock_unpin") {
        bool add = action == "dock_pin";
        if (r.type == RES_WEB || r.type == RES_AI) ensure_and_pin_web(r, add);
        else dock_toggle_app(r, add);
    } else if (action == "install_open" || action == "install_only") {
        bool open_after = action == "install_open";
        if (r.type == RES_APPIMAGE) start_appimage_install(r, open_after);
        else if (r.type == RES_FLATPAK) start_flatpak_install(r, open_after);
    } else if (action == "artcraft_open" || action == "artcraft_launcher") {
        run_background("artcraft-launcher");
        launcher_hide();
    } else if (action == "open_parent") {
        run_background("xdg-open " + shell_quote(fs::path(r.data).parent_path().string()));
        launcher_hide();
    }
}

// ── Ventana / eventos ───────────────────────────────────────────────────────

static void release_ui_resources() {
    if (g_win) SDL_StopTextInput();
    if (g_tex) { SDL_DestroyTexture(g_tex); g_tex = nullptr; g_tex_w = g_tex_h = 0; }
    if (g_ren) { SDL_DestroyRenderer(g_ren); g_ren = nullptr; }
    if (g_win) { SDL_DestroyWindow(g_win); g_win = nullptr; }
    if (g_sdl_inited) {
        SDL_Quit();
        g_sdl_inited = false;
    }
    g_pixels.clear();
    g_pixels.shrink_to_fit();
    g_icon_cache.clear();
    g_bg_image.reset();
    if (!g_bg_path.empty()) {
        unlink(g_bg_path.c_str());
        g_bg_path.clear();
    }
    g_hits.clear();
    g_ui.results.clear();
    g_ui.results.shrink_to_fit();
    g_ui.ctx_open = false;
    g_ui.ctx_items.clear();
    g_ui.hover_action.clear();
    malloc_trim(0);
}

static void launcher_hide() {
    if (!g_ui.visible) return;
    g_ui.visible = false;
    release_ui_resources();
    if (!g_daemon_mode) g_quit.store(true);
}

static void box_blur_h(const std::vector<uint32_t> &src, std::vector<uint32_t> &dst, int w, int h, int r) {
    const int window = 2 * r + 1;
    for (int y = 0; y < h; ++y) {
        long long sb = 0, sg = 0, sr = 0, sa = 0;
        auto add = [&](int x) {
            uint32_t p = src[static_cast<size_t>(y) * w + x];
            sb += p & 0xff;
            sg += (p >> 8) & 0xff;
            sr += (p >> 16) & 0xff;
            sa += (p >> 24) & 0xff;
        };
        auto sub = [&](int x) {
            uint32_t p = src[static_cast<size_t>(y) * w + x];
            sb -= p & 0xff;
            sg -= (p >> 8) & 0xff;
            sr -= (p >> 16) & 0xff;
            sa -= (p >> 24) & 0xff;
        };
        for (int x = -r; x <= r; ++x) add(std::clamp(x, 0, w - 1));
        for (int x = 0; x < w; ++x) {
            dst[static_cast<size_t>(y) * w + x] =
                static_cast<uint32_t>((sb / window) & 0xff) |
                (static_cast<uint32_t>((sg / window) & 0xff) << 8) |
                (static_cast<uint32_t>((sr / window) & 0xff) << 16) |
                (static_cast<uint32_t>((sa / window) & 0xff) << 24);
            sub(std::clamp(x - r, 0, w - 1));
            add(std::clamp(x + r + 1, 0, w - 1));
        }
    }
}

static void box_blur_v(const std::vector<uint32_t> &src, std::vector<uint32_t> &dst, int w, int h, int r) {
    const int window = 2 * r + 1;
    for (int x = 0; x < w; ++x) {
        long long sb = 0, sg = 0, sr = 0, sa = 0;
        auto add = [&](int y) {
            uint32_t p = src[static_cast<size_t>(y) * w + x];
            sb += p & 0xff;
            sg += (p >> 8) & 0xff;
            sr += (p >> 16) & 0xff;
            sa += (p >> 24) & 0xff;
        };
        auto sub = [&](int y) {
            uint32_t p = src[static_cast<size_t>(y) * w + x];
            sb -= p & 0xff;
            sg -= (p >> 8) & 0xff;
            sr -= (p >> 16) & 0xff;
            sa -= (p >> 24) & 0xff;
        };
        for (int y = -r; y <= r; ++y) add(std::clamp(y, 0, h - 1));
        for (int y = 0; y < h; ++y) {
            dst[static_cast<size_t>(y) * w + x] =
                static_cast<uint32_t>((sb / window) & 0xff) |
                (static_cast<uint32_t>((sg / window) & 0xff) << 8) |
                (static_cast<uint32_t>((sr / window) & 0xff) << 16) |
                (static_cast<uint32_t>((sa / window) & 0xff) << 24);
            sub(std::clamp(y - r, 0, h - 1));
            add(std::clamp(y + r + 1, 0, h - 1));
        }
    }
}

static void blur_background_image() {
    if (!g_bg_image) return;
    int w = g_bg_image->width();
    int h = g_bg_image->height();
    if (w <= 0 || h <= 0) return;
    std::vector<uint32_t> pixels(static_cast<size_t>(w) * h);
    SkImageInfo info = SkImageInfo::Make(w, h, kRGBA_8888_SkColorType, kPremul_SkAlphaType);
    if (!g_bg_image->readPixels(info, pixels.data(), static_cast<size_t>(w) * 4, 0, 0)) return;
    // Desenfoca a baja resolución (rápido incluso en 1080p/4K) y luego se
    // estira con interpolación lineal: vidrio líquido sin coste apreciable.
    int factor = std::max(1, std::max(w, h) / 420);
    int sw = (w + factor - 1) / factor;
    int sh = (h + factor - 1) / factor;
    std::vector<uint32_t> small(static_cast<size_t>(sw) * sh);
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            small[static_cast<size_t>(y) * sw + x] =
                pixels[static_cast<size_t>(std::min(h - 1, y * factor)) * w + std::min(w - 1, x * factor)];
        }
    }
    std::vector<uint32_t> tmp(small.size());
    int radius = std::max(3, sw / 42);
    for (int pass = 0; pass < 2; ++pass) {
        box_blur_h(small, tmp, sw, sh, radius);
        box_blur_v(tmp, small, sw, sh, radius);
    }
    SkImageInfo small_info = SkImageInfo::Make(sw, sh, kRGBA_8888_SkColorType, kPremul_SkAlphaType);
    SkBitmap bitmap;
    if (!bitmap.tryAllocPixels(small_info)) return;
    unsigned char *dst = static_cast<unsigned char *>(bitmap.getPixels());
    for (int y = 0; y < sh; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * bitmap.rowBytes(),
                    small.data() + static_cast<size_t>(y) * sw, static_cast<size_t>(sw) * 4);
    }
    g_bg_image = SkImages::RasterFromBitmap(bitmap);
}

static void capture_desktop_background() {
    g_bg_image.reset();
    g_bg_path = "/tmp/aso-buscar-bg-" + std::to_string(getuid()) + ".png";
    unlink(g_bg_path.c_str());
    // Silenciar las notificaciones mientras se toma la captura para que no
    // aparezca el aviso «Captura de pantalla» encima del spotlight.
    std::string dnd = "gdbus call --session --dest org.cutefish.Notification --object-path /Notification "
                      "--method ";
    std::string prop = run_capture(dnd + "org.freedesktop.DBus.Properties.Get org.cutefish.Notification "
                                         "doNotDisturb 2>/dev/null");
    bool was_dnd = prop.find("true") != std::string::npos;
    std::system((dnd + "org.cutefish.Notification.setDoNotDisturb true >/dev/null 2>&1").c_str());
    usleep(60000);
    std::string cmd = "cutefish-screenshot " + shell_quote(g_bg_path) + " >/dev/null 2>&1";
    int rc = std::system(cmd.c_str());
    if (!was_dnd) {
        std::system((dnd + "org.cutefish.Notification.setDoNotDisturb false >/dev/null 2>&1").c_str());
    }
    if (rc != 0) return;
    sk_sp<SkData> data = SkData::MakeFromFileName(g_bg_path.c_str());
    if (data) g_bg_image = SkImages::DeferredFromEncodedData(data);
    blur_background_image();
}

static bool ensure_sdl() {
    if (g_sdl_inited) return true;
    // En Cutefish la sesión es Wayland; forzar Wayland evita que SDL elija
    // X11/XWayland (el daemon de autostart puede no tener XAUTHORITY).
    if (std::getenv("WAYLAND_DISPLAY") && *std::getenv("WAYLAND_DISPLAY")) {
        setenv("SDL_VIDEODRIVER", "wayland", 0);
        SDL_SetHint("SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR", "0");
    }
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return false;
    }
    g_sdl_inited = true;
    return true;
}

static void launcher_show() {
    if (g_ui.visible) return;
    if (!ensure_sdl()) return;
    capture_desktop_background();
    g_win = SDL_CreateWindow("Buscar e Instalar", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 1280, 800,
                             SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_BORDERLESS);
    if (!g_win) {
        std::fprintf(stderr, "buscar-e-instalar: SDL_CreateWindow: %s\n", SDL_GetError());
        return;
    }
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
    if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, 0);
    if (!g_ren) {
        std::fprintf(stderr, "buscar-e-instalar: SDL_CreateRenderer: %s\n", SDL_GetError());
        SDL_DestroyWindow(g_win);
        g_win = nullptr;
        return;
    }
    SDL_StartTextInput();
    g_ui.visible = true;
    g_ui.query.clear();
    g_ui.selected = 0;
    g_ui.scroll = 0;
    g_ui.status.clear();
    g_ui.status_error = false;
    g_ui.ctx_open = false;
    g_ui.ctx_items.clear();
    g_ui.hover_action.clear();
    load_catalog();
    scan_apps();
    g_pinned = load_pinned();
    refresh_results();
    start_file_index_scan(false);
    mark_dirty();
}

static void toggle_launcher() {
    if (g_ui.visible) launcher_hide();
    else launcher_show();
}

static void set_query(const std::string &q) {
    g_ui.query = q;
    if (g_ui.query.size() > 200) g_ui.query.resize(200);
    if (g_ui.query.size() >= 2) start_file_index_scan(false);
    refresh_results();
}

struct GridRow {
    bool divider = false;
    int divider_index = -1;
    std::vector<int> items;
};

static std::vector<GridRow> build_grid_rows(int cols) {
    cols = std::max(1, cols);
    std::vector<GridRow> rows;
    std::vector<int> cur;
    for (int i = 0; i < static_cast<int>(g_ui.results.size()); ++i) {
        if (g_ui.results[static_cast<size_t>(i)].type == RES_DIVIDER) {
            if (!cur.empty()) {
                GridRow row;
                row.items = std::move(cur);
                cur.clear();
                rows.push_back(std::move(row));
            }
            GridRow div;
            div.divider = true;
            div.divider_index = i;
            rows.push_back(std::move(div));
        } else {
            cur.push_back(i);
            if (static_cast<int>(cur.size()) >= cols) {
                GridRow row;
                row.items = std::move(cur);
                cur.clear();
                rows.push_back(std::move(row));
            }
        }
    }
    if (!cur.empty()) {
        GridRow row;
        row.items = std::move(cur);
        rows.push_back(std::move(row));
    }
    return rows;
}

static void grid_move(int dx, int dy) {
    if (g_ui.results.empty()) return;
    auto rows = build_grid_rows(g_grid_cols);
    if (rows.empty()) return;
    int sel = g_ui.selected;
    if (sel < 0 || sel >= static_cast<int>(g_ui.results.size()) ||
        g_ui.results[static_cast<size_t>(sel)].type == RES_DIVIDER) {
        sel = -1;
        for (const auto &row : rows) {
            if (!row.divider && !row.items.empty()) { sel = row.items.front(); break; }
        }
        if (sel < 0) return;
        g_ui.selected = sel;
    }
    int cur_row = -1, cur_col = 0;
    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        if (rows[r].divider) continue;
        for (int c = 0; c < static_cast<int>(rows[r].items.size()); ++c) {
            if (rows[r].items[c] == sel) { cur_row = r; cur_col = c; break; }
        }
        if (cur_row >= 0) break;
    }
    if (cur_row < 0) return;

    auto next_non_divider = [&](int from, int dir) -> int {
        int r = from + dir;
        while (r >= 0 && r < static_cast<int>(rows.size())) {
            if (!rows[r].divider && !rows[r].items.empty()) return r;
            r += dir;
        }
        return -1;
    };

    if (dx != 0) {
        int nc = cur_col + dx;
        if (nc >= 0 && nc < static_cast<int>(rows[cur_row].items.size())) {
            g_ui.selected = rows[cur_row].items[static_cast<size_t>(nc)];
        } else {
            int nr = next_non_divider(cur_row, dx > 0 ? 1 : -1);
            if (nr >= 0) {
                g_ui.selected = dx > 0 ? rows[nr].items.front() : rows[nr].items.back();
            } else if (dx > 0) {
                // Al final: envolver al principio.
                int first = next_non_divider(-1, 1);
                if (first >= 0) g_ui.selected = rows[first].items.front();
            } else {
                int last = next_non_divider(static_cast<int>(rows.size()), -1);
                if (last >= 0) g_ui.selected = rows[last].items.back();
            }
        }
    } else if (dy != 0) {
        int step = dy > 0 ? 1 : -1;
        int remaining = std::abs(dy);
        int r = cur_row;
        int target = cur_row;
        while (remaining > 0) {
            int nr = next_non_divider(r, step);
            if (nr < 0) break;
            r = nr;
            target = nr;
            --remaining;
        }
        if (remaining == 0 && target != cur_row) {
            const auto &items = rows[target].items;
            int col = std::min(cur_col, static_cast<int>(items.size()) - 1);
            g_ui.selected = items[static_cast<size_t>(col)];
        }
    }
    mark_dirty();
}

static void run_selected() {
    if (g_ui.results.empty() || g_ui.selected < 0) return;
    int idx = std::max(0, std::min(g_ui.selected, static_cast<int>(g_ui.results.size()) - 1));
    execute_result(g_ui.results[static_cast<size_t>(idx)]);
}

static void handle_key(SDL_Keycode sym, bool ctrl, bool alt, bool meta) {
    if (g_ui.ctx_open) {
        if (sym == SDLK_ESCAPE) {
            g_ui.ctx_open = false;
            g_ui.ctx_items.clear();
            mark_dirty();
            return;
        }
        if (sym == SDLK_UP || sym == SDLK_DOWN) {
            int n = static_cast<int>(g_ui.ctx_items.size());
            int dir = sym == SDLK_UP ? -1 : 1;
            int cur = g_ui.ctx_sel;
            for (int step = 0; step < n; ++step) {
                cur = (cur + dir + n) % n;
                if (!g_ui.ctx_items[static_cast<size_t>(cur)].separator &&
                    !g_ui.ctx_items[static_cast<size_t>(cur)].action.empty()) {
                    break;
                }
            }
            g_ui.ctx_sel = cur;
            mark_dirty();
            return;
        }
        if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
            if (g_ui.ctx_sel >= 0 && g_ui.ctx_sel < static_cast<int>(g_ui.ctx_items.size())) {
                auto item = g_ui.ctx_items[static_cast<size_t>(g_ui.ctx_sel)];
                Result r = g_ui.ctx_result;
                g_ui.ctx_open = false;
                g_ui.ctx_items.clear();
                execute_context_action(r, item.action);
            }
            return;
        }
        return;
    }
    if (sym == SDLK_ESCAPE) {
        launcher_hide();
        return;
    }
    if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
        if (!(ctrl || alt || meta)) run_selected();
        return;
    }
    if (sym == SDLK_LEFT) { grid_move(-1, 0); return; }
    if (sym == SDLK_RIGHT) { grid_move(1, 0); return; }
    if (sym == SDLK_UP) { grid_move(0, -1); return; }
    if (sym == SDLK_DOWN || sym == SDLK_TAB) { grid_move(0, 1); return; }
    if (sym == SDLK_PAGEUP) { grid_move(0, -3); return; }
    if (sym == SDLK_PAGEDOWN) { grid_move(0, 3); return; }
    if (sym == SDLK_BACKSPACE) {
        std::string q = g_ui.query;
        remove_last_utf8(q);
        set_query(q);
        return;
    }
    if (sym == SDLK_u && ctrl) {
        set_query("");
        return;
    }
    if (sym == SDLK_v && ctrl) {
        char *clip = SDL_GetClipboardText();
        if (clip) {
            std::string q = g_ui.query;
            for (unsigned char c : std::string(clip)) {
                if (c >= 0x20 && c != 0x7f) q.push_back(static_cast<char>(c));
            }
            SDL_free(clip);
            set_query(q);
        }
        return;
    }
    if (sym == SDLK_w && ctrl) {
        std::string q = g_ui.query;
        while (!q.empty() && std::isspace(static_cast<unsigned char>(q.back()))) q.pop_back();
        while (!q.empty() && !std::isspace(static_cast<unsigned char>(q.back()))) q.pop_back();
        set_query(trim_str(q));
        return;
    }
}

static void handle_text(const char *text) {
    if (!text || g_ui.ctx_open) return;
    std::string q = g_ui.query;
    for (unsigned char c : std::string(text)) {
        if (c >= 0x20 && c != 0x7f) q.push_back(static_cast<char>(c));
    }
    set_query(q);
}

static void fill_hover(float lx, float ly) {
    std::string found;
    for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
        if (lx >= it->x && lx <= it->x + it->w && ly >= it->y && ly <= it->y + it->h) {
            found = it->action;
            break;
        }
    }
    if (found != g_ui.hover_action) {
        g_ui.hover_action = found;
        mark_dirty();
    }
}

static void click_at(float lx, float ly) {
    if (g_ui.ctx_open) {
        for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
            if (it->action.rfind("ctx:", 0) == 0 && lx >= it->x && lx <= it->x + it->w &&
                ly >= it->y && ly <= it->y + it->h) {
                int idx = std::atoi(it->action.substr(4).c_str());
                if (idx >= 0 && idx < static_cast<int>(g_ui.ctx_items.size())) {
                    auto item = g_ui.ctx_items[static_cast<size_t>(idx)];
                    Result r = g_ui.ctx_result;
                    g_ui.ctx_open = false;
                    g_ui.ctx_items.clear();
                    execute_context_action(r, item.action);
                }
                return;
            }
        }
        g_ui.ctx_open = false;
        g_ui.ctx_items.clear();
        mark_dirty();
        return;
    }
    for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
        if (lx >= it->x && lx <= it->x + it->w && ly >= it->y && ly <= it->y + it->h) {
            if (it->action.rfind("row:", 0) == 0) {
                int idx = std::atoi(it->action.substr(4).c_str());
                if (idx >= 0 && idx < static_cast<int>(g_ui.results.size())) {
                    g_ui.selected = idx;
                    run_selected();
                }
            }
            mark_dirty();
            return;
        }
    }
    // Clic fuera de las tarjetas flotantes: cerrar (como Spotlight).
    launcher_hide();
}

static void right_click_at(float lx, float ly) {
    for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
        if (it->action.rfind("row:", 0) != 0) continue;
        if (lx >= it->x && lx <= it->x + it->w && ly >= it->y && ly <= it->y + it->h) {
            int idx = std::atoi(it->action.substr(4).c_str());
            open_context_menu(idx, lx, ly);
            return;
        }
    }
    g_ui.ctx_open = false;
    g_ui.ctx_items.clear();
    mark_dirty();
}

// ── Dibujo ───────────────────────────────────────────────────────────────────

static void add_hit(float x, float y, float w, float h, const std::string &action) {
    g_hits.push_back(Hit{x, y, w, h, action});
}

static void draw_ui(SkCanvas *c, float W, float H) {
    // Fondo: captura del escritorio con velo claro translúcido (efecto
    // Spotlight/Launchpad flotante sobre el escritorio).
    if (g_bg_image) {
        SkPaint bp;
        bp.setAntiAlias(true);
        c->drawImageRect(g_bg_image.get(), SkRect::MakeXYWH(0, 0, W, H),
                         SkSamplingOptions(SkFilterMode::kLinear), &bp);
        SkPaint frost;
        frost.setColor(SkColorSetARGB(58, 232, 236, 244));
        c->drawRect(SkRect::MakeXYWH(0, 0, W, H), frost);
    } else {
        SkPaint bg;
        bg.setColor(COL_FONDO);
        c->drawRect(SkRect::MakeXYWH(0, 0, W, H), bg);
    }

    const float search_w = std::min(660.0f, W - 120.0f);
    const float search_x = (W - search_w) / 2.0f;
    const float search_y = 44.0f;
    const float search_h = 62.0f;

    // Píldora de búsqueda flotante.
    fill_round(c, search_x, search_y + 10.0f, search_w, search_h, search_h / 2.0f, SkColorSetARGB(55, 0, 0, 0));
    fill_round(c, search_x, search_y + 4.0f, search_w, search_h, search_h / 2.0f, SkColorSetARGB(45, 0, 0, 0));
    fill_round(c, search_x, search_y, search_w, search_h, search_h / 2.0f, SkColorSetARGB(202, 34, 36, 43));
    stroke_round(c, search_x, search_y, search_w, search_h, search_h / 2.0f, SkColorSetARGB(85, 255, 255, 255), 1.5f);
    add_hit(search_x, search_y, search_w, search_h, "noop");

    SkPaint ip;
    ip.setAntiAlias(true);
    ip.setColor(SkColorSetARGB(175, 235, 238, 244));
    ip.setStyle(SkPaint::kStroke_Style);
    ip.setStrokeWidth(2.4f);
    c->drawCircle(search_x + 38.0f, search_y + 29.0f, 8.0f, ip);
    c->drawLine(search_x + 44.0f, search_y + 35.0f, search_x + 50.0f, search_y + 41.0f, ip);

    if (g_ui.query.empty()) {
        draw_text(c, "Buscar e Instalar", search_x + 68.0f, search_y + 39.0f, 20.0f,
                  SkColorSetARGB(185, 235, 238, 244), 0, search_w - 100.0f);
    } else {
        draw_text(c, g_ui.query, search_x + 68.0f, search_y + 39.0f, 22.0f, COL_BLANCO, 0, search_w - 100.0f);
        float qw = measure_text(g_ui.query, 22.0f, false);
        float caret_x = std::min(search_x + search_w - 28.0f, search_x + 70.0f + qw + 2.0f);
        auto now = std::chrono::steady_clock::now().time_since_epoch();
        bool blink = (std::chrono::duration_cast<std::chrono::milliseconds>(now).count() / 500) % 2 == 0;
        if (blink) {
            SkPaint cp;
            cp.setColor(COL_VERDE);
            c->drawRect(SkRect::MakeXYWH(caret_x, search_y + 16.0f, 2.0f, 30.0f), cp);
        }
    }

    const float panel_w = std::min(1080.0f, W - 110.0f);
    const float px = (W - panel_w) / 2.0f;
    const float panel_y = search_y + search_h + 18.0f;
    const float footer_h = 36.0f;
    // Tarjeta flotante: deja ver el escritorio y el dock alrededor.
    const float panel_bottom_limit = H - 130.0f;
    float panel_h = std::max(220.0f, panel_bottom_limit - panel_y);

    fill_round(c, px, panel_y + 14.0f, panel_w, panel_h, 30.0f, SkColorSetARGB(70, 0, 0, 0));
    fill_round(c, px, panel_y + 6.0f, panel_w, panel_h, 30.0f, SkColorSetARGB(55, 0, 0, 0));
    fill_round(c, px, panel_y, panel_w, panel_h, 30.0f, SkColorSetARGB(176, 52, 55, 63));
    stroke_round(c, px, panel_y, panel_w, panel_h, 30.0f, SkColorSetARGB(90, 255, 255, 255), 1.4f);
    add_hit(px, panel_y, panel_w, panel_h, "noop");

    const int cols = std::clamp(static_cast<int>(panel_w / 150.0f), 4, 8);
    g_grid_cols = cols;
    auto rows = build_grid_rows(cols);
    g_grid_total_rows = static_cast<int>(rows.size());

    const float rows_y0 = panel_y + 16.0f;
    const float rows_bottom = panel_y + panel_h - footer_h - 4.0f;
    const float avail = std::max(40.0f, rows_bottom - rows_y0);
    const float cell_h = 114.0f;
    const float div_h = 26.0f;
    auto row_h = [&](const GridRow &row) { return row.divider ? div_h : cell_h; };

    int selected_row = -1;
    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
        if (rows[r].divider) continue;
        for (int idx : rows[r].items) {
            if (idx == g_ui.selected) { selected_row = r; break; }
        }
        if (selected_row >= 0) break;
    }
    if (selected_row < 0 && !rows.empty()) {
        for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
            if (!rows[r].divider && !rows[r].items.empty()) {
                g_ui.selected = rows[r].items.front();
                selected_row = r;
                break;
            }
        }
    }
    if (rows.empty()) {
        g_ui.scroll = 0;
    } else {
        g_ui.scroll = std::max(0, std::min(g_ui.scroll, static_cast<int>(rows.size()) - 1));
        if (selected_row >= 0) {
            if (selected_row < g_ui.scroll) g_ui.scroll = selected_row;
            while (g_ui.scroll < selected_row) {
                float hsum = 0.0f;
                for (int r = g_ui.scroll; r <= selected_row; ++r) hsum += row_h(rows[static_cast<size_t>(r)]);
                if (hsum <= avail) break;
                ++g_ui.scroll;
            }
        }
        while (g_ui.scroll > 0) {
            float hsum = 0.0f;
            for (int r = g_ui.scroll; r < static_cast<int>(rows.size()); ++r)
                hsum += row_h(rows[static_cast<size_t>(r)]);
            if (hsum <= avail) --g_ui.scroll;
            else break;
        }
    }

    if (rows.empty()) {
        const char *msg = g_ui.query.size() >= 2 && g_files_scanning.load() ? "Buscando archivos…" : "Sin resultados";
        draw_text(c, msg, px + panel_w / 2.0f, panel_y + 60.0f, 16.0f, COL_TEXTO2, 1, panel_w - 56.0f);
    }

    const int first = rows.empty() ? 0 : std::max(0, std::min(g_ui.scroll, static_cast<int>(rows.size()) - 1));
    const float cell_w = (panel_w - 32.0f) / static_cast<float>(cols);
    const float x0 = px + 16.0f;
    float y = rows_y0;
    int last_drawn = first - 1;
    for (int r = first; r < static_cast<int>(rows.size()); ++r) {
        const GridRow &row = rows[static_cast<size_t>(r)];
        float rh = row_h(row);
        if (y + rh > rows_bottom + 0.5f) break;
        last_drawn = r;
        if (row.divider) {
            SkPaint lp;
            lp.setColor(SkColorSetARGB(46, 255, 255, 255));
            c->drawRect(SkRect::MakeXYWH(px + 32.0f, y + rh / 2.0f, panel_w - 64.0f, 1.0f), lp);
            y += rh;
            continue;
        }
        for (int ci = 0; ci < static_cast<int>(row.items.size()); ++ci) {
            int idx = row.items[static_cast<size_t>(ci)];
            if (idx < 0 || idx >= static_cast<int>(g_ui.results.size())) continue;
            const Result &res = g_ui.results[static_cast<size_t>(idx)];
            float cell_x = x0 + static_cast<float>(ci) * cell_w;
            std::string act = "row:" + std::to_string(idx);
            bool selected = idx == g_ui.selected;
            bool hover = g_ui.hover_action == act;
            if (selected || hover) {
                fill_round(c, cell_x + 4.0f, y + 2.0f, cell_w - 8.0f, rh - 6.0f, 16.0f,
                           selected ? SkColorSetARGB(58, 255, 255, 255) : SkColorSetARGB(28, 255, 255, 255));
                if (selected) {
                    stroke_round(c, cell_x + 4.0f, y + 2.0f, cell_w - 8.0f, rh - 6.0f, 16.0f,
                                 SkColorSetARGB(190, 0x36, 0xe4, 0x52), 1.5f);
                }
            }
            const float icon_s = 68.0f;
            const float icon_x = cell_x + (cell_w - icon_s) / 2.0f;
            const float icon_y = y + 8.0f;
            InstallState ist;
            bool installing = install_state_for(res.key, ist);
            if (installing) {
                draw_pie_progress(c, icon_x + icon_s / 2.0f, icon_y + icon_s / 2.0f, 31.0f, ist.progress);
            } else if (!res.icon_path.empty()) {
                draw_icon_image(c, res.icon_path, icon_x, icon_y, icon_s, 16.0f);
            } else {
                SkColor ic = color_for_key(res.key);
                fill_round(c, icon_x, icon_y, icon_s, icon_s, 16.0f, ic);
                std::string letter = "?";
                if (res.type == RES_FILE) letter = "F";
                else if (res.type == RES_WEB) letter = "W";
                else if (res.type == RES_AI) letter = "✦";
                else if (res.type == RES_APPIMAGE) letter = "↓";
                else if (res.type == RES_FLATPAK) letter = "P";
                else if (res.type == RES_ARTCRAFT) letter = "C";
                else if (!res.title.empty()) {
                    unsigned char ch = static_cast<unsigned char>(res.title[0]);
                    letter = std::string(1, static_cast<char>(std::toupper(ch)));
                }
                draw_text(c, letter, icon_x + icon_s / 2.0f, icon_y + 44.0f, 28.0f, COL_BLANCO, 1, 0.0f, true);
            }

            bool show_cross = !res.installed && res.type != RES_WEB && res.type != RES_AI &&
                              res.type != RES_FILE && res.type != RES_DIVIDER;
            float title_max = cell_w - 22.0f - (show_cross ? 18.0f : 0.0f);
            std::string shown_title = elide_text(res.title, 14.0f, true, title_max);
            float tw = measure_text(shown_title, 14.0f, true);
            float total_w = tw + (show_cross ? 18.0f : 0.0f);
            float tx = cell_x + (cell_w - total_w) / 2.0f;
            draw_text(c, shown_title, tx, y + 98.0f, 14.0f, COL_TEXTO, 0, 0.0f, true);
            if (show_cross) draw_crossed_download(c, tx + tw + 4.0f, y + 85.0f, 14.0f);

            add_hit(cell_x + 4.0f, y + 2.0f, cell_w - 8.0f, rh - 6.0f, act);
        }
        y += rh;
    }

    // Barra de desplazamiento vertical.
    if (!rows.empty() && (first > 0 || last_drawn + 1 < static_cast<int>(rows.size()))) {
        float track_x = px + panel_w - 9.0f;
        float track_y = rows_y0 + 4.0f;
        float track_h = std::max(24.0f, rows_bottom - rows_y0 - 8.0f);
        fill_round(c, track_x, track_y, 3.0f, track_h, 1.5f, SkColorSetARGB(48, 255, 255, 255));
        float frac_vis = static_cast<float>(last_drawn - first + 1) / static_cast<float>(std::max(1, static_cast<int>(rows.size())));
        float thumb_h = std::max(26.0f, track_h * std::min(1.0f, frac_vis));
        float frac_top = static_cast<float>(first) / static_cast<float>(std::max(1, static_cast<int>(rows.size())));
        float thumb_y = track_y + frac_top * std::max(1.0f, track_h - thumb_h);
        fill_round(c, track_x, std::min(thumb_y, track_y + track_h - thumb_h), 3.0f, thumb_h, 1.5f, SkColorSetARGB(140, 255, 255, 255));
    }

    // Pie de panel.
    float fy = panel_y + panel_h - 14.0f;
    if (!g_ui.status.empty()) {
        draw_text(c, g_ui.status, px + panel_w / 2.0f, fy, 12.5f, g_ui.status_error ? COL_ROJO : COL_VERDE, 1,
                  panel_w - 48.0f);
    } else {
        draw_text(c, "Flechas navegar · Enter abrir/instalar · clic derecho opciones · Esc cerrar",
                  px + panel_w / 2.0f, fy, 11.5f, SkColorSetARGB(125, 255, 255, 255), 1, panel_w - 48.0f);
    }

    // Menú contextual.
    if (g_ui.ctx_open && !g_ui.ctx_items.empty()) {
        const float mw = 290.0f;
        float mh = 12.0f;
        for (const auto &it : g_ui.ctx_items) mh += it.separator ? 9.0f : 34.0f;
        mh += 8.0f;
        float mx = g_ui.ctx_x;
        float my = g_ui.ctx_y;
        if (mx + mw > W - 12.0f) mx = W - 12.0f - mw;
        if (my + mh > H - 12.0f) my = H - 12.0f - mh;
        mx = std::max(12.0f, mx);
        my = std::max(12.0f, my);
        fill_round(c, mx + 4.0f, my + 6.0f, mw, mh, 14.0f, SkColorSetARGB(90, 0, 0, 0));
        fill_round(c, mx, my, mw, mh, 14.0f, SkColorSetARGB(242, 42, 45, 52));
        stroke_round(c, mx, my, mw, mh, 14.0f, SkColorSetARGB(55, 255, 255, 255), 1.0f);
        float cy = my + 8.0f;
        for (size_t i = 0; i < g_ui.ctx_items.size(); ++i) {
            const auto &it = g_ui.ctx_items[i];
            if (it.separator) {
                SkPaint lp;
                lp.setColor(SkColorSetARGB(38, 255, 255, 255));
                c->drawRect(SkRect::MakeXYWH(mx + 12.0f, cy + 4.0f, mw - 24.0f, 1.0f), lp);
                cy += 9.0f;
                continue;
            }
            std::string act = "ctx:" + std::to_string(i);
            bool hover = g_ui.hover_action == act;
            bool sel = static_cast<int>(i) == g_ui.ctx_sel || hover;
            if (sel) fill_round(c, mx + 6.0f, cy + 1.0f, mw - 12.0f, 32.0f, 8.0f, SkColorSetARGB(55, 255, 255, 255));
            draw_text(c, it.label, mx + 18.0f, cy + 22.0f, 14.5f, it.action.empty() ? COL_TEXTO3 : COL_TEXTO, 0,
                      mw - 36.0f);
            if (!it.action.empty()) add_hit(mx + 6.0f, cy + 1.0f, mw - 12.0f, 32.0f, act);
            cy += 34.0f;
        }
    }
}

// ── Socket y bucle principal ─────────────────────────────────────────────────

static std::string make_socket_path() {
    return "/tmp/aso-buscar-" + std::to_string(getuid()) + ".sock";
}

static std::string make_ui_socket_path() {
    return "/tmp/aso-buscar-ui-" + std::to_string(getuid()) + ".sock";
}

static bool socket_try_notify(const std::string &path, bool send_toggle) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    if (send_toggle) {
        const char msg[] = "toggle\n";
        (void)!write(fd, msg, sizeof(msg) - 1);
    }
    close(fd);
    return true;
}

static bool setup_socket_at(const std::string &path) {
    unlink(path.c_str());
    g_sock_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_sock_fd < 0) return false;
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
    if (bind(g_sock_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) return false;
    chmod(path.c_str(), 0600);
    if (listen(g_sock_fd, 8) != 0) return false;
    g_sock_path = path;
    return true;
}

static bool drain_socket_events() {
    bool toggled = false;
    if (g_sock_fd < 0) return false;
    for (;;) {
        int c = accept4(g_sock_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) break;
        char buf[64] = {0};
        ssize_t n = read(c, buf, sizeof(buf) - 1);
        close(c);
        if (n > 0 && std::string(buf, static_cast<size_t>(n)).find("toggle") != std::string::npos) {
            toggled = true;
        }
    }
    return toggled;
}

// Demonio ligero: solo escucha el atajo y lanza/cierra el proceso de UI, que
// es quien carga Skia/SDL y libera toda su memoria al ocultarse.
static int run_daemon() {
    g_sock_path = make_socket_path();
    if (socket_try_notify(g_sock_path, false)) return 0;
    if (!setup_socket_at(g_sock_path)) {
        std::fprintf(stderr, "buscar-e-instalar: no se pudo abrir %s\n", g_sock_path.c_str());
        return 1;
    }
    std::string ui_sock = make_ui_socket_path();
    unlink(ui_sock.c_str());
    pid_t child = -1;
    while (!g_quit.load()) {
        if (child > 0) {
            int st = 0;
            if (waitpid(child, &st, WNOHANG) == child) child = -1;
        }
        struct pollfd pfd { g_sock_fd, POLLIN, 0 };
        poll(&pfd, 1, 250);
        if (!(pfd.revents & POLLIN)) continue;
        bool toggled = false;
        for (;;) {
            int c = accept4(g_sock_fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (c < 0) break;
            char buf[64] = {0};
            ssize_t n = read(c, buf, sizeof(buf) - 1);
            close(c);
            if (n > 0 && std::string(buf, static_cast<size_t>(n)).find("toggle") != std::string::npos) toggled = true;
        }
        if (!toggled || g_quit.load()) continue;
        bool alive = false;
        if (child > 0) {
            int st = 0;
            pid_t r = waitpid(child, &st, WNOHANG);
            if (r == child) child = -1;
            else alive = true;
        }
        if (alive) {
            if (!socket_try_notify(ui_sock, true)) {
                kill(child, SIGTERM);
                child = -1;
            }
            continue;
        }
        unlink(ui_sock.c_str());
        pid_t p = fork();
        if (p == 0) {
            setsid();
            execl("/proc/self/exe", "buscar-e-instalar", "--ui", static_cast<char *>(nullptr));
            _exit(127);
        }
        if (p > 0) child = p;
    }
    if (child > 0) kill(child, SIGTERM);
    close(g_sock_fd);
    g_sock_fd = -1;
    unlink(g_sock_path.c_str());
    return 0;
}

static std::string system_font_family() {
    std::ifstream in(g_home / ".config/cutefish/services.conf");
    if (!in) return "sans-serif";
    std::string section, line;
    while (std::getline(in, line)) {
        line = trim_str(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (section == "Appearance" && trim_str(line.substr(0, eq)) == "Font") {
            std::string fam = trim_str(line.substr(eq + 1));
            if (!fam.empty()) return fam;
        }
    }
    return "sans-serif";
}

static std::string fc_match_font_file(const std::string &family, bool bold) {
    if (family.empty()) return "";
    FcInit();
    std::string pattern_str = family;
    if (bold) pattern_str += ":bold";
    FcPattern *pat = FcNameParse(reinterpret_cast<const FcChar8 *>(pattern_str.c_str()));
    if (!pat) return "";
    FcConfigSubstitute(nullptr, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult result = FcResultNoMatch;
    FcPattern *match = FcFontMatch(nullptr, pat, &result);
    std::string path;
    if (match) {
        FcChar8 *file = nullptr;
        if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch && file) {
            path = reinterpret_cast<const char *>(file);
        }
        FcPatternDestroy(match);
    }
    FcPatternDestroy(pat);
    return path;
}

static void load_fonts() {
    auto load_typeface_path = [](const std::string &path) -> sk_sp<SkTypeface> {
        if (path.empty()) return SkTypeface::MakeEmpty();
        sk_sp<SkData> data = SkData::MakeFromFileName(path.c_str());
        if (!data) return SkTypeface::MakeEmpty();
        sk_sp<SkData> arr[1] = {data};
        sk_sp<SkFontMgr> mgr = SkFontMgr_New_Custom_Data(SkSpan<sk_sp<SkData>>(arr, 1));
        if (mgr) {
            auto tf = mgr->makeFromData(data);
            if (tf) return tf;
        }
        return SkTypeface::MakeEmpty();
    };
    // Tipografías del sistema (fontconfig), respetando la fuente elegida en
    // Ajustes de Cutefish (~/.config/cutefish/services.conf [Appearance] Font).
    std::string family = system_font_family();
    std::string main_path = fc_match_font_file(family, false);
    if (main_path.empty() || !fs::exists(main_path)) main_path = fc_match_font_file("sans-serif", false);
    std::string bold_path = fc_match_font_file(family, true);
    if (bold_path.empty() || !fs::exists(bold_path)) bold_path = fc_match_font_file("sans-serif", true);
    if (main_path.empty() || !fs::exists(main_path)) main_path = ASO_FONT_MAIN;
    if (bold_path.empty() || !fs::exists(bold_path)) bold_path = ASO_FONT_TITLE;
    g_face_main = load_typeface_path(main_path);
    g_face_title = load_typeface_path(bold_path);
    if (!g_face_title) g_face_title = g_face_main;
}

static int run_ui(bool foreground) {
    g_daemon_mode = false;
    g_sock_path = make_ui_socket_path();
    if (!setup_socket_at(g_sock_path)) {
        std::fprintf(stderr, "buscar-e-instalar: no se pudo abrir %s\n", g_sock_path.c_str());
        return 1;
    }
    load_fonts();
    load_catalog();
    load_pinned();
    load_history();
    scan_apps();
    launcher_show();
    if (!g_ui.visible) {
        close(g_sock_fd);
        g_sock_fd = -1;
        unlink(g_sock_path.c_str());
        return 0;
    }

    while (!g_quit.load()) {
        struct pollfd pfd { g_sock_fd, POLLIN, 0 };
        poll(&pfd, 1, 8);
        if (drain_socket_events()) {
            if (g_quit.load()) break;
            toggle_launcher();
        }
        if (g_quit.load()) break;

        // Tareas de hilos.
        {
            std::vector<std::function<void()>> local;
            {
                std::lock_guard<std::mutex> lk(g_task_mtx);
                local.swap(g_tasks);
            }
            for (auto &fn : local) fn();
        }

        if (g_ui.visible) {
            int fv = g_files_version.load();
            if (fv != g_seen_files_version) {
                g_seen_files_version = fv;
                refresh_results();
            }
            if (!g_ui.status.empty() &&
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - g_ui.status_time).count() > 6) {
                g_ui.status.clear();
                mark_dirty();
            }
        }

        if (!g_ui.visible) break;
        if (!g_ren || !g_win) continue;

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                launcher_hide();
            } else if (ev.type == SDL_KEYDOWN) {
                SDL_Keymod mod = static_cast<SDL_Keymod>(ev.key.keysym.mod);
                handle_key(ev.key.keysym.sym, (mod & KMOD_CTRL) != 0, (mod & KMOD_ALT) != 0, (mod & KMOD_GUI) != 0);
                mark_dirty();
            } else if (ev.type == SDL_TEXTINPUT) {
                handle_text(ev.text.text);
                mark_dirty();
            } else if (ev.type == SDL_MOUSEMOTION) {
                int ow = 0, oh = 0;
                SDL_GetRendererOutputSize(g_ren, &ow, &oh);
                float scale = static_cast<float>(std::max(1, oh)) / 800.0f;
                fill_hover(static_cast<float>(ev.motion.x) / scale, static_cast<float>(ev.motion.y) / scale);
            } else if (ev.type == SDL_MOUSEBUTTONDOWN) {
                int ow = 0, oh = 0;
                SDL_GetRendererOutputSize(g_ren, &ow, &oh);
                float scale = static_cast<float>(std::max(1, oh)) / 800.0f;
                if (ev.button.button == SDL_BUTTON_LEFT) {
                    click_at(static_cast<float>(ev.button.x) / scale, static_cast<float>(ev.button.y) / scale);
                } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                    right_click_at(static_cast<float>(ev.button.x) / scale, static_cast<float>(ev.button.y) / scale);
                }
            } else if (ev.type == SDL_MOUSEWHEEL) {
                if (g_ui.ctx_open) continue;
                if (ev.wheel.y > 0) grid_move(0, -1);
                else if (ev.wheel.y < 0) grid_move(0, 1);
            }
        }
        if (!g_ui.visible || !g_ren) break;

        auto now = std::chrono::steady_clock::now();
        static auto last_blink = now;
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_blink).count() > 450) {
            last_blink = now;
            mark_dirty();
        }
        if (!g_dirty.exchange(false)) continue;

        int ow = 0, oh = 0;
        if (SDL_GetRendererOutputSize(g_ren, &ow, &oh) != 0 || ow <= 0 || oh <= 0) SDL_GetWindowSize(g_win, &ow, &oh);
        if (ow <= 0 || oh <= 0) { ow = 1280; oh = 800; }
        if (ow != g_tex_w || oh != g_tex_h) {
            if (g_tex) SDL_DestroyTexture(g_tex);
            g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, ow, oh);
            g_tex_w = ow;
            g_tex_h = oh;
            g_pixels.assign(static_cast<size_t>(ow) * static_cast<size_t>(oh), 0);
        }
        if (!g_tex) continue;
        std::fill(g_pixels.begin(), g_pixels.end(), 0u);
        g_hits.clear();
        float scale = static_cast<float>(oh) / 800.0f;
        float Wl = static_cast<float>(ow) / scale;
        auto canvas = SkCanvas::MakeRasterDirectN32(ow, oh, reinterpret_cast<SkPMColor *>(g_pixels.data()),
                                                    static_cast<size_t>(ow) * 4);
        if (canvas) {
            canvas->clear(COL_FONDO);
            canvas->save();
            canvas->scale(scale, scale);
            draw_ui(canvas.get(), Wl, 800.0f);
            canvas->restore();
        }
        SDL_UpdateTexture(g_tex, nullptr, g_pixels.data(), ow * 4);
        SDL_RenderClear(g_ren);
        SDL_RenderCopy(g_ren, g_tex, nullptr, nullptr);
        SDL_RenderPresent(g_ren);
    }

    if (g_ui.visible) launcher_hide();
    release_ui_resources();
    if (g_sock_fd >= 0) close(g_sock_fd);
    g_sock_fd = -1;
    unlink(g_sock_path.c_str());
    if (foreground) {
        // nada más: el proceso termina y libera todo
    }
    return 0;
}

int main(int argc, char **argv) {
    signal(SIGTERM, signal_handler);
    signal(SIGINT, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    g_home = fs::path(std::getenv("HOME") ? std::getenv("HOME") : "/tmp");
    g_sock_path = make_socket_path();

    bool daemon_mode = false;
    bool ui_mode = false;
    bool ensure_web = false;
    std::string open_web_id;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--daemon") == 0) daemon_mode = true;
        else if (std::strcmp(argv[i], "--ui") == 0) ui_mode = true;
        else if (std::strcmp(argv[i], "--ensure-web-apps") == 0) ensure_web = true;
        else if (std::strcmp(argv[i], "--open-web") == 0 && i + 1 < argc) open_web_id = argv[++i];
    }

    if (ensure_web) {
        load_catalog();
        ensure_all_web_apps();
        return 0;
    }
    if (!open_web_id.empty()) {
        load_catalog();
        return launch_web_by_id(open_web_id) ? 0 : 1;
    }
    if (daemon_mode) {
        return run_daemon();
    }
    if (ui_mode) {
        return run_ui(false);
    }
    // Lanzamiento normal (icono/launchpad): si el daemon está vivo, le pide
    // abrir/cerrar la UI; si no, abre la UI en primer plano.
    if (socket_try_notify(make_socket_path(), true)) return 0;
    return run_ui(true);
}
