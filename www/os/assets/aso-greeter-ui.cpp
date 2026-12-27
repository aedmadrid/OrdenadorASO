// aso-greeter-ui — interfaz nativa del greeter de ASOLinux.
// Renderizado con Skia (CPU) y ventana/eventos con SDL2 dentro de cage.
// Tipografía y paleta de la AEDM: Schibsted Grotesk (MainFont) + Stick No Bills (TitleFont).

#include <SDL.h>

#include <core/SkCanvas.h>
#include <core/SkColor.h>
#include <core/SkData.h>
#include <core/SkFont.h>
#include <core/SkImage.h>
#include <core/SkFontMgr.h>
#include <core/SkPaint.h>
#include <core/SkSamplingOptions.h>
#include <core/SkSpan.h>
#include <ports/SkFontMgr_data.h>
#include <core/SkRRect.h>
#include <core/SkRect.h>
#include <core/SkSurface.h>
#include <core/SkTextBlob.h>
#include <core/SkTypeface.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef ASO_FONT_MAIN
#define ASO_FONT_MAIN "/run/current-system/sw/share/fonts/truetype/DejaVuSans.ttf"
#endif
#ifndef ASO_FONT_TITLE
#define ASO_FONT_TITLE "/run/current-system/sw/share/fonts/truetype/DejaVuSans-Bold.ttf"
#endif

using json = nlohmann::json;

// Paleta AEDM.
static const SkColor COL_VERDE = SkColorSetRGB(0x36, 0xe4, 0x52);
static const SkColor COL_AZUL = SkColorSetRGB(0x3c, 0xad, 0xff);
static const SkColor COL_ROJO = SkColorSetRGB(0xfe, 0x3d, 0x46);
static const SkColor COL_NEGRO = SkColorSetRGB(0x04, 0x04, 0x06);
static const SkColor COL_BLANCO = SkColorSetRGB(0xfd, 0xfd, 0xfd);
static const SkColor COL_GRIS1 = SkColorSetRGB(0xf7, 0xf7, 0xf7);
static const SkColor COL_GRIS2 = SkColorSetRGB(0xe5, 0xe5, 0xe5);
static const SkColor COL_GRIS3 = SkColorSetRGB(0xaf, 0xaf, 0xaf);
static const SkColor COL_GRIS4 = SkColorSetRGB(0x77, 0x77, 0x77);
static const SkColor COL_GRIS5 = SkColorSetRGB(0x4b, 0x4b, 0x4b);

struct WifiNet {
    std::string ssid;
    int signal = 0;
    std::string security;
    bool connected = false;
};

struct BtDev {
    std::string mac;
    std::string name;
};

struct NetState {
    bool wifi_available = false;
    bool wifi_connected = false;
    bool ethernet = false;
    std::string ssid;
    bool bt_available = false;
    bool bt_powered = false;
};

struct StatusState {
    std::string phase = "starting";
    std::vector<std::string> qr;
    std::string error;
    std::string approved_name;
    std::string approved_avatar;
    std::string stage;
    std::string error_code;
    NetState net;
};

enum class Mode {
    MAIN,
    WIFI_PANEL,
    WIFI_PASSWORD,
    ROOT_PASSWORD,
    ROOT_MENU,
    SHUTDOWN_CONFIRM,
};

enum RowType {
    ROW_WIFI = 0,
    ROW_REFRESH,
    ROW_HEADER,
    ROW_NOTE,
    ROW_BT_SCAN,
    ROW_BT_DEV,
};

struct PanelRow {
    int type = ROW_NOTE;
    int index = -1;
    std::string label;
    std::string sub;
};

struct Hit {
    float x = 0, y = 0, w = 0, h = 0;
    std::string action;
};

struct UI {
    Mode mode = Mode::MAIN;
    StatusState st;

    // Panel de red.
    std::vector<WifiNet> networks;
    std::vector<BtDev> bt_devices;
    std::vector<PanelRow> rows;
    int panel_sel = 0;
    float panel_scroll = 0.0f;
    bool panel_ensure_visible = true;
    bool wifi_scanning = false;
    bool bt_scanning = false;
    bool bt_scanned = false;
    bool bt_pairing = false;
    bool bt_busy = false;
    std::string wifi_error;
    std::string bt_error;
    std::string panel_message;
    std::string panel_message_kind; // "ok" | "error"

    // Modal contraseña Wi-Fi.
    std::string wifi_ssid;
    std::string wifi_pw;
    std::string wifi_pw_error;
    bool wifi_connecting = false;

    // Modal root.
    std::string root_pw;
    std::string root_error;
    std::string root_token;
    bool root_busy = false;
    bool root_starting = false;
    int root_sel = 0; // 0 GUI, 1 TTY, 2 Cancelar

    // Secuencia secreta y foco de la statusbar.
    int seq_count = 0;
    std::chrono::steady_clock::time_point seq_last{};
    bool wifi_focus = false;
    std::string hover_action;

    // Acceso de invitado oculto: escribir «invitado».
    bool guest_starting = false;

    // Apagado oculto: escribir «apagar» + Enter en el greeter.
    std::string power_buf;
    std::chrono::steady_clock::time_point power_last{};
    int power_sel = 0; // 0 Apagar, 1 Cancelar
    bool power_starting = false;
    std::string power_error;
    bool power_reboot = false; // oculto: «reiniciar» + Enter

    // Último estado de red conocido por los jobs.
    NetState net;
};

static UI g_ui;
static std::atomic<bool> g_quit{false};
static std::atomic<bool> g_dirty{true};
static std::chrono::steady_clock::time_point g_clock{};
static sk_sp<SkImage> g_avatar_img;
static std::string g_avatar_path_loaded;
static std::chrono::steady_clock::time_point g_flip_start{};
static bool g_flip_active = false;

static sk_sp<SkTypeface> g_face_main;
static sk_sp<SkTypeface> g_face_title;

static std::mutex g_task_mtx;
static std::vector<std::function<void()>> g_tasks;

static std::vector<Hit> g_hits;
static std::string g_socket_path;

static void mark_dirty() { g_dirty.store(true); }

static void post_task(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(g_task_mtx);
    g_tasks.push_back(std::move(fn));
    g_dirty.store(true);
}

static json send_cmd(const json &req, int timeout_sec) {
    json out;
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return out;
    struct timeval tv{};
    tv.tv_sec = timeout_sec;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_socket_path.c_str());
    if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return out;
    }
    std::string data = req.dump();
    data.push_back('\n');
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
    std::string resp;
    char buf[65536];
    while (resp.find('\n') == std::string::npos) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
        if (resp.size() > 4 * 1024 * 1024) break;
    }
    ::close(fd);
    size_t pos = resp.find('\n');
    if (pos != std::string::npos) resp.resize(pos);
    if (resp.empty()) return out;
    try {
        out = json::parse(resp);
    } catch (...) {
        out = json();
    }
    return out;
}

static void async_cmd(const json &req, int timeout_sec, std::function<void(const json &)> cb) {
    std::thread([req, timeout_sec, cb]() mutable {
        json res = send_cmd(req, timeout_sec);
        post_task([cb, res]() mutable { cb(res); });
    }).detach();
}

// ── Texto y dibujo ──────────────────────────────────────────────────────────

struct TextStyle {
    float size = 16.0f;
    SkColor color = COL_NEGRO;
    bool title = false;
    int align = 0; // 0 izq, 1 centro, 2 der
    float max_w = 0.0f;
    bool bold = false;
};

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
        // quitar un codepoint UTF-8 por el final
        size_t i = s.size();
        do {
            --i;
        } while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80);
        s.erase(i);
        if (measure_text(s + ell, size, title) <= max_w) return s + ell;
    }
    return ell;
}

static float draw_text(SkCanvas *c, const std::string &text, float x, float y, const TextStyle &ts) {
    if (text.empty()) return 0.0f;
    std::string shown = ts.max_w > 0.0f ? elide_text(text, ts.size, ts.title, ts.max_w) : text;
    SkFont f = make_font(ts.size, ts.title);
    SkPaint p;
    p.setAntiAlias(true);
    p.setColor(ts.color);
    float w = f.measureText(shown.c_str(), shown.size(), SkTextEncoding::kUTF8);
    float px = x;
    if (ts.align == 1) px = x - w / 2.0f;
    else if (ts.align == 2) px = x - w;
    auto blob = SkTextBlob::MakeFromString(shown.c_str(), f);
    if (blob) {
        c->drawTextBlob(blob, px, y, p);
        if (ts.bold) c->drawTextBlob(blob, px + 0.45f, y, p);
    }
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

static void draw_shadow_card(SkCanvas *c, float x, float y, float w, float h, float r, SkColor fill) {
    fill_round(c, x, y + 6.0f, w, h, r, SkColorSetARGB(18, 0, 0, 0));
    fill_round(c, x, y + 3.0f, w, h, r, SkColorSetARGB(22, 0, 0, 0));
    fill_round(c, x, y, w, h, r, fill);
}

static void draw_wifi_icon(SkCanvas *c, float x, float y, float s, SkColor color, bool active) {
    SkPaint p;
    p.setAntiAlias(true);
    p.setColor(color);
    p.setStyle(SkPaint::kStroke_Style);
    p.setStrokeWidth(1.8f * s);
    p.setStrokeCap(SkPaint::kRound_Cap);
    float cx = x + 9.0f * s;
    float cy = y + 14.0f * s;
    const float radii[3] = {4.6f, 8.2f, 11.8f};
    for (float r : radii) {
        c->drawArc(SkRect::MakeXYWH(cx - r * s, cy - r * s, 2.0f * r * s, 2.0f * r * s), 225.0f, 90.0f, false, p);
    }
    p.setStyle(SkPaint::kFill_Style);
    if (active) p.setColor(color);
    c->drawCircle(cx, cy + 0.6f * s, 1.9f * s, p);
}

static void draw_lock_icon(SkCanvas *c, float x, float y, float s, SkColor color) {
    SkPaint p;
    p.setAntiAlias(true);
    p.setColor(color);
    p.setStyle(SkPaint::kStroke_Style);
    p.setStrokeWidth(1.4f * s);
    c->drawArc(SkRect::MakeXYWH(x + 2.0f * s, y, 8.0f * s, 9.0f * s), 180.0f, 180.0f, false, p);
    p.setStyle(SkPaint::kFill_Style);
    c->drawRoundRect(SkRect::MakeXYWH(x, y + 4.0f * s, 12.0f * s, 9.0f * s), 2.0f * s, 2.0f * s, p);
}

static void draw_signal_bars(SkCanvas *c, float x, float y, int signal, SkColor color) {
    int active = std::max(1, std::min(4, static_cast<int>(std::ceil(signal / 25.0))));
    for (int i = 0; i < 4; ++i) {
        float bh = 4.0f + i * 3.0f;
        SkPaint p;
        p.setAntiAlias(true);
        p.setColor(i < active ? color : COL_GRIS3);
        c->drawRoundRect(SkRect::MakeXYWH(x + i * 4.5f, y + (14.0f - bh), 2.8f, bh), 0.8f, 0.8f, p);
    }
}

static void draw_bullets(SkCanvas *c, const std::string &pw, float x, float y, float size) {
    // Un punto por carácter (codepoint UTF-8).
    size_t i = 0;
    int count = 0;
    while (i < pw.size()) {
        ++count;
        ++i;
        while (i < pw.size() && (static_cast<unsigned char>(pw[i]) & 0xC0) == 0x80) ++i;
    }
    SkPaint p;
    p.setAntiAlias(true);
    p.setColor(COL_NEGRO);
    for (int k = 0; k < count; ++k) {
        c->drawCircle(x + 5.0f + k * 11.0f, y - size * 0.32f, 2.4f, p);
    }
    float caret_x = x + 5.0f + count * 11.0f + 2.0f;
    p.setColor(COL_VERDE);
    c->drawRect(SkRect::MakeXYWH(caret_x, y - size * 0.85f, 1.6f, size), p);
}

static void remove_last_utf8(std::string &s) {
    if (s.empty()) return;
    size_t i = s.size();
    do {
        --i;
    } while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80);
    s.erase(i);
}

static void add_hit(float x, float y, float w, float h, const std::string &action) {
    g_hits.push_back(Hit{x, y, w, h, action});
}

static std::string spanish_clock() {
    static const char *wdays[] = {"dom", "lun", "mar", "mié", "jue", "vie", "sáb"};
    static const char *months[] = {"ene", "feb", "mar", "abr", "may", "jun",
                                   "jul", "ago", "sep", "oct", "nov", "dic"};
    std::time_t t = std::time(nullptr);
    struct tm tmv{};
    localtime_r(&t, &tmv);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s %d %s %02d:%02d", wdays[tmv.tm_wday % 7], tmv.tm_mday,
                  months[tmv.tm_mon % 12], tmv.tm_hour, tmv.tm_min);
    return std::string(buf);
}

// ── Lógica de la UI ──────────────────────────────────────────────────────────

static bool row_selectable(int type) {
    return type == ROW_WIFI || type == ROW_REFRESH || type == ROW_BT_SCAN || type == ROW_BT_DEV;
}

static void rebuild_rows() {
    auto &u = g_ui;
    u.rows.clear();
    if (u.wifi_scanning && u.networks.empty()) {
        u.rows.push_back(PanelRow{ROW_NOTE, -1, "Buscando redes…", ""});
    }
    for (size_t i = 0; i < u.networks.size(); ++i) {
        const auto &n = u.networks[i];
        std::string sub = n.connected ? "Conectado" : "";
        u.rows.push_back(PanelRow{ROW_WIFI, static_cast<int>(i), n.ssid, sub});
    }
    if (!u.wifi_error.empty()) {
        u.rows.push_back(PanelRow{ROW_NOTE, -1, u.wifi_error, ""});
    }
    if (!u.wifi_scanning && u.networks.empty() && u.wifi_error.empty()) {
        u.rows.push_back(PanelRow{ROW_NOTE, -1, "No se encontraron redes", ""});
    }
    u.rows.push_back(PanelRow{ROW_REFRESH, -1, "Actualizar redes", ""});

    u.rows.push_back(PanelRow{ROW_HEADER, -1, "Bluetooth", ""});
    if (!u.net.bt_available) {
        u.rows.push_back(PanelRow{ROW_NOTE, -1, "No se encontró adaptador Bluetooth", ""});
    } else if (!u.bt_pairing) {
        u.rows.push_back(PanelRow{ROW_BT_SCAN, -1, "Emparejar dispositivo Bluetooth", ""});
    } else {
        if (u.bt_scanning) {
            u.rows.push_back(PanelRow{ROW_NOTE, -1, "Buscando dispositivos en emparejamiento…", ""});
        }
        for (size_t i = 0; i < u.bt_devices.size(); ++i) {
            const auto &d = u.bt_devices[i];
            u.rows.push_back(PanelRow{ROW_BT_DEV, static_cast<int>(i), d.name, d.mac});
        }
        if (!u.bt_scanning) {
            u.rows.push_back(PanelRow{ROW_BT_SCAN, -1, "Buscar de nuevo", ""});
        }
        if (u.bt_scanned && u.bt_devices.empty() && !u.bt_scanning) {
            u.rows.push_back(PanelRow{ROW_NOTE, -1, "Sin dispositivos encontrados", ""});
        }
    }
    if (!u.bt_error.empty()) {
        u.rows.push_back(PanelRow{ROW_NOTE, -1, u.bt_error, ""});
    }
    if (u.rows.empty()) {
        u.panel_sel = 0;
    } else {
        if (u.panel_sel < 0) u.panel_sel = 0;
        if (u.panel_sel >= static_cast<int>(u.rows.size())) u.panel_sel = static_cast<int>(u.rows.size()) - 1;
        if (!row_selectable(u.rows[static_cast<size_t>(u.panel_sel)].type)) {
            for (int d : {1, -1}) {
                for (size_t k = 0; k < u.rows.size(); ++k) {
                    size_t idx = static_cast<size_t>((static_cast<int>(u.panel_sel) + d * static_cast<int>(k) + static_cast<int>(u.rows.size()) * 4) % static_cast<int>(u.rows.size()));
                    if (row_selectable(u.rows[idx].type)) {
                        u.panel_sel = static_cast<int>(idx);
                        u.panel_ensure_visible = true;
                        return;
                    }
                }
            }
        }
    }
    u.panel_ensure_visible = true;
}

static void move_panel_selection(int dir) {
    auto &u = g_ui;
    if (u.rows.empty()) return;
    int n = static_cast<int>(u.rows.size());
    int idx = u.panel_sel;
    for (int k = 0; k < n; ++k) {
        idx = (idx + dir + n) % n;
        if (row_selectable(u.rows[static_cast<size_t>(idx)].type)) {
            u.panel_sel = idx;
            u.panel_ensure_visible = true;
            return;
        }
    }
}

static void start_wifi_scan() {
    auto &u = g_ui;
    u.wifi_scanning = true;
    u.wifi_error.clear();
    u.panel_message.clear();
    rebuild_rows();
    async_cmd(json{{"cmd", "wifi_scan"}}, 40, [](const json &res) {
        auto &u = g_ui;
        u.wifi_scanning = false;
        u.networks.clear();
        if (res.value("ok", false)) {
            if (res.contains("networks") && res["networks"].is_array()) {
                for (const auto &n : res["networks"]) {
                    WifiNet net;
                    net.ssid = n.value("ssid", std::string());
                    net.signal = n.value("signal", 0);
                    net.security = n.value("security", std::string());
                    net.connected = n.value("connected", false);
                    if (!net.ssid.empty()) u.networks.push_back(net);
                }
            }
            u.wifi_error.clear();
        } else {
            u.wifi_error = res.value("error", std::string("No se pudieron escanear redes"));
        }
        rebuild_rows();
    });
}

static void start_bt_scan() {
    auto &u = g_ui;
    u.bt_pairing = true;
    u.bt_scanning = true;
    u.bt_scanned = true;
    u.bt_devices.clear();
    u.bt_error.clear();
    u.panel_message.clear();
    rebuild_rows();
    async_cmd(json{{"cmd", "bt_scan"}}, 40, [](const json &res) {
        auto &u = g_ui;
        u.bt_scanning = false;
        u.bt_devices.clear();
        if (res.value("ok", false)) {
            if (res.contains("devices") && res["devices"].is_array()) {
                for (const auto &d : res["devices"]) {
                    BtDev dev;
                    dev.mac = d.value("mac", std::string());
                    dev.name = d.value("name", std::string());
                    if (!dev.mac.empty()) u.bt_devices.push_back(dev);
                }
            }
        } else {
            u.bt_error = res.value("error", std::string("No se pudo escanear Bluetooth"));
        }
        rebuild_rows();
    });
}

static void start_bt_pair(const BtDev &dev) {
    auto &u = g_ui;
    u.bt_busy = true;
    u.bt_error.clear();
    u.panel_message = "Emparejando " + dev.name + "…";
    u.panel_message_kind = "info";
    rebuild_rows();
    async_cmd(json{{"cmd", "bt_pair"}, {"mac", dev.mac}}, 50, [dev](const json &res) {
        auto &u = g_ui;
        u.bt_busy = false;
        if (res.value("ok", false)) {
            u.panel_message = "Emparejado: " + dev.name;
            u.panel_message_kind = "ok";
            u.bt_error.clear();
        } else {
            u.bt_error = res.value("error", std::string("No se pudo emparejar"));
            u.panel_message.clear();
        }
        rebuild_rows();
    });
}

static void start_wifi_connect(const std::string &ssid, const std::string &password, bool from_modal) {
    auto &u = g_ui;
    if (from_modal) {
        u.wifi_connecting = true;
        u.wifi_pw_error.clear();
    } else {
        u.panel_message = "Conectando a " + ssid + "…";
        u.panel_message_kind = "info";
        u.wifi_error.clear();
    }
    rebuild_rows();
    async_cmd(json{{"cmd", "wifi_connect"}, {"ssid", ssid}, {"password", password}}, 80,
              [ssid, from_modal](const json &res) {
                  auto &u = g_ui;
                  if (from_modal) {
                      u.wifi_connecting = false;
                      if (res.value("ok", false)) {
                          u.mode = Mode::WIFI_PANEL;
                          u.panel_message = "Conectado a " + ssid;
                          u.panel_message_kind = "ok";
                          u.wifi_error.clear();
                          rebuild_rows();
                      } else {
                          u.wifi_pw_error = res.value("error", std::string("No se pudo conectar"));
                      }
                  } else {
                      if (res.value("ok", false)) {
                          u.panel_message = "Conectado a " + ssid;
                          u.panel_message_kind = "ok";
                          u.wifi_error.clear();
                      } else {
                          u.panel_message.clear();
                          u.wifi_error = res.value("error", std::string("No se pudo conectar"));
                      }
                      rebuild_rows();
                  }
              });
}

static void open_wifi_panel() {
    auto &u = g_ui;
    u.mode = Mode::WIFI_PANEL;
    u.wifi_focus = true;
    u.panel_sel = 0;
    u.panel_message.clear();
    u.panel_message_kind.clear();
    u.wifi_error.clear();
    u.bt_error.clear();
    u.bt_pairing = false;
    u.bt_scanning = false;
    u.bt_scanned = false;
    u.bt_busy = false;
    u.bt_devices.clear();
    u.wifi_scanning = true;
    u.panel_scroll = 0.0f;
    u.panel_ensure_visible = true;
    rebuild_rows();
    start_wifi_scan();
}

static void close_wifi_panel() {
    g_ui.mode = Mode::MAIN;
    g_ui.bt_pairing = false;
    g_ui.bt_devices.clear();
    g_ui.bt_scanned = false;
    g_ui.bt_scanning = false;
}

static void open_root_password() {
    auto &u = g_ui;
    u.mode = Mode::ROOT_PASSWORD;
    u.root_pw.clear();
    u.root_error.clear();
    u.root_token.clear();
    u.root_busy = false;
    u.root_starting = false;
}

static void submit_root_password() {
    auto &u = g_ui;
    if (u.root_busy) return;
    if (u.root_pw.empty()) {
        u.root_error = "Introduce la contraseña de root";
        return;
    }
    u.root_busy = true;
    u.root_error.clear();
    std::string pw = u.root_pw;
    async_cmd(json{{"cmd", "root_auth"}, {"password", pw}}, 15, [](const json &res) {
        auto &u = g_ui;
        u.root_busy = false;
        if (res.value("ok", false)) {
            u.root_token = res.value("token", std::string());
            u.root_error.clear();
            u.root_sel = 0;
            u.mode = Mode::ROOT_MENU;
        } else {
            u.root_error = res.value("error", std::string("Contraseña incorrecta"));
        }
    });
}

static void start_root_session(int choice) {
    auto &u = g_ui;
    if (choice == 2) {
        u.mode = Mode::MAIN;
        return;
    }
    if (u.root_starting) return;
    if (u.root_token.empty()) {
        u.root_error = "Sesión de emergencia caducada";
        u.mode = Mode::ROOT_PASSWORD;
        return;
    }
    u.root_starting = true;
    u.root_error.clear();
    const char *mode = choice == 0 ? "gui" : "tty";
    async_cmd(json{{"cmd", "root_start"}, {"token", u.root_token}, {"mode", mode}}, 25,
              [](const json &res) {
                  auto &u = g_ui;
                  if (!res.value("ok", false)) {
                      u.root_starting = false;
                      u.root_error = res.value("error", std::string("No se pudo iniciar la sesión root"));
                  }
              });
}

static void activate_panel_row(int idx) {
    auto &u = g_ui;
    if (idx < 0 || idx >= static_cast<int>(u.rows.size())) return;
    const PanelRow &row = u.rows[static_cast<size_t>(idx)];
    if (row.type == ROW_WIFI) {
        if (row.index < 0 || row.index >= static_cast<int>(u.networks.size())) return;
        const WifiNet &net = u.networks[static_cast<size_t>(row.index)];
        if (!net.security.empty()) {
            u.mode = Mode::WIFI_PASSWORD;
            u.wifi_ssid = net.ssid;
            u.wifi_pw.clear();
            u.wifi_pw_error.clear();
            u.wifi_connecting = false;
        } else {
            start_wifi_connect(net.ssid, "", false);
        }
    } else if (row.type == ROW_REFRESH) {
        start_wifi_scan();
    } else if (row.type == ROW_BT_SCAN) {
        start_bt_scan();
    } else if (row.type == ROW_BT_DEV) {
        if (row.index >= 0 && row.index < static_cast<int>(u.bt_devices.size())) {
            start_bt_pair(u.bt_devices[static_cast<size_t>(row.index)]);
        }
    }
}

static void apply_state(const json &res) {
    auto &u = g_ui;
    const std::string old_phase = u.st.phase;
    const std::string new_phase = res.value("phase", std::string("starting"));
    u.st.phase = new_phase;
    u.st.error = res.value("error", std::string());
    u.st.stage = res.value("stage", std::string());
    u.st.error_code = res.value("error_code", std::string());
    u.st.qr.clear();
    if (res.contains("qr_matrix") && res["qr_matrix"].is_array()) {
        for (const auto &r : res["qr_matrix"]) {
            if (r.is_string()) u.st.qr.push_back(r.get<std::string>());
        }
    }
    u.st.approved_name.clear();
    u.st.approved_avatar.clear();
    if (res.contains("approved_user") && res["approved_user"].is_object()) {
        u.st.approved_name = res["approved_user"].value("name", std::string());
        u.st.approved_avatar = res["approved_user"].value("avatar", std::string());
    }
    if (u.st.approved_avatar != g_avatar_path_loaded) {
        g_avatar_path_loaded = u.st.approved_avatar;
        g_avatar_img.reset();
        if (!g_avatar_path_loaded.empty()) {
            sk_sp<SkData> data = SkData::MakeFromFileName(g_avatar_path_loaded.c_str());
            if (data) g_avatar_img = SkImages::DeferredFromEncodedData(data);
        }
    }
    if (new_phase == "starting" || new_phase == "waiting") {
        g_avatar_path_loaded.clear();
        // Conservar la imagen solo mientras dura la sesión que se inicia.
        if (new_phase == "starting") g_avatar_img.reset();
    }
    if (new_phase == "starting_session" && old_phase != "starting_session") {
        g_flip_start = std::chrono::steady_clock::now();
        g_flip_active = true;
    } else if (new_phase != "starting_session") {
        g_flip_active = false;
    }
    if (res.contains("net") && res["net"].is_object()) {
        const auto &n = res["net"];
        NetState ns;
        if (n.contains("wifi") && n["wifi"].is_object()) {
            const auto &w = n["wifi"];
            ns.wifi_available = w.value("available", false);
            ns.wifi_connected = w.value("connected", false);
            ns.ssid = w.value("ssid", std::string());
            ns.ethernet = w.value("ethernet", false);
        }
        if (n.contains("bluetooth") && n["bluetooth"].is_object()) {
            const auto &b = n["bluetooth"];
            ns.bt_available = b.value("available", false);
            ns.bt_powered = b.value("powered", false);
        }
        u.st.net = ns;
        if (ns.bt_available != u.net.bt_available) {
            u.net = ns;
            if (u.mode == Mode::WIFI_PANEL) rebuild_rows();
        } else {
            u.net = ns;
        }
    }
}
static void open_shutdown_confirm(bool reboot = false) {
    auto &u = g_ui;
    u.mode = Mode::SHUTDOWN_CONFIRM;
    u.power_reboot = reboot;
    u.power_sel = 0;
    u.power_starting = false;
    u.power_error.clear();
    u.power_buf.clear();
}

static void confirm_shutdown() {
    auto &u = g_ui;
    if (u.power_starting) return;
    u.power_starting = true;
    u.power_error.clear();
    std::string cmd = u.power_reboot ? "restart" : "poweroff";
    async_cmd(json{{"cmd", cmd}}, 8, [](const json &res) {
        auto &st = g_ui;
        if (res.is_object() && res.value("ok", false)) {
            st.power_error.clear();
            // El sistema se apaga/reinicia en breve; mantenemos el modal.
        } else {
            st.power_starting = false;
            st.power_error = res.value("error", std::string(st.power_reboot ? "No se pudo reiniciar el ordenador"
                                                                             : "No se pudo apagar el ordenador"));
            mark_dirty();
        }
    });
    mark_dirty();
}

static void start_guest_session() {
    auto &u = g_ui;
    if (u.guest_starting) return;
    u.guest_starting = true;
    u.power_buf.clear();
    u.st.phase = "starting_session";
    u.st.approved_name = "Invitado";
    u.st.approved_avatar.clear();
    u.st.stage = "Preparando la sesión de invitado…";
    u.st.error.clear();
    g_avatar_path_loaded.clear();
    g_avatar_img.reset();
    g_flip_start = std::chrono::steady_clock::now();
    g_flip_active = true;
    mark_dirty();
    async_cmd(json{{"cmd", "guest_start"}}, 35, [](const json &res) {
        auto &st = g_ui;
        if (!res.is_object() || !res.value("ok", false)) {
            st.guest_starting = false;
            st.st.phase = "starting_session_error";
            st.st.error = res.is_object()
                                  ? res.value("error", std::string("No se pudo iniciar la sesión de invitado"))
                                  : std::string("No se pudo iniciar la sesión de invitado");
            mark_dirty();
        }
    });
}

static void do_action(const std::string &action) {
    auto &u = g_ui;
    if (action == "session_ok_new") {
        if (u.st.phase != "starting_session_error" || u.st.error_code != "data_unavailable") return;
        u.st.phase = "starting_session";
        u.st.error.clear();
        u.st.error_code.clear();
        u.st.stage = "Moviendo usuario…";
        g_flip_start = std::chrono::steady_clock::now();
        g_flip_active = true;
        mark_dirty();
        async_cmd(json{{"cmd", "session_new_account"}}, 8, [](const json &res) {
            auto &st = g_ui;
            if (!res.is_object() || !res.value("ok", false)) {
                st.st.phase = "starting_session_error";
                st.st.error = res.is_object()
                                  ? res.value("error", std::string("No se pudo crear la cuenta nueva"))
                                  : std::string("No se pudo crear la cuenta nueva");
                st.st.error_code.clear();
                mark_dirty();
            }
        });
        return;
    }
    if (action == "session_back") {
        u.st.phase = "starting";
        u.st.error.clear();
        u.st.error_code.clear();
        u.st.stage.clear();
        u.st.approved_name.clear();
        u.st.approved_avatar.clear();
        u.st.qr.clear();
        g_avatar_path_loaded.clear();
        g_avatar_img.reset();
        g_flip_active = false;
        u.guest_starting = false;
        u.mode = Mode::MAIN;
        mark_dirty();
        async_cmd(json{{"cmd", "session_reset"}}, 5, [](const json &res) {
            (void)res;
        });
        return;
    }
    if (action == "wifi_toggle") {
        if (u.mode == Mode::MAIN) open_wifi_panel();
        else if (u.mode == Mode::WIFI_PANEL) close_wifi_panel();
    } else if (action == "panel_close") {
        close_wifi_panel();
    } else if (action == "wifi_refresh") {
        start_wifi_scan();
    } else if (action.rfind("panel_row:", 0) == 0) {
        int idx = std::atoi(action.substr(10).c_str());
        u.panel_sel = idx;
        activate_panel_row(idx);
    } else if (action == "wifi_pw_submit") {
        if (u.mode == Mode::WIFI_PASSWORD && !u.wifi_connecting) {
            if (u.wifi_pw.empty()) {
                u.wifi_pw_error = "Introduce la contraseña de la red";
            } else {
                start_wifi_connect(u.wifi_ssid, u.wifi_pw, true);
            }
        }
    } else if (action == "wifi_pw_cancel") {
        if (!u.wifi_connecting) {
            u.mode = Mode::WIFI_PANEL;
            u.wifi_pw_error.clear();
        }
    } else if (action == "root_pw_submit") {
        submit_root_password();
    } else if (action == "root_pw_cancel") {
        if (!u.root_busy) u.mode = Mode::MAIN;
    } else if (action == "root_opt:0") {
        start_root_session(0);
    } else if (action == "root_opt:1") {
        start_root_session(1);
    } else if (action == "root_opt:2") {
        if (!u.root_starting) start_root_session(2);
    } else if (action == "shutdown_ok") {
        confirm_shutdown();
    } else if (action == "shutdown_cancel") {
        if (!u.power_starting) u.mode = Mode::MAIN;
    }
}

static bool is_modifier_key(SDL_Keycode sym) {
    switch (sym) {
        case SDLK_LSHIFT:
        case SDLK_RSHIFT:
        case SDLK_LCTRL:
        case SDLK_RCTRL:
        case SDLK_LALT:
        case SDLK_RALT:
        case SDLK_LGUI:
        case SDLK_RGUI:
        case SDLK_CAPSLOCK:
        case SDLK_NUMLOCKCLEAR:
            return true;
        default:
            return false;
    }
}

static void handle_key(SDL_Keycode sym, bool ctrl, bool alt, bool meta) {
    auto &u = g_ui;
    auto now = std::chrono::steady_clock::now();
    bool enter = (sym == SDLK_RETURN || sym == SDLK_KP_ENTER);

    if (u.mode == Mode::MAIN) {
        if (u.st.phase == "starting_session_error") {
            if (u.st.error_code == "data_unavailable") {
                if (enter) do_action("session_ok_new");
                else if (sym == SDLK_ESCAPE || sym == SDLK_BACKSPACE) do_action("session_back");
            } else if (sym == SDLK_ESCAPE || enter || sym == SDLK_BACKSPACE) {
                do_action("session_back");
            }
            return;
        }
        if (sym == SDLK_w && !ctrl && !alt && !meta) {
            u.power_buf.clear();
            open_wifi_panel();
            return;
        }
        if (sym == SDLK_a && !ctrl && !alt && !meta) {
            auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - u.seq_last).count();
            if (gap > 1800) u.seq_count = 0;
            if (u.seq_count < 8) ++u.seq_count;
            u.seq_last = now;
        }
        if (sym >= SDLK_a && sym <= SDLK_z && !ctrl && !alt && !meta) {
            auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - u.power_last).count();
            if (gap > 2500) u.power_buf.clear();
            u.power_buf.push_back(static_cast<char>('a' + (sym - SDLK_a)));
            if (u.power_buf.size() > 24) u.power_buf.erase(0, u.power_buf.size() - 24);
            u.power_last = now;
            if (sym != SDLK_a) u.seq_count = 0;
            if (u.power_buf.size() >= 8 &&
                u.power_buf.compare(u.power_buf.size() - 8, 8, "invitado") == 0) {
                start_guest_session();
            }
            return;
        }
        if (enter) {
            if (u.seq_count >= 8) {
                u.seq_count = 0;
                u.power_buf.clear();
                open_root_password();
                return;
            }
            if (u.power_buf == "apagar") {
                u.power_buf.clear();
                open_shutdown_confirm(false);
                return;
            }
            if (u.power_buf == "reiniciar") {
                u.power_buf.clear();
                open_shutdown_confirm(true);
                return;
            }
            if (u.power_buf == "invitado") {
                start_guest_session();
                return;
            }
            if (u.wifi_focus) open_wifi_panel();
            return;
        }
        if (!is_modifier_key(sym)) {
            u.seq_count = 0;
            u.power_buf.clear();
        }
        if (sym == SDLK_TAB) {
            u.wifi_focus = !u.wifi_focus;
            return;
        }
        if (sym == SDLK_w) {
            open_wifi_panel();
            return;
        }
        return;
    }

    if (u.mode == Mode::SHUTDOWN_CONFIRM) {
        if (sym == SDLK_ESCAPE) {
            if (!u.power_starting) u.mode = Mode::MAIN;
        } else if (sym == SDLK_LEFT || sym == SDLK_RIGHT || sym == SDLK_TAB || sym == SDLK_UP || sym == SDLK_DOWN) {
            if (!u.power_starting) u.power_sel = (u.power_sel + 1) % 2;
        } else if (enter) {
            if (u.power_sel == 0) confirm_shutdown();
            else if (!u.power_starting) u.mode = Mode::MAIN;
        }
        return;
    }

    if (u.mode == Mode::WIFI_PANEL) {
        if (sym == SDLK_ESCAPE) {
            close_wifi_panel();
        } else if (sym == SDLK_UP) {
            move_panel_selection(-1);
        } else if (sym == SDLK_DOWN || sym == SDLK_TAB) {
            move_panel_selection(1);
        } else if (sym == SDLK_PAGEUP) {
            for (int k = 0; k < 5; ++k) move_panel_selection(-1);
        } else if (sym == SDLK_PAGEDOWN) {
            for (int k = 0; k < 5; ++k) move_panel_selection(1);
        } else if (enter) {
            activate_panel_row(u.panel_sel);
        } else if (sym == SDLK_r) {
            start_wifi_scan();
            if (u.net.bt_available) start_bt_scan();
        } else if (sym == SDLK_b) {
            if (u.net.bt_available) start_bt_scan();
        }
        return;
    }

    if (u.mode == Mode::WIFI_PASSWORD) {
        if (sym == SDLK_ESCAPE) {
            do_action("wifi_pw_cancel");
        } else if (enter) {
            do_action("wifi_pw_submit");
        } else if (sym == SDLK_BACKSPACE) {
            if (!u.wifi_connecting) remove_last_utf8(u.wifi_pw);
        }
        return;
    }

    if (u.mode == Mode::ROOT_PASSWORD) {
        if (sym == SDLK_ESCAPE) {
            do_action("root_pw_cancel");
        } else if (enter) {
            submit_root_password();
        } else if (sym == SDLK_BACKSPACE) {
            if (!u.root_busy) remove_last_utf8(u.root_pw);
        }
        return;
    }

    if (u.mode == Mode::ROOT_MENU) {
        if (sym == SDLK_ESCAPE) {
            if (!u.root_starting) u.mode = Mode::MAIN;
        } else if (sym == SDLK_LEFT || sym == SDLK_UP) {
            u.root_sel = (u.root_sel + 2) % 3;
        } else if (sym == SDLK_RIGHT || sym == SDLK_DOWN || sym == SDLK_TAB) {
            u.root_sel = (u.root_sel + 1) % 3;
        } else if (enter) {
            start_root_session(u.root_sel);
        }
    }
}

static void handle_text(const char *text) {
    auto &u = g_ui;
    std::string t = text ? text : "";
    if (t.empty()) return;
    auto filter = [](std::string &dst, const std::string &src) {
        for (unsigned char ch : src) {
            if (ch >= 0x20 && ch != 0x7f) dst.push_back(static_cast<char>(ch));
        }
        if (dst.size() > 160) dst.resize(160);
    };
    if (u.mode == Mode::WIFI_PASSWORD && !u.wifi_connecting) {
        filter(u.wifi_pw, t);
        u.wifi_pw_error.clear();
    } else if (u.mode == Mode::ROOT_PASSWORD && !u.root_busy) {
        filter(u.root_pw, t);
        u.root_error.clear();
    }
}

// ── Dibujo de pantallas ──────────────────────────────────────────────────────

static void draw_statusbar(SkCanvas *c, float W) {
    auto &u = g_ui;
    const float H = 38.0f;
    SkPaint bg;
    bg.setColor(COL_GRIS1);
    c->drawRect(SkRect::MakeXYWH(0, 0, W, H), bg);
    SkPaint line;
    line.setColor(COL_GRIS2);
    c->drawRect(SkRect::MakeXYWH(0, H - 1.0f, W, 1.0f), line);
    // sombra suave inferior
    SkPaint sh;
    for (int i = 0; i < 4; ++i) {
        sh.setColor(SkColorSetARGB(10 - i * 2, 0, 0, 0));
        c->drawRect(SkRect::MakeXYWH(0, H + i, W, 1.0f), sh);
    }

    draw_text(c, "ASOLinux", 18.0f, 24.5f, TextStyle{16.0f, COL_NEGRO, false, 0, 0.0f, true});

    std::string clock = spanish_clock();
    float clock_w = measure_text(clock, 14.0f, false);
    draw_text(c, clock, W - 18.0f, 24.5f, TextStyle{14.0f, COL_NEGRO, false, 2});

    std::string label;
    bool active = false;
    SkColor dot_color = COL_GRIS3;
    if (u.st.net.wifi_connected) {
        label = u.st.net.ssid.empty() ? "Wi-Fi" : u.st.net.ssid;
        active = true;
        dot_color = COL_VERDE;
    } else if (u.st.net.ethernet) {
        label = "Ethernet";
        active = true;
        dot_color = COL_NEGRO;
    } else {
        label = "Wi-Fi";
        active = false;
        dot_color = COL_GRIS4;
    }
    float label_w = measure_text(label, 14.0f, false);
    float btn_w = 18.0f + 6.0f + std::min(label_w, 150.0f);
    float btn_x = W - 18.0f - clock_w - 18.0f - btn_w;
    bool hot = (u.mode == Mode::WIFI_PANEL) || (u.hover_action == "wifi_toggle" && u.mode == Mode::MAIN);
    if (hot) fill_round(c, btn_x - 6.0f, 5.0f, btn_w + 12.0f, 28.0f, 7.0f, COL_GRIS2);
    if (u.wifi_focus && u.mode == Mode::MAIN) {
        stroke_round(c, btn_x - 6.0f, 5.0f, btn_w + 12.0f, 28.0f, 7.0f, COL_VERDE, 1.6f);
    }
    draw_wifi_icon(c, btn_x, 9.0f, 1.0f, dot_color, active);
    draw_text(c, label, btn_x + 24.0f, 24.5f, TextStyle{14.0f, active ? COL_NEGRO : COL_GRIS5, false, 0, 150.0f});
    add_hit(btn_x - 6.0f, 4.0f, btn_w + 12.0f, 30.0f, "wifi_toggle");
}

static void draw_spinner(SkCanvas *c, float cx, float cy, float radius, float sw,
                         float angle, SkColor fg, SkColor bg) {
    SkPaint p;
    p.setAntiAlias(true);
    p.setStyle(SkPaint::kStroke_Style);
    p.setStrokeWidth(sw);
    p.setStrokeCap(SkPaint::kRound_Cap);
    p.setColor(bg);
    c->drawCircle(cx, cy, radius, p);
    p.setColor(fg);
    c->drawArc(SkRect::MakeXYWH(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f),
               angle, 100.0f, false, p);
}

static void draw_qr_card_content(SkCanvas *c, float card_x, float card_y, float card_size,
                                 const StatusState &st) {
    draw_shadow_card(c, card_x, card_y, card_size, card_size, 18.0f, SkColorSetRGB(0xff, 0xff, 0xff));
    stroke_round(c, card_x, card_y, card_size, card_size, 18.0f, COL_GRIS2, 1.0f);
    if (!st.qr.empty()) {
        const float cx = card_x + card_size / 2.0f;
        const int n = static_cast<int>(st.qr.size());
        const float qr_size = 288.0f;
        const float qx = card_x + (card_size - qr_size) / 2.0f;
        const float qy = card_y + (card_size - qr_size) / 2.0f;
        float mod = qr_size / static_cast<float>(std::max(1, n));
        SkPaint qp;
        qp.setAntiAlias(false);
        qp.setColor(COL_NEGRO);
        for (int r = 0; r < n; ++r) {
            const std::string &row = st.qr[static_cast<size_t>(r)];
            int m = static_cast<int>(row.size());
            if (m != n) mod = qr_size / static_cast<float>(std::max(1, m));
            for (int col = 0; col < m; ++col) {
                if (row[static_cast<size_t>(col)] == '1') {
                    c->drawRect(SkRect::MakeXYWH(qx + col * mod, qy + r * mod, mod + 0.35f, mod + 0.35f), qp);
                }
            }
        }
        (void)cx;
    } else {
        draw_text(c, "Preparando código QR…", card_x + card_size / 2.0f, card_y + card_size / 2.0f,
                  TextStyle{16.0f, COL_GRIS4, false, 1});
    }
}

static void draw_avatar_card(SkCanvas *c, float card_x, float card_y, float card_size,
                             const StatusState &st) {
    // La foto ocupa toda la tarjeta con las mismas esquinas redondeadas que el QR.
    draw_shadow_card(c, card_x, card_y, card_size, card_size, 18.0f, SkColorSetRGB(0xf2, 0xf2, 0xf2));
    if (g_avatar_img) {
        c->save();
        SkRRect rr = SkRRect::MakeRectXY(SkRect::MakeXYWH(card_x, card_y, card_size, card_size), 18.0f, 18.0f);
        c->clipRRect(rr, true);
        SkPaint p;
        p.setAntiAlias(true);
        c->drawImageRect(g_avatar_img, SkRect::MakeXYWH(card_x, card_y, card_size, card_size),
                         SkSamplingOptions(SkFilterMode::kLinear), &p);
        c->restore();
    } else {
        fill_round(c, card_x, card_y, card_size, card_size, 18.0f, SkColorSetRGB(0x2f, 0x7d, 0x4e));
        std::string initial = "ASO";
        if (!st.approved_name.empty()) {
            unsigned char ch = static_cast<unsigned char>(st.approved_name[0]);
            if (ch < 0x80) initial = st.approved_name.substr(0, 1);
        }
        draw_text(c, initial, card_x + card_size / 2.0f, card_y + card_size / 2.0f + 38.0f,
                  TextStyle{110.0f, COL_BLANCO, true, 1});
    }
    stroke_round(c, card_x, card_y, card_size, card_size, 18.0f, COL_GRIS2, 1.0f);
}

static void draw_main(SkCanvas *c, float W, float H) {
    auto &u = g_ui;
    const float cx = W / 2.0f;

    const bool starting = (u.st.phase == "starting_session");
    draw_text(c, "Ordenador de uso libre", cx, 152.0f,
              TextStyle{56.0f, COL_NEGRO, true, 1, W - 80.0f});
    const std::string subtitle = starting
        ? (u.st.approved_name.empty() ? "Preparando tu cuenta en este ordenador."
                                      : "Sesión de " + u.st.approved_name)
        : "Escanea este QR desde la ASO.app para iniciar sesión en este ordenador.";
    draw_text(c, subtitle, cx, 196.0f,
              TextStyle{18.0f, COL_GRIS5, false, 1, W - 80.0f});

    const float card_size = 320.0f;
    const float card_x = cx - card_size / 2.0f;
    const float card_y = 228.0f;

    if (starting) {
        float t = 1.0f;
        if (g_flip_active) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - g_flip_start)
                               .count();
            t = std::min(1.0f, std::max(0.0f, static_cast<float>(ms) / 700.0f));
        }
        const float angle = t * 3.14159265358979323846f;
        const float sx = std::max(0.02f, std::fabs(std::cos(angle)));
        const bool back = (t >= 0.5f);
        c->save();
        c->translate(cx, card_y + card_size / 2.0f);
        c->scale(sx, 1.0f);
        c->translate(-cx, -(card_y + card_size / 2.0f));
        if (!back) draw_qr_card_content(c, card_x, card_y, card_size, u.st);
        else draw_avatar_card(c, card_x, card_y, card_size, u.st);
        c->restore();

        const float secs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count() / 1000.0f;
        const float spin = std::fmod(secs * 300.0f, 360.0f);
        const std::string title = "Iniciando sesión";
        const float title_size = 28.0f;
        const float title_w = measure_text(title, title_size, false);
        const float sp_r = 11.0f;
        const float gap = 14.0f;
        const float group_w = sp_r * 2.0f + gap + title_w;
        const float gx = cx - group_w / 2.0f;
        draw_spinner(c, gx + sp_r, 581.0f, sp_r, 2.8f, spin, COL_VERDE, COL_GRIS2);
        draw_text(c, title, gx + sp_r * 2.0f + gap, 591.0f,
                  TextStyle{title_size, COL_NEGRO, false, 0, 0.0f, true});
        const std::string stage = u.st.stage.empty() ? "Preparando tu cuenta…" : u.st.stage;
        draw_text(c, stage, cx, 629.0f, TextStyle{15.5f, COL_GRIS4, false, 1, W - 100.0f});
        return;
    }
    if (u.st.phase == "starting_session_error") {
        const bool data_error = (u.st.error_code == "data_unavailable");
        fill_round(c, cx - 200.0f, 286.0f, 400.0f, 2.0f, 1.0f, COL_ROJO);
        if (data_error) {
            draw_text(c, "No se puede acceder a tus datos", cx, 354.0f,
                      TextStyle{24.0f, COL_NEGRO, false, 1, W - 120.0f, true});
            draw_text(c, "Se creará una cuenta nueva y se perderán los datos anteriores.", cx, 396.0f,
                      TextStyle{15.5f, COL_ROJO, false, 1, W - 140.0f});
            const float bw = 150.0f, bh = 44.0f, gap = 14.0f;
            const float by = 456.0f;
            const float ok_x = cx - bw - gap / 2.0f;
            const float cancel_x = cx + gap / 2.0f;
            const bool hover_ok = (u.hover_action == "session_ok_new");
            fill_round(c, ok_x, by, bw, bh, 9.0f,
                       hover_ok ? SkColorSetRGB(0x2b, 0xc9, 0x42) : COL_VERDE);
            draw_text(c, "OK", ok_x + bw / 2.0f, by + 28.0f,
                      TextStyle{17.0f, COL_NEGRO, false, 1, 0.0f, true});
            add_hit(ok_x, by, bw, bh, "session_ok_new");
            const bool hover_cancel = (u.hover_action == "session_back");
            fill_round(c, cancel_x, by, bw, bh, 9.0f,
                       hover_cancel ? SkColorSetRGB(0xea, 0xfc, 0xee) : COL_BLANCO);
            stroke_round(c, cancel_x, by, bw, bh, 9.0f, COL_GRIS2, 1.2f);
            draw_text(c, "Cancelar", cancel_x + bw / 2.0f, by + 28.0f,
                      TextStyle{17.0f, COL_NEGRO, false, 1});
            add_hit(cancel_x, by, bw, bh, "session_back");
            draw_text(c, "Enter: crear cuenta nueva  ·  Esc: cancelar", cx, by + 68.0f,
                      TextStyle{13.0f, COL_GRIS4, false, 1, W - 120.0f});
        } else {
            draw_text(c, "No se pudo iniciar la sesión", cx, 366.0f,
                      TextStyle{24.0f, COL_NEGRO, false, 1, W - 120.0f, true});
            draw_text(c, u.st.error.empty() ? "Inténtalo de nuevo." : u.st.error, cx, 402.0f,
                      TextStyle{16.0f, COL_ROJO, false, 1, W - 120.0f});
            // Botón para volver atrás y reintentar con el QR.
            const float bw = 170.0f, bh = 44.0f;
            const float bx = cx - bw / 2.0f, by = 456.0f;
            const bool hover = (u.hover_action == "session_back");
            fill_round(c, bx, by, bw, bh, 9.0f,
                       hover ? SkColorSetRGB(0x2b, 0xc9, 0x42) : COL_VERDE);
            draw_text(c, "Volver", cx, by + 28.0f,
                      TextStyle{17.0f, COL_NEGRO, false, 1, 0.0f, true});
            add_hit(bx, by, bw, bh, "session_back");
            draw_text(c, "Esc o Enter para volver al inicio de sesión", cx, by + 68.0f,
                      TextStyle{13.0f, COL_GRIS4, false, 1, W - 120.0f});
        }
        return;
    }

    // Tarjeta QR.
    draw_qr_card_content(c, card_x, card_y, card_size, u.st);

    std::string status;
    if (u.st.phase == "waiting") status = "Esperando confirmación en ASO.app…";
    else status = "Conectando con VerificASO…";
    draw_text(c, status, cx, 592.0f, TextStyle{16.0f, COL_GRIS5, false, 1, W - 100.0f});
    if (!u.st.error.empty()) {
        draw_text(c, u.st.error, cx, 622.0f, TextStyle{15.0f, COL_ROJO, false, 1, W - 100.0f});
    }
}

static float panel_padding() { return 16.0f; }

static float row_height(int type) {
    switch (type) {
        case ROW_WIFI:
            return 38.0f;
        case ROW_BT_DEV:
            return 42.0f;
        case ROW_HEADER:
            return 28.0f;
        case ROW_NOTE:
            return 28.0f;
        default:
            return 36.0f;
    }
}

static void draw_wifi_panel(SkCanvas *c, float W, float H) {
    auto &u = g_ui;
    const float pw = 372.0f;
    const float px = W - 18.0f - pw;
    const float py = 46.0f;
    float content_h = 0.0f;
    for (const auto &r : u.rows) content_h += row_height(r.type);
    const float msg_h = u.panel_message.empty() ? 0.0f : 24.0f;
    float panel_h = 88.0f + content_h + msg_h;
    const float max_panel_h = H - py - 14.0f;
    panel_h = std::min(panel_h, max_panel_h);
    const float rows_y0 = py + 62.0f + msg_h;
    const float rows_y1 = py + panel_h - 26.0f;
    const float visible_h = std::max(0.0f, rows_y1 - rows_y0);
    const float max_scroll = std::max(0.0f, content_h - visible_h);
    if (u.panel_ensure_visible && !u.rows.empty()) {
        float sel_top = 0.0f;
        float sel_bottom = 0.0f;
        for (size_t i = 0; i < u.rows.size(); ++i) {
            float rh = row_height(u.rows[i].type);
            if (static_cast<int>(i) == u.panel_sel) {
                sel_top = sel_top;
                sel_bottom = sel_top + rh;
                break;
            }
            sel_top += rh;
        }
        if (sel_top < u.panel_scroll) u.panel_scroll = sel_top;
        if (sel_bottom > u.panel_scroll + visible_h) u.panel_scroll = sel_bottom - visible_h;
        u.panel_ensure_visible = false;
    }
    u.panel_scroll = std::max(0.0f, std::min(u.panel_scroll, max_scroll));
    draw_shadow_card(c, px, py, pw, panel_h, 14.0f, COL_BLANCO);
    stroke_round(c, px, py, pw, panel_h, 14.0f, COL_GRIS2, 1.0f);

    const float pad = panel_padding();
    draw_text(c, "Red Wi-Fi", px + pad, py + 30.0f, TextStyle{18.0f, COL_NEGRO, false, 0, 0.0f, true});
    // botón cerrar
    float close_x = px + pw - pad - 22.0f;
    if (u.hover_action == "panel_close") fill_round(c, close_x - 3.0f, py + 10.0f, 28.0f, 28.0f, 6.0f, COL_GRIS2);
    SkPaint xp;
    xp.setAntiAlias(true);
    xp.setColor(COL_NEGRO);
    xp.setStrokeWidth(1.6f);
    c->drawLine(close_x, py + 18.0f, close_x + 16.0f, py + 34.0f, xp);
    c->drawLine(close_x + 16.0f, py + 18.0f, close_x, py + 34.0f, xp);
    add_hit(close_x - 4.0f, py + 9.0f, 30.0f, 30.0f, "panel_close");

    // Conexión actual / mensaje.
    std::string conn;
    if (u.st.net.wifi_connected) conn = "Conectado a " + (u.st.net.ssid.empty() ? "Wi-Fi" : u.st.net.ssid);
    else if (u.st.net.ethernet) conn = "Conectado por cable Ethernet";
    else conn = "Sin conexión";
    draw_text(c, conn, px + pad, py + 54.0f, TextStyle{13.0f, COL_GRIS4, false, 0, pw - pad * 2.0f - 24.0f});

    if (!u.panel_message.empty()) {
        SkColor mc = u.panel_message_kind == "error" ? COL_ROJO : (u.panel_message_kind == "ok" ? COL_NEGRO : COL_GRIS5);
        draw_text(c, u.panel_message, px + pad, py + 72.0f, TextStyle{13.0f, mc, false, 0, pw - pad * 2.0f});
    }

    c->save();
    c->clipRect(SkRect::MakeXYWH(px + 4.0f, rows_y0, pw - 8.0f, visible_h));
    float y = rows_y0 - u.panel_scroll;
    for (size_t i = 0; i < u.rows.size(); ++i) {
        const auto &row = u.rows[i];
        float rh = row_height(row.type);
        bool visible_row = (y + rh > rows_y0) && (y < rows_y1);
        bool selectable = row_selectable(row.type);
        bool selected = selectable && static_cast<int>(i) == u.panel_sel;
        float rx = px + 8.0f;
        float rw = pw - 16.0f;

        if (row.type == ROW_HEADER) {
            if (visible_row) draw_text(c, row.label, px + pad, y + 19.0f, TextStyle{13.0f, COL_NEGRO, false, 0, 0.0f, true});
            y += rh;
            continue;
        }
        if (row.type == ROW_NOTE) {
            if (visible_row) {
                draw_text(c, row.label, px + pad, y + 18.0f,
                          TextStyle{13.0f, (row.label == u.wifi_error || row.label == u.bt_error) ? COL_ROJO : COL_GRIS4,
                                    false, 0, rw - pad});
            }
            y += rh;
            continue;
        }

        std::string action = "panel_row:" + std::to_string(i);
        bool hovered = (g_ui.hover_action == action);
        if (visible_row) {
            if (selected || hovered) {
                fill_round(c, rx, y + 1.0f, rw, rh - 2.0f, 8.0f, SkColorSetRGB(0xea, 0xfc, 0xee));
                fill_round(c, rx, y + 4.0f, 3.0f, rh - 8.0f, 1.5f, COL_VERDE);
            }

            if (row.type == ROW_WIFI) {
                const WifiNet &net = u.networks[static_cast<size_t>(row.index)];
                std::string label = net.ssid + (net.connected ? "  ·  Conectado" : "");
                draw_text(c, label, px + pad + 4.0f, y + 25.0f,
                          TextStyle{14.5f, COL_NEGRO, false, 0, rw - pad - 100.0f});
                float right = px + pw - pad - 4.0f;
                if (!net.security.empty()) {
                    draw_lock_icon(c, right - 14.0f, y + 12.0f - 5.0f, 0.9f, COL_GRIS4);
                    right -= 20.0f;
                }
                draw_signal_bars(c, right - 20.0f, y + 10.0f, net.signal, net.connected ? COL_NEGRO : COL_GRIS5);
            } else if (row.type == ROW_BT_DEV) {
                draw_text(c, row.label, px + pad + 4.0f, y + 20.0f,
                          TextStyle{14.5f, COL_NEGRO, false, 0, rw - pad - 20.0f});
                draw_text(c, row.sub, px + pad + 4.0f, y + 35.0f,
                          TextStyle{11.0f, COL_GRIS4, false, 0, rw - pad - 20.0f});
            } else {
                draw_text(c, row.label, px + pad + 4.0f, y + 23.0f,
                          TextStyle{14.0f, COL_GRIS5, false, 0, rw - pad - 12.0f});
                if (row.type == ROW_REFRESH || row.type == ROW_BT_SCAN) {
                    if (u.hover_action == action || selected) {
                        stroke_round(c, rx, y + 1.0f, rw, rh - 2.0f, 8.0f, COL_VERDE, 1.2f);
                    }
                }
            }
            add_hit(rx, y, rw, rh, action);
        }
        y += rh;
    }
    c->restore();

    if (max_scroll > 0.0f && visible_h > 4.0f) {
        float track_x = px + pw - 7.0f;
        float track_w = 3.0f;
        fill_round(c, track_x, rows_y0, track_w, visible_h, 1.5f, COL_GRIS2);
        float thumb_h = std::max(22.0f, visible_h * (visible_h / std::max(1.0f, content_h)));
        float thumb_y = rows_y0 + (u.panel_scroll / max_scroll) * (visible_h - thumb_h);
        fill_round(c, track_x, thumb_y, track_w, thumb_h, 1.5f, COL_GRIS4);
    }

    draw_text(c, "↑↓/RePág navegar  ·  Enter elegir  ·  R actualizar  ·  Esc cerrar", px + pw / 2.0f,
              py + panel_h - 10.0f, TextStyle{11.0f, COL_GRIS4, false, 1, pw - 20.0f});
}

static void draw_modal_overlay(SkCanvas *c, float W, float H) {
    SkPaint dim;
    dim.setColor(SkColorSetARGB(100, 4, 4, 6));
    c->drawRect(SkRect::MakeXYWH(0, 0, W, H), dim);
}

static void draw_password_modal(SkCanvas *c, float W, float H, bool is_root) {
    auto &u = g_ui;
    draw_modal_overlay(c, W, H);
    const float mw = 440.0f;
    const float mh = 262.0f;
    const float mx = (W - mw) / 2.0f;
    const float my = (H - mh) / 2.0f;
    draw_shadow_card(c, mx, my, mw, mh, 14.0f, COL_BLANCO);
    stroke_round(c, mx, my, mw, mh, 14.0f, COL_GRIS2, 1.0f);

    std::string title = is_root ? "Acceso de emergencia" : ("Conectar a " + u.wifi_ssid);
    draw_text(c, title, mx + 28.0f, my + 44.0f, TextStyle{21.0f, COL_NEGRO, false, 0, mw - 56.0f, true});
    std::string sub = is_root ? "Introduce la contraseña de root" : "Introduce la contraseña de la red Wi-Fi";
    draw_text(c, sub, mx + 28.0f, my + 68.0f, TextStyle{14.0f, COL_GRIS4, false, 0, mw - 56.0f});

    const std::string &val = is_root ? u.root_pw : u.wifi_pw;
    bool busy = is_root ? u.root_busy : u.wifi_connecting;
    float ix = mx + 28.0f;
    float iy = my + 84.0f;
    float iw = mw - 56.0f;
    float ih = 46.0f;
    fill_round(c, ix, iy, iw, ih, 8.0f, SkColorSetRGB(0xff, 0xff, 0xff));
    stroke_round(c, ix, iy, iw, ih, 8.0f, busy ? COL_GRIS3 : COL_VERDE, busy ? 1.0f : 1.8f);
    if (val.empty()) {
        draw_text(c, is_root ? "Contraseña" : "Contraseña", ix + 14.0f, iy + 29.0f,
                  TextStyle{16.0f, COL_GRIS3, false, 0});
    } else {
        draw_bullets(c, val, ix + 12.0f, iy + 29.0f, 20.0f);
    }

    const std::string &err = is_root ? u.root_error : u.wifi_pw_error;
    if (!err.empty()) {
        draw_text(c, err, ix, my + 154.0f, TextStyle{13.5f, COL_ROJO, false, 0, iw});
    } else if (busy) {
        draw_text(c, is_root ? "Comprobando…" : "Conectando…", ix, my + 154.0f,
                  TextStyle{13.5f, COL_GRIS4, false, 0, iw});
    }

    float by = my + mh - 58.0f;
    float bw = 126.0f;
    float bh = 38.0f;
    float cancel_x = mx + mw - 28.0f - bw;
    float ok_x = cancel_x - 12.0f - bw;

    // Botón principal AEDM verde.
    std::string ok_act = is_root ? "root_pw_submit" : "wifi_pw_submit";
    bool ok_hover = (u.hover_action == ok_act);
    fill_round(c, ok_x, by, bw, bh, 7.0f, busy ? COL_GRIS2 : (ok_hover ? SkColorSetRGB(0x2b, 0xc9, 0x42) : COL_VERDE));
    draw_text(c, is_root ? "Entrar" : "Conectar", ok_x + bw / 2.0f, by + 25.0f,
              TextStyle{15.0f, busy ? COL_GRIS4 : COL_NEGRO, false, 1, 0.0f, true});
    if (!busy) add_hit(ok_x, by, bw, bh, ok_act);

    std::string cancel_act = is_root ? "root_pw_cancel" : "wifi_pw_cancel";
    bool cancel_hover = (u.hover_action == cancel_act);
    fill_round(c, cancel_x, by, bw, bh, 7.0f, cancel_hover ? COL_GRIS1 : COL_BLANCO);
    stroke_round(c, cancel_x, by, bw, bh, 7.0f, COL_GRIS2, 1.2f);
    draw_text(c, "Cancelar", cancel_x + bw / 2.0f, by + 25.0f,
              TextStyle{15.0f, busy ? COL_GRIS3 : COL_NEGRO, false, 1});
    if (!busy) add_hit(cancel_x, by, bw, bh, cancel_act);
}

static void draw_root_menu(SkCanvas *c, float W, float H) {
    auto &u = g_ui;
    draw_modal_overlay(c, W, H);
    const float mw = 520.0f;
    const float mh = 310.0f;
    const float mx = (W - mw) / 2.0f;
    const float my = (H - mh) / 2.0f;
    draw_shadow_card(c, mx, my, mw, mh, 14.0f, COL_BLANCO);
    stroke_round(c, mx, my, mw, mh, 14.0f, COL_GRIS2, 1.0f);

    draw_text(c, "Sesión de root", mx + 28.0f, my + 44.0f,
              TextStyle{23.0f, COL_NEGRO, false, 0, mw - 56.0f, true});
    draw_text(c, "Elige cómo quieres entrar en la sesión de emergencia", mx + 28.0f, my + 68.0f,
              TextStyle{14.0f, COL_GRIS4, false, 0, mw - 56.0f});

    const char *titles[2] = {"Sesión root (GUI)", "Sesión root (TTY)"};
    const char *subs[2] = {"Escritorio Cutefish como root", "Consola de texto como root"};
    float gap = 14.0f;
    float bw = (mw - 56.0f - gap) / 2.0f;
    float bh = 92.0f;
    float by = my + 92.0f;
    for (int i = 0; i < 2; ++i) {
        float bx = mx + 28.0f + i * (bw + gap);
        std::string act = "root_opt:" + std::to_string(i);
        bool focused = (u.root_sel == i) && !u.root_starting;
        bool hovered = (u.hover_action == act);
        if (focused || hovered) {
            fill_round(c, bx, by, bw, bh, 10.0f, COL_VERDE);
            stroke_round(c, bx, by, bw, bh, 10.0f, COL_VERDE, 1.5f);
        } else {
            fill_round(c, bx, by, bw, bh, 10.0f, COL_BLANCO);
            stroke_round(c, bx, by, bw, bh, 10.0f, COL_GRIS2, 1.2f);
        }
        SkColor tc = focused || hovered ? COL_NEGRO : COL_NEGRO;
        draw_text(c, titles[i], bx + bw / 2.0f, by + 39.0f,
                  TextStyle{16.5f, tc, false, 1, bw - 20.0f, true});
        draw_text(c, subs[i], bx + bw / 2.0f, by + 64.0f,
                  TextStyle{12.5f, COL_GRIS5, false, 1, bw - 20.0f});
        if (!u.root_starting) add_hit(bx, by, bw, bh, act);
    }

    if (!u.root_error.empty()) {
        draw_text(c, u.root_error, mx + mw / 2.0f, my + 208.0f,
                  TextStyle{13.5f, COL_ROJO, false, 1, mw - 56.0f});
    } else if (u.root_starting) {
        draw_text(c, "Iniciando sesión root…", mx + mw / 2.0f, my + 208.0f,
                  TextStyle{14.0f, COL_GRIS5, false, 1, mw - 56.0f});
    }

    float cw = 136.0f, ch = 38.0f;
    float cx_btn = mx + (mw - cw) / 2.0f;
    float cy_btn = my + mh - 58.0f;
    std::string act = "root_opt:2";
    bool focused = (u.root_sel == 2) && !u.root_starting;
    bool hovered = (u.hover_action == act);
    fill_round(c, cx_btn, cy_btn, cw, ch, 7.0f,
               focused || hovered ? COL_GRIS2 : COL_BLANCO);
    stroke_round(c, cx_btn, cy_btn, cw, ch, 7.0f,
                 focused ? COL_VERDE : COL_GRIS2, focused ? 1.6f : 1.2f);
    draw_text(c, "Cancelar", cx_btn + cw / 2.0f, cy_btn + 25.0f,
              TextStyle{15.0f, u.root_starting ? COL_GRIS3 : COL_NEGRO, false, 1});
    if (!u.root_starting) add_hit(cx_btn, cy_btn, cw, ch, act);
}

static void draw_shutdown_modal(SkCanvas *c, float W, float H) {
    auto &u = g_ui;
    draw_modal_overlay(c, W, H);
    const float mw = 540.0f;
    const float mh = 272.0f;
    const float mx = (W - mw) / 2.0f;
    const float my = (H - mh) / 2.0f;
    draw_shadow_card(c, mx, my, mw, mh, 14.0f, COL_BLANCO);
    stroke_round(c, mx, my, mw, mh, 14.0f, COL_GRIS2, 1.0f);
    draw_text(c, u.power_reboot ? "¿Reiniciar el ordenador?" : "¿Apagar el ordenador?", mx + 28.0f, my + 48.0f,
              TextStyle{22.0f, COL_NEGRO, false, 0, mw - 56.0f, true});
    draw_text(c, "Se detendrá el servicio de roaming y no se sincronizarán",
              mx + 28.0f, my + 84.0f, TextStyle{14.5f, COL_GRIS5, false, 0, mw - 56.0f});
    draw_text(c, "datos con otros ordenadores.",
              mx + 28.0f, my + 106.0f, TextStyle{14.5f, COL_GRIS5, false, 0, mw - 56.0f});
    draw_text(c, u.power_reboot ? "Los datos de las sesiones abiertas se guardarán antes de reiniciar."
                               : "Los datos de las sesiones abiertas se guardarán antes de apagar.",
              mx + 28.0f, my + 134.0f, TextStyle{14.5f, COL_GRIS5, false, 0, mw - 56.0f});
    if (!u.power_error.empty()) {
        draw_text(c, u.power_error, mx + 28.0f, my + 164.0f,
                  TextStyle{13.5f, COL_ROJO, false, 0, mw - 56.0f});
    } else if (u.power_starting) {
        draw_text(c, u.power_reboot ? "Reiniciando el ordenador…" : "Apagando el ordenador…", mx + 28.0f, my + 164.0f,
                  TextStyle{14.0f, COL_GRIS4, false, 0, mw - 56.0f});
    }
    const float by = my + mh - 64.0f;
    const float bw = 140.0f;
    const float bh = 40.0f;
    const float no_x = mx + mw - 28.0f - bw;
    const float ok_x = no_x - 12.0f - bw;
    bool ok_sel = (u.power_sel == 0);
    bool no_sel = (u.power_sel == 1);
    if (ok_sel) stroke_round(c, ok_x, by, bw, bh, 8.0f, COL_VERDE, 1.8f);
    fill_round(c, ok_x, by, bw, bh, 8.0f, u.power_starting ? COL_GRIS2 : (ok_sel ? SkColorSetRGB(0xea, 0xfc, 0xee) : COL_BLANCO));
    draw_text(c, u.power_reboot ? "Reiniciar" : "Apagar", ok_x + bw / 2.0f, by + 26.0f,
              TextStyle{15.0f, u.power_starting ? COL_GRIS4 : COL_NEGRO, false, 1, 0.0f, true});
    if (!u.power_starting) add_hit(ok_x, by, bw, bh, "shutdown_ok");
    if (no_sel) stroke_round(c, no_x, by, bw, bh, 8.0f, COL_VERDE, 1.8f);
    fill_round(c, no_x, by, bw, bh, 8.0f, no_sel ? SkColorSetRGB(0xea, 0xfc, 0xee) : COL_BLANCO);
    stroke_round(c, no_x, by, bw, bh, 8.0f, COL_GRIS2, 1.2f);
    draw_text(c, "Cancelar", no_x + bw / 2.0f, by + 26.0f,
              TextStyle{15.0f, u.power_starting ? COL_GRIS3 : COL_NEGRO, false, 1});
    if (!u.power_starting) add_hit(no_x, by, bw, bh, "shutdown_cancel");
}

static void draw_ui(SkCanvas *c, float W, float H) {
    auto &u = g_ui;
    // Fondo AEDM blanco.
    SkPaint bg;
    bg.setColor(COL_BLANCO);
    c->drawRect(SkRect::MakeXYWH(0, 0, W, H), bg);

    draw_statusbar(c, W);

    if (u.mode == Mode::MAIN) {
        draw_main(c, W, H);
    } else if (u.mode == Mode::WIFI_PANEL) {
        draw_main(c, W, H);
        draw_wifi_panel(c, W, H);
    } else if (u.mode == Mode::WIFI_PASSWORD) {
        draw_main(c, W, H);
        draw_wifi_panel(c, W, H);
        draw_password_modal(c, W, H, false);
    } else if (u.mode == Mode::ROOT_PASSWORD) {
        draw_main(c, W, H);
        draw_password_modal(c, W, H, true);
    } else if (u.mode == Mode::ROOT_MENU) {
        draw_main(c, W, H);
        draw_root_menu(c, W, H);
    } else if (u.mode == Mode::SHUTDOWN_CONFIRM) {
        draw_main(c, W, H);
        draw_shutdown_modal(c, W, H);
    }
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
    for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
        if (lx >= it->x && lx <= it->x + it->w && ly >= it->y && ly <= it->y + it->h) {
            do_action(it->action);
            mark_dirty();
            return;
        }
    }
}

// ── Main ─────────────────────────────────────────────────────────────────────

int main() {
    const char *env_sock = std::getenv("ASO_GREETER_SOCKET");
    if (env_sock && *env_sock) {
        g_socket_path = env_sock;
    } else {
        g_socket_path = "/tmp/aso-greeter-" + std::to_string(getuid()) + ".sock";
    }

    auto load_typeface = [](const char *path) -> sk_sp<SkTypeface> {
        sk_sp<SkData> data = SkData::MakeFromFileName(path);
        if (!data) return SkTypeface::MakeEmpty();
        sk_sp<SkData> data_arr[1] = {data};
        sk_sp<SkFontMgr> mgr = SkFontMgr_New_Custom_Data(SkSpan<sk_sp<SkData>>(data_arr, 1));
        if (mgr) {
            auto tf = mgr->makeFromData(data);
            if (tf) return tf;
        }
        return SkTypeface::MakeEmpty();
    };
    g_face_main = load_typeface(ASO_FONT_MAIN);
    g_face_title = load_typeface(ASO_FONT_TITLE);
    if (!g_face_title) g_face_title = g_face_main;

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    SDL_Window *win = SDL_CreateWindow("ASOLinux", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                       1280, 800, SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!win) {
        std::fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) ren = SDL_CreateRenderer(win, -1, 0);
    if (!ren) {
        std::fprintf(stderr, "SDL_CreateRenderer: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetRenderDrawColor(ren, 0xfd, 0xfd, 0xfd, 0xff);
    SDL_RenderClear(ren);
    SDL_RenderPresent(ren);
    SDL_StartTextInput();

    // Hilo de estado.
    std::thread state_thread([]() {
        std::string last;
        while (!g_quit.load()) {
            json res = send_cmd(json{{"cmd", "state"}}, 2);
            if (res.is_object() && res.value("ok", false)) {
                std::string dump = res.dump();
                if (dump != last) {
                    last = dump;
                    post_task([res]() { apply_state(res); });
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    });
    state_thread.detach();

    SDL_Texture *texture = nullptr;
    int tex_w = 0, tex_h = 0;
    std::vector<uint32_t> pixels;
    g_task_mtx.lock();
    g_task_mtx.unlock();
    g_clock = std::chrono::steady_clock::now();

    bool running = true;
    while (running && !g_quit.load()) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = false;
            } else if (ev.type == SDL_KEYDOWN) {
                SDL_Keymod mod = static_cast<SDL_Keymod>(ev.key.keysym.mod);
                handle_key(ev.key.keysym.sym, (mod & KMOD_CTRL) != 0, (mod & KMOD_ALT) != 0,
                           (mod & KMOD_GUI) != 0);
                mark_dirty();
            } else if (ev.type == SDL_TEXTINPUT) {
                handle_text(ev.text.text);
                mark_dirty();
            } else if (ev.type == SDL_MOUSEMOTION) {
                int ow = 0, oh = 0;
                SDL_GetRendererOutputSize(ren, &ow, &oh);
                float scale = static_cast<float>(std::max(1, oh)) / 800.0f;
                fill_hover(static_cast<float>(ev.motion.x) / scale, static_cast<float>(ev.motion.y) / scale);
            } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
                int ow = 0, oh = 0;
                SDL_GetRendererOutputSize(ren, &ow, &oh);
                float scale = static_cast<float>(std::max(1, oh)) / 800.0f;
                click_at(static_cast<float>(ev.button.x) / scale, static_cast<float>(ev.button.y) / scale);
            } else if (ev.type == SDL_MOUSEWHEEL) {
                if (g_ui.mode == Mode::WIFI_PANEL) {
                    g_ui.panel_scroll -= static_cast<float>(ev.wheel.y) * 48.0f;
                    g_ui.panel_ensure_visible = false;
                    mark_dirty();
                }
            }
        }

        // Tareas pendientes de hilos.
        {
            std::vector<std::function<void()>> local;
            {
                std::lock_guard<std::mutex> lk(g_task_mtx);
                local.swap(g_tasks);
            }
            for (auto &fn : local) fn();
        }

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - g_clock).count() >= 1) {
            g_clock = now;
            mark_dirty();
            if (g_ui.mode == Mode::MAIN && g_ui.seq_count > 0) {
                auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_ui.seq_last).count();
                if (gap > 1800) g_ui.seq_count = 0;
            }
            if (g_ui.mode == Mode::MAIN && !g_ui.power_buf.empty()) {
                auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_ui.power_last).count();
                if (gap > 2500) g_ui.power_buf.clear();
            }
        }

        if (g_ui.st.phase == "starting_session") {
            g_dirty.store(true);
            SDL_Delay(16);
        }
        if (!g_dirty.exchange(false)) {
            SDL_Delay(8);
            continue;
        }

        int ow = 0, oh = 0;
        if (SDL_GetRendererOutputSize(ren, &ow, &oh) != 0 || ow <= 0 || oh <= 0) {
            SDL_GetWindowSize(win, &ow, &oh);
        }
        if (ow <= 0 || oh <= 0) ow = 1280, oh = 800;
        if (ow != tex_w || oh != tex_h) {
            if (texture) SDL_DestroyTexture(texture);
            texture = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, ow, oh);
            tex_w = ow;
            tex_h = oh;
            pixels.assign(static_cast<size_t>(ow) * static_cast<size_t>(oh), 0);
        }
        if (!texture) {
            SDL_Delay(50);
            continue;
        }

        std::fill(pixels.begin(), pixels.end(), 0u);
        g_hits.clear();
        float scale = static_cast<float>(oh) / 800.0f;
        float Wl = static_cast<float>(ow) / scale;
        auto canvas = SkCanvas::MakeRasterDirectN32(ow, oh, reinterpret_cast<SkPMColor *>(pixels.data()),
                                                    static_cast<size_t>(ow) * 4);
        if (canvas) {
            canvas->clear(COL_BLANCO);
            canvas->save();
            canvas->scale(scale, scale);
            draw_ui(canvas.get(), Wl, 800.0f);
            canvas->restore();
        }
        SDL_UpdateTexture(texture, nullptr, pixels.data(), ow * 4);
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, texture, nullptr, nullptr);
        SDL_RenderPresent(ren);
    }

    g_quit.store(true);
    if (texture) SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
