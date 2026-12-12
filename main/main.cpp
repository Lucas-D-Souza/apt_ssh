#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "ssh_client.hpp"
#include "term_hal.hpp"
#include "vt100_term.hpp"

namespace {

constexpr const char *kTag         = "AptSSH";
constexpr const char *kSshDir      = "/sdcard/ssh";
constexpr const char *kHostsFile   = "/sdcard/ssh/hosts.json";

constexpr int kCanvasW             = 400; // 50 colunas * 8 px
constexpr int kCanvasX             = 5;
constexpr int kTopBarH             = 34;
constexpr int kCanvasH_WithKb      = 240; // 30 linhas (8x8) ou 15 linhas (8x16)
constexpr int kCanvasH_Full        = 448; // 56 linhas (8x8) ou 28 linhas (8x16)

struct MacroItem {
    std::string label;
    std::string cmd;
};

std::vector<SshHostConfig> s_hosts;
std::vector<MacroItem>     s_macros;

SshClient      s_ssh;
Vt100Terminal *s_term       = nullptr;
uint16_t      *s_canvas_buf = nullptr;
std::mutex     s_term_mtx;

bool s_large_font  = false; // false = UNSCII 8x8 (50x30/56), true = UNSCII 8x16 (50x15/28)
bool s_kb_visible  = true;
bool s_ctrl_sticky = false;
int  s_connect_req = -1;
bool s_exit_term   = false;
bool s_exit_fact   = false;

// UI
lv_obj_t *s_scr_hosts   = nullptr;
lv_obj_t *s_lbl_wifi    = nullptr;
lv_obj_t *s_scr_term    = nullptr;
lv_obj_t *s_canvas      = nullptr;
lv_obj_t *s_kb          = nullptr;
lv_obj_t *s_sp_bar      = nullptr;
lv_obj_t *s_btn_ctrl    = nullptr;
lv_obj_t *s_btn_font    = nullptr;
lv_obj_t *s_lbl_title   = nullptr;
lv_obj_t *s_macro_ov    = nullptr;
lv_timer_t *s_ui_timer  = nullptr;

void ensure_dir(const char *path)
{
    struct stat st = {};
    if (stat(path, &st) != 0) mkdir(path, 0777);
}

void create_sample_hosts_json(void)
{
    ensure_dir(kSshDir);
    FILE *f = fopen(kHostsFile, "wb");
    if (!f) return;
    static constexpr const char *kSample =
        "{\n"
        "  \"hosts\": [\n"
        "    {\n"
        "      \"name\": \"Servidor Linux\",\n"
        "      \"host\": \"192.168.0.100\",\n"
        "      \"port\": 22,\n"
        "      \"user\": \"lucas\",\n"
        "      \"password\": \"123456\",\n"
        "      \"key_path\": \"/sdcard/ssh/id_ed25519\"\n"
        "    }\n"
        "  ],\n"
        "  \"macros\": [\n"
        "    { \"label\": \"htop\",      \"cmd\": \"htop\\n\" },\n"
        "    { \"label\": \"docker ps\", \"cmd\": \"docker ps\\n\" },\n"
        "    { \"label\": \"df -h\",     \"cmd\": \"df -h\\n\" },\n"
        "    { \"label\": \"tmux\",      \"cmd\": \"tmux attach || tmux\\n\" },\n"
        "    { \"label\": \"clear\",     \"cmd\": \"clear\\n\" }\n"
        "  ]\n"
        "}\n";
    fwrite(kSample, 1, strlen(kSample), f);
    fclose(f);
}

void load_hosts_and_macros(void)
{
    s_hosts.clear();
    s_macros.clear();

    if (!term_hal::sd_is_mounted()) return;
    struct stat st = {};
    if (stat(kHostsFile, &st) != 0) {
        create_sample_hosts_json();
    }

    FILE *f = fopen(kHostsFile, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 65536) {
        fclose(f);
        return;
    }
    std::string raw(static_cast<size_t>(sz), '\0');
    size_t rd = fread(raw.data(), 1, static_cast<size_t>(sz), f);
    fclose(f);
    raw.resize(rd);

    cJSON *root = cJSON_Parse(raw.c_str());
    if (!root) return;

    cJSON *jhosts = cJSON_IsArray(root) ? root : cJSON_GetObjectItemCaseSensitive(root, "hosts");
    if (cJSON_IsArray(jhosts)) {
        cJSON *it = nullptr;
        cJSON_ArrayForEach(it, jhosts) {
            if (!cJSON_IsObject(it)) continue;
            auto get_s = [&](const char *k, const char *def = "") -> std::string {
                cJSON *v = cJSON_GetObjectItemCaseSensitive(it, k);
                return (cJSON_IsString(v) && v->valuestring) ? std::string(v->valuestring) : std::string(def);
            };
            SshHostConfig h;
            h.host = get_s("host");
            if (h.host.empty()) h.host = get_s("ip");
            if (h.host.empty()) continue;
            h.name     = get_s("name", h.host.c_str());
            h.user     = get_s("user", "root");
            h.password = get_s("password");
            if (h.password.empty()) h.password = get_s("pass");
            h.key_path = get_s("key_path", "/sdcard/ssh/id_ed25519");
            cJSON *jp  = cJSON_GetObjectItemCaseSensitive(it, "port");
            h.port     = (cJSON_IsNumber(jp) && jp->valueint > 0) ? jp->valueint : 22;
            s_hosts.push_back(std::move(h));
        }
    }

    cJSON *jmac = cJSON_GetObjectItemCaseSensitive(root, "macros");
    if (cJSON_IsArray(jmac)) {
        cJSON *it = nullptr;
        cJSON_ArrayForEach(it, jmac) {
            cJSON *jl = cJSON_GetObjectItemCaseSensitive(it, "label");
            cJSON *jc = cJSON_GetObjectItemCaseSensitive(it, "cmd");
            if (cJSON_IsString(jl) && jl->valuestring && cJSON_IsString(jc) && jc->valuestring) {
                s_macros.push_back({jl->valuestring, jc->valuestring});
            }
        }
    }
    if (s_macros.empty()) {
        s_macros = { {"htop", "htop\n"}, {"docker ps", "docker ps\n"}, {"clear", "clear\n"} };
    }
    cJSON_Delete(root);
}

int cur_char_h(void)  { return s_large_font ? 16 : 8; }
int cur_canvas_h(void) { return s_kb_visible ? kCanvasH_WithKb : kCanvasH_Full; }
const lv_font_t *cur_font(void) { return s_large_font ? &lv_font_unscii_16 : &lv_font_unscii_8; }

void apply_terminal_geometry(void)
{
    int ch = cur_char_h();
    int canvas_h = cur_canvas_h();
    int cols = kCanvasW / 8; // 50 colunas
    int rows = canvas_h / ch;

    {
        std::lock_guard<std::mutex> lk(s_term_mtx);
        if (s_term) s_term->resize(cols, rows);
    }

    if (s_canvas && s_canvas_buf) {
        memset(s_canvas_buf, 0, static_cast<size_t>(kCanvasW * kCanvasH_Full) * sizeof(uint16_t));
        lv_canvas_set_buffer(s_canvas, s_canvas_buf, kCanvasW, canvas_h, LV_COLOR_FORMAT_RGB565);
        lv_obj_set_size(s_canvas, kCanvasW, canvas_h);
    }
    if (s_kb) {
        if (s_kb_visible) lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
        else              lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_sp_bar) {
        lv_obj_set_pos(s_sp_bar, 4, kTopBarH + canvas_h + 2);
        if (s_kb_visible) lv_obj_remove_flag(s_sp_bar, LV_OBJ_FLAG_HIDDEN);
        else              lv_obj_add_flag(s_sp_bar, LV_OBJ_FLAG_HIDDEN);
    }

    s_ssh.requestPtyResize(cols, rows);
}

void update_ctrl_style(void)
{
    if (!s_btn_ctrl) return;
    lv_obj_set_style_bg_color(s_btn_ctrl,
        lv_color_hex(s_ctrl_sticky ? 0xD97706 : 0x1E293B), 0);
}

// ============================================================
// TELA 1: SELETOR DE HOSTS SSH
// ============================================================
void build_hosts_screen(void)
{
    if (!term_hal::display_lock(500)) return;

    if (s_scr_hosts) {
        lv_obj_delete(s_scr_hosts);
        s_scr_hosts = nullptr;
        s_lbl_wifi = nullptr;
    }

    s_scr_hosts = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_scr_hosts, lv_color_black(), 0);
    lv_obj_remove_flag(s_scr_hosts, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(s_scr_hosts);
    lv_label_set_text(hdr, LV_SYMBOL_CALL " SSH Terminal (VT100)");
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 12);

    s_lbl_wifi = lv_label_create(s_scr_hosts);
    lv_obj_set_style_text_font(s_lbl_wifi, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_wifi, lv_color_hex(0xFBBF24), 0);
    lv_label_set_text(s_lbl_wifi, "Conectando ao Wi-Fi salvo...");
    lv_obj_align(s_lbl_wifi, LV_ALIGN_TOP_MID, 0, 40);

    lv_obj_t *list = lv_obj_create(s_scr_hosts);
    lv_obj_set_size(list, 386, 368);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 66);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 4, 0);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);

    if (s_hosts.empty()) {
        lv_obj_t *hint = lv_label_create(list);
        lv_label_set_text(hint,
            "Nenhum host em /sdcard/ssh/hosts.json.\n"
            "Edite o arquivo pelo Web Server do Factory OS.");
        lv_obj_set_style_text_font(hint, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(hint, lv_color_hex(0x94A3B8), 0);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(hint, 360);
    } else {
        for (size_t i = 0; i < s_hosts.size(); i++) {
            const auto &h = s_hosts[i];
            lv_obj_t *card = lv_button_create(list);
            lv_obj_set_size(card, lv_pct(100), 62);
            lv_obj_set_style_radius(card, 12, 0);
            lv_obj_set_style_bg_color(card, lv_color_hex(0x111827), 0);
            lv_obj_set_style_border_color(card, lv_color_hex(0x1E293B), 0);
            lv_obj_set_style_border_width(card, 1, 0);
            lv_obj_set_user_data(card, reinterpret_cast<void *>(i));
            lv_obj_add_event_cb(card, [](lv_event_t *e) {
                auto idx = reinterpret_cast<size_t>(
                    lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_target(e))));
                s_connect_req = static_cast<int>(idx);
            }, LV_EVENT_CLICKED, nullptr);

            lv_obj_t *l1 = lv_label_create(card);
            lv_label_set_text(l1, h.name.c_str());
            lv_obj_set_style_text_font(l1, &lv_font_montserrat_16, 0);
            lv_obj_set_style_text_color(l1, lv_color_white(), 0);
            lv_obj_align(l1, LV_ALIGN_TOP_LEFT, 6, 2);

            lv_obj_t *l2 = lv_label_create(card);
            char sub[96];
            snprintf(sub, sizeof(sub), "%s@%s:%d", h.user.c_str(), h.host.c_str(), h.port);
            lv_label_set_text(l2, sub);
            lv_obj_set_style_text_font(l2, &lv_font_montserrat_14, 0);
            lv_obj_set_style_text_color(l2, lv_color_hex(0x38BDF8), 0);
            lv_obj_align(l2, LV_ALIGN_BOTTOM_LEFT, 6, -2);
        }
    }

    lv_obj_t *btn_exit = lv_button_create(s_scr_hosts);
    lv_obj_set_size(btn_exit, 370, 44);
    lv_obj_align(btn_exit, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_set_style_radius(btn_exit, 12, 0);
    lv_obj_set_style_bg_color(btn_exit, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(btn_exit, [](lv_event_t *) { s_exit_fact = true; }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *el = lv_label_create(btn_exit);
    lv_label_set_text(el, LV_SYMBOL_LEFT " Voltar ao Factory OS");
    lv_obj_set_style_text_font(el, &lv_font_montserrat_16, 0);
    lv_obj_center(el);

    lv_screen_load(s_scr_hosts);
    term_hal::display_unlock();
}

// ============================================================
// TELA 2: TERMINAL INTERATIVO VT100 + TECLADO + MACROS
// ============================================================
void build_terminal_screen(const std::string &host_title)
{
    if (!term_hal::display_lock(500)) return;

    if (s_scr_term) {
        lv_obj_delete(s_scr_term);
        s_scr_term = nullptr;
    }

    s_scr_term = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_scr_term, lv_color_black(), 0);
    lv_obj_remove_flag(s_scr_term, LV_OBJ_FLAG_SCROLLABLE);

    // Barra superior (34 px): Host | Fonte | KB | Macros | Sair
    lv_obj_t *top = lv_obj_create(s_scr_term);
    lv_obj_set_pos(top, 4, 2);
    lv_obj_set_size(top, 402, kTopBarH - 2);
    lv_obj_set_style_bg_color(top, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_border_width(top, 0, 0);
    lv_obj_set_style_pad_all(top, 2, 0);
    lv_obj_set_style_pad_column(top, 4, 0);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(top, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_title = lv_label_create(top);
    lv_label_set_text(s_lbl_title, host_title.c_str());
    lv_obj_set_style_text_font(s_lbl_title, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_title, lv_color_hex(0x34D399), 0);
    lv_label_set_long_mode(s_lbl_title, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(s_lbl_title, 1);

    auto make_top_btn = [&](const char *txt, uint32_t col, int w, lv_event_cb_t cb) {
        lv_obj_t *b = lv_button_create(top);
        lv_obj_set_size(b, w, 26);
        lv_obj_set_style_radius(b, 6, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(col), 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_center(l);
        return b;
    };

    s_btn_font = make_top_btn(s_large_font ? "8x16" : "8x8", 0x1E293B, 46, [](lv_event_t *) {
        s_large_font = !s_large_font;
        lv_label_set_text(lv_obj_get_child(s_btn_font, 0), s_large_font ? "8x16" : "8x8");
        apply_terminal_geometry();
    });

    make_top_btn("KB", 0x0369A1, 38, [](lv_event_t *) {
        s_kb_visible = !s_kb_visible;
        apply_terminal_geometry();
    });

    make_top_btn("CMD", 0x4F46E5, 46, [](lv_event_t *) {
        if (s_macro_ov) {
            if (lv_obj_has_flag(s_macro_ov, LV_OBJ_FLAG_HIDDEN))
                lv_obj_remove_flag(s_macro_ov, LV_OBJ_FLAG_HIDDEN);
            else
                lv_obj_add_flag(s_macro_ov, LV_OBJ_FLAG_HIDDEN);
        }
    });

    make_top_btn("X", 0x991B1B, 34, [](lv_event_t *) { s_exit_term = true; });

    // Canvas do Terminal VT100
    s_canvas = lv_canvas_create(s_scr_term);
    lv_obj_set_pos(s_canvas, kCanvasX, kTopBarH);
    lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_canvas, [](lv_event_t *e) {
        // Gesto vertical no canvas rola o historico de scrollback
        lv_indev_t *indev = lv_indev_active();
        if (!indev) return;
        lv_dir_t dir = lv_indev_get_gesture_dir(indev);
        std::lock_guard<std::mutex> lk(s_term_mtx);
        if (!s_term) return;
        if (dir == LV_DIR_BOTTOM) s_term->scrollView(6);
        else if (dir == LV_DIR_TOP) s_term->scrollView(-6);
    }, LV_EVENT_GESTURE, nullptr);

    // Barra de teclas especiais (acima do teclado)
    s_sp_bar = lv_obj_create(s_scr_term);
    lv_obj_set_pos(s_sp_bar, 4, kTopBarH + kCanvasH_WithKb + 2);
    lv_obj_set_size(s_sp_bar, 402, 34);
    lv_obj_set_style_bg_opa(s_sp_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_sp_bar, 0, 0);
    lv_obj_set_style_pad_all(s_sp_bar, 0, 0);
    lv_obj_set_style_pad_column(s_sp_bar, 4, 0);
    lv_obj_set_flex_flow(s_sp_bar, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(s_sp_bar, LV_OBJ_FLAG_SCROLLABLE);

    struct SpKey { const char *lbl; const char *seq; };
    static constexpr SpKey kSpKeys[] = {
        {"ESC",  "\x1B"},
        {"TAB",  "\t"},
        {"CTRL", nullptr},
        {"^",    "\x1B[A"},
        {"v",    "\x1B[B"},
        {"<",    "\x1B[D"},
        {">",    "\x1B[C"},
        {"/",    "/"},
        {"-",    "-"},
    };
    for (size_t i = 0; i < sizeof(kSpKeys) / sizeof(kSpKeys[0]); i++) {
        lv_obj_t *b = lv_button_create(s_sp_bar);
        lv_obj_set_height(b, 30);
        lv_obj_set_flex_grow(b, 1);
        lv_obj_set_style_radius(b, 6, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x1E293B), 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_user_data(b, const_cast<char *>(kSpKeys[i].seq));
        if (kSpKeys[i].seq == nullptr) {
            s_btn_ctrl = b;
            lv_obj_add_event_cb(b, [](lv_event_t *) {
                s_ctrl_sticky = !s_ctrl_sticky;
                update_ctrl_style();
            }, LV_EVENT_CLICKED, nullptr);
        } else {
            lv_obj_add_event_cb(b, [](lv_event_t *e) {
                const char *seq = static_cast<const char *>(
                    lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_target(e))));
                if (seq) s_ssh.sendBytes(seq, strlen(seq));
            }, LV_EVENT_CLICKED, nullptr);
        }
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, kSpKeys[i].lbl);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_center(l);
    }

    // Teclado virtual interativo (envia tecla a tecla direto ao canal SSH)
    s_kb = lv_keyboard_create(s_scr_term);
    lv_obj_set_size(s_kb, 406, 188);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_keyboard_set_mode(s_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_obj_add_event_cb(s_kb, [](lv_event_t *e) {
        lv_obj_t *kb = static_cast<lv_obj_t *>(lv_event_get_target(e));
        uint32_t id = lv_buttonmatrix_get_selected_button(kb);
        if (id == LV_BUTTONMATRIX_BUTTON_NONE) return;
        const char *txt = lv_buttonmatrix_get_button_text(kb, id);
        if (!txt || !txt[0]) return;

        // Ignora teclas de troca de modo do proprio teclado LVGL
        if (strcmp(txt, "abc") == 0 || strcmp(txt, "ABC") == 0 || strcmp(txt, "1#") == 0) return;

        if (strcmp(txt, LV_SYMBOL_KEYBOARD) == 0) {
            s_kb_visible = false;
            apply_terminal_geometry();
            return;
        }
        if (strcmp(txt, LV_SYMBOL_BACKSPACE) == 0) {
            s_ssh.sendByte(0x7F);
            return;
        }
        if (strcmp(txt, LV_SYMBOL_NEW_LINE) == 0 || strcmp(txt, LV_SYMBOL_OK) == 0) {
            s_ssh.sendByte('\r');
            return;
        }
        if (strcmp(txt, LV_SYMBOL_LEFT) == 0)  { s_ssh.sendBytes("\x1B[D", 3); return; }
        if (strcmp(txt, LV_SYMBOL_RIGHT) == 0) { s_ssh.sendBytes("\x1B[C", 3); return; }

        if (strlen(txt) == 1) {
            char c = txt[0];
            if (s_ctrl_sticky) {
                s_ctrl_sticky = false;
                update_ctrl_style();
                if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 1);
                else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 1);
            }
            s_ssh.sendByte(c);
        }
    }, LV_EVENT_VALUE_CHANGED, nullptr);

    // Pop-up de Macros (oculto por padrao)
    s_macro_ov = lv_obj_create(s_scr_term);
    lv_obj_set_size(s_macro_ov, 340, 260);
    lv_obj_center(s_macro_ov);
    lv_obj_set_style_bg_color(s_macro_ov, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_border_color(s_macro_ov, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_border_width(s_macro_ov, 2, 0);
    lv_obj_set_style_radius(s_macro_ov, 14, 0);
    lv_obj_set_style_pad_all(s_macro_ov, 10, 0);
    lv_obj_set_style_pad_row(s_macro_ov, 6, 0);
    lv_obj_set_flex_flow(s_macro_ov, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_macro_ov, LV_OBJ_FLAG_HIDDEN);

    for (size_t i = 0; i < s_macros.size(); i++) {
        lv_obj_t *mb = lv_button_create(s_macro_ov);
        lv_obj_set_size(mb, lv_pct(100), 38);
        lv_obj_set_style_bg_color(mb, lv_color_hex(0x1E293B), 0);
        lv_obj_set_user_data(mb, reinterpret_cast<void *>(i));
        lv_obj_add_event_cb(mb, [](lv_event_t *e) {
            auto idx = reinterpret_cast<size_t>(
                lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_target(e))));
            if (idx < s_macros.size()) {
                s_ssh.sendBytes(s_macros[idx].cmd.c_str(), s_macros[idx].cmd.size());
            }
            if (s_macro_ov) lv_obj_add_flag(s_macro_ov, LV_OBJ_FLAG_HIDDEN);
        }, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *ml = lv_label_create(mb);
        lv_label_set_text(ml, s_macros[i].label.c_str());
        lv_obj_center(ml);
    }

    apply_terminal_geometry();
    lv_screen_load(s_scr_term);

    // Timer LVGL de 30 ms que redesenha apenas linhas modificadas no canvas
    if (!s_ui_timer) {
        s_ui_timer = lv_timer_create([](lv_timer_t *) {
            if (!s_canvas || !s_canvas_buf || !s_term) return;
            std::lock_guard<std::mutex> lk(s_term_mtx);
            if (s_term->hasDirtyRows()) {
                s_term->renderToCanvas(s_canvas, s_canvas_buf,
                                       kCanvasW, cur_canvas_h(),
                                       cur_font(), 8, cur_char_h());
            }
        }, 30, nullptr);
    }

    term_hal::display_unlock();
}

void start_ssh_session(const SshHostConfig &cfg)
{
    s_kb_visible = true;
    s_ctrl_sticky = false;
    s_exit_term = false;

    if (!s_canvas_buf) {
        s_canvas_buf = static_cast<uint16_t *>(
            heap_caps_calloc(kCanvasW * kCanvasH_Full, sizeof(uint16_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (!s_term) {
        s_term = new Vt100Terminal(kCanvasW / 8, cur_canvas_h() / cur_char_h(), 250);
    } else {
        std::lock_guard<std::mutex> lk(s_term_mtx);
        s_term->reset();
    }

    build_terminal_screen(cfg.name);

    int cols = kCanvasW / 8;
    int rows = cur_canvas_h() / cur_char_h();

    s_ssh.connect(
        cfg, cols, rows,
        [](const char *data, size_t len) {
            std::lock_guard<std::mutex> lk(s_term_mtx);
            if (s_term) s_term->feed(data, len);
        },
        [](SshState st, const std::string &msg) {
            std::lock_guard<std::mutex> lk(s_term_mtx);
            if (!s_term) return;
            if (st == SshState::CONNECTING) {
                s_term->writeString("\x1B[36m[SSH] ");
                s_term->writeString(msg.c_str());
                s_term->writeString("\x1B[0m\r\n");
            } else if (st == SshState::ERROR) {
                s_term->writeString("\r\n\x1B[31m[ERRO] ");
                s_term->writeString(msg.c_str());
                s_term->writeString("\x1B[0m\r\n");
            } else if (st == SshState::DISCONNECTED) {
                s_term->writeString("\r\n\x1B[33m[SSH] ");
                s_term->writeString(msg.c_str());
                s_term->writeString("\x1B[0m\r\n");
            }
        });
}

} // namespace

extern "C" void app_main(void)
{
    term_hal::arm_factory_fallback_boot();

    ESP_LOGI(kTag, "Iniciando apt_ssh...");
    if (!term_hal::init()) {
        term_hal::reboot_to_factory();
    }

    load_hosts_and_macros();
    build_hosts_screen();
    bool wifi_started = term_hal::wifi_start_saved();
    bool last_wifi = false;

    while (true) {
        if (s_exit_fact) {
            s_ssh.disconnect();
            term_hal::reboot_to_factory();
        }

        // Atualiza barra de status do Wi-Fi na tela de hosts
        if (s_scr_hosts && lv_screen_active() == s_scr_hosts && s_lbl_wifi) {
            bool cur_w = term_hal::wifi_is_connected();
            if (cur_w != last_wifi || !wifi_started) {
                last_wifi = cur_w;
                if (term_hal::display_lock(80)) {
                    char wbuf[96];
                    if (cur_w) {
                        snprintf(wbuf, sizeof(wbuf), "Wi-Fi: %s (%s) | Bat: %u%%",
                                 term_hal::wifi_get_ssid().c_str(),
                                 term_hal::wifi_get_ip().c_str(),
                                 (unsigned)term_hal::get_battery_percent());
                        lv_obj_set_style_text_color(s_lbl_wifi, lv_color_hex(0x34D399), 0);
                    } else if (!wifi_started) {
                        snprintf(wbuf, sizeof(wbuf), "Sem Wi-Fi salvo! Conecte pelo Factory OS.");
                        lv_obj_set_style_text_color(s_lbl_wifi, lv_color_hex(0xF87171), 0);
                    } else {
                        snprintf(wbuf, sizeof(wbuf), "Conectando a %s...", term_hal::wifi_get_ssid().c_str());
                        lv_obj_set_style_text_color(s_lbl_wifi, lv_color_hex(0xFBBF24), 0);
                    }
                    lv_label_set_text(s_lbl_wifi, wbuf);
                    term_hal::display_unlock();
                }
            }
        }

        if (s_connect_req >= 0 && s_connect_req < static_cast<int>(s_hosts.size())) {
            int idx = s_connect_req;
            s_connect_req = -1;
            if (term_hal::wifi_is_connected()) {
                start_ssh_session(s_hosts[idx]);
            }
        }

        if (s_exit_term) {
            s_exit_term = false;
            s_ssh.disconnect();
            if (term_hal::display_lock(200)) {
                if (s_ui_timer) { lv_timer_delete(s_ui_timer); s_ui_timer = nullptr; }
                term_hal::display_unlock();
            }
            load_hosts_and_macros();
            build_hosts_screen();
            last_wifi = !term_hal::wifi_is_connected();
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}