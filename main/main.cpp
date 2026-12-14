#include <algorithm>
#include <cstdio>
#include <cstdlib>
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
#include "apt_splash.hpp"

namespace {

constexpr const char *kTag       = "AptSSH";
constexpr const char *kSshDir    = "/sdcard/ssh";
constexpr const char *kHostsFile = "/sdcard/ssh/hosts.json";

// Geometria ajustada aos cantos arredondados da tela 410x502
constexpr int kTopBarX        = 66;
constexpr int kTopBarY        = 12;
constexpr int kTopBarW        = 278;
constexpr int kTopBarH        = 26;

constexpr int kCanvasX        = 21;  // Centralizado (410 - 368) / 2
constexpr int kCanvasY        = 44;  // 6 px mais baixo para tirar a linha 0 da curva
constexpr int kCanvasW        = 368; // 46 colunas * 8 px
constexpr int kCanvasH_WithKb = 230; // +10 px (+1 linha no terminal: 23 em 8x8@10px / 14 em 8x16)
constexpr int kCanvasH_Full   = 416; // 41 linhas (8x8@10px) ou 26 linhas (8x16)

constexpr int kSpBarY         = kCanvasY + kCanvasH_WithKb + 4; // 278 (desceu 10 px)
constexpr int kSpBarH         = 24;
constexpr int kKbY            = kSpBarY + kSpBarH + 4;          // 306 (desceu 10 px)
constexpr int kKbW            = 384;                            // +40 px (+20 px de cada lado)
constexpr int kKbH            = 176;                            // Termina em y=482 (20 px da borda inferior)

constexpr lv_style_selector_t lv_sel(uint32_t part, uint32_t state)
{
    return static_cast<lv_style_selector_t>(part | state);
}

struct MacroItem {
    std::string label;
    std::string cmd;
};

enum class UiAction { NONE, OPEN_HOSTS, OPEN_EDITOR, OPEN_TERM, EXIT_FACTORY };

std::vector<SshHostConfig> s_hosts;
std::vector<MacroItem>     s_macros;

SshClient      s_ssh;
Vt100Terminal *s_term       = nullptr;
uint16_t      *s_canvas_buf = nullptr;
std::mutex     s_term_mtx;

bool          s_large_font  = false; // false = UNSCII 8x8 (celula 8x10), true = UNSCII 8x16
bool          s_kb_visible  = true;
bool          s_ctrl_sticky = false;

UiAction      s_ui_action   = UiAction::NONE;
int           s_editor_idx  = -1; // -1 = novo host; >=0 = editar existente
int           s_delete_idx  = -1;
SshHostConfig s_pending_cfg;

// Telas e widgets LVGL
lv_obj_t   *s_active_scr  = nullptr;

// Tela de Hosts
lv_obj_t   *s_scr_hosts   = nullptr;
lv_obj_t   *s_lbl_wifi    = nullptr;
lv_obj_t   *s_del_ov      = nullptr;
lv_obj_t   *s_del_lbl     = nullptr;

// Tela Editor de Host
lv_obj_t   *s_scr_editor  = nullptr;
lv_obj_t   *s_ed_kb       = nullptr;
lv_obj_t   *s_ed_err      = nullptr;
lv_obj_t   *s_ta_name     = nullptr;
lv_obj_t   *s_ta_host     = nullptr;
lv_obj_t   *s_ta_port     = nullptr;
lv_obj_t   *s_ta_user     = nullptr;
lv_obj_t   *s_ta_pass     = nullptr;
lv_obj_t   *s_ta_key      = nullptr;

// Tela Terminal
lv_obj_t   *s_scr_term    = nullptr;
lv_obj_t   *s_canvas      = nullptr;
lv_obj_t   *s_kb          = nullptr;
lv_obj_t   *s_sp_bar      = nullptr;
lv_obj_t   *s_btn_ctrl    = nullptr;
lv_obj_t   *s_btn_font    = nullptr;
lv_obj_t   *s_lbl_title   = nullptr;
lv_obj_t   *s_macro_ov    = nullptr;
lv_timer_t *s_ui_timer    = nullptr;

void ensure_dir(const char *path)
{
    struct stat st = {};
    if (stat(path, &st) != 0) mkdir(path, 0777);
}

std::string trim_str(std::string s)
{
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.pop_back();
    }
    size_t st = 0;
    while (st < s.size() && (s[st] == ' ' || s[st] == '\t' || s[st] == '\r' || s[st] == '\n')) {
        st++;
    }
    return s.substr(st);
}

void ensure_default_macros(void)
{
    if (s_macros.empty()) {
        s_macros = {
            {"htop",      "htop\n"},
            {"docker ps", "docker ps\n"},
            {"df -h",     "df -h\n"},
            {"tmux",      "tmux attach || tmux\n"},
            {"clear",     "clear\n"},
        };
    }
}

bool save_hosts_and_macros(void)
{
    if (!term_hal::sd_is_mounted()) return false;
    ensure_dir(kSshDir);
    ensure_default_macros();

    cJSON *root = cJSON_CreateObject();
    cJSON *jhosts = cJSON_AddArrayToObject(root, "hosts");
    for (const auto &h : s_hosts) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "name", h.name.c_str());
        cJSON_AddStringToObject(obj, "host", h.host.c_str());
        cJSON_AddNumberToObject(obj, "port", h.port > 0 ? h.port : 22);
        cJSON_AddStringToObject(obj, "user", h.user.c_str());
        cJSON_AddStringToObject(obj, "password", h.password.c_str());
        cJSON_AddStringToObject(obj, "key_path", h.key_path.c_str());
        cJSON_AddItemToArray(jhosts, obj);
    }

    cJSON *jmac = cJSON_AddArrayToObject(root, "macros");
    for (const auto &m : s_macros) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "label", m.label.c_str());
        cJSON_AddStringToObject(obj, "cmd", m.cmd.c_str());
        cJSON_AddItemToArray(jmac, obj);
    }

    char *printed = cJSON_Print(root);
    cJSON_Delete(root);
    if (!printed) return false;

    std::string tmp = std::string(kHostsFile) + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f) {
        cJSON_free(printed);
        return false;
    }
    size_t len = strlen(printed);
    bool ok = (fwrite(printed, 1, len, f) == len);
    fclose(f);
    cJSON_free(printed);

    if (!ok) {
        remove(tmp.c_str());
        return false;
    }
    remove(kHostsFile);
    return (rename(tmp.c_str(), kHostsFile) == 0);
}

void load_hosts_and_macros(void)
{
    s_hosts.clear();
    s_macros.clear();

    if (!term_hal::sd_is_mounted()) {
        ensure_default_macros();
        return;
    }

    struct stat st = {};
    if (stat(kHostsFile, &st) != 0) {
        ensure_default_macros();
        save_hosts_and_macros();
        return;
    }

    FILE *f = fopen(kHostsFile, "rb");
    if (!f) {
        ensure_default_macros();
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 65536) {
        fclose(f);
        ensure_default_macros();
        return;
    }
    std::string raw(static_cast<size_t>(sz), '\0');
    size_t rd = fread(raw.data(), 1, static_cast<size_t>(sz), f);
    fclose(f);
    raw.resize(rd);

    cJSON *root = cJSON_Parse(raw.c_str());
    if (!root) {
        ensure_default_macros();
        return;
    }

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
            h.key_path = get_s("key_path", "");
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
    cJSON_Delete(root);
    ensure_default_macros();
}

void apply_dark_keyboard_style(lv_obj_t *kb)
{
    if (!kb) return;
    lv_obj_set_style_bg_color(kb, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(kb, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(kb, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_row(kb, 4, LV_PART_MAIN);
    lv_obj_set_style_pad_column(kb, 3, LV_PART_MAIN);

    // Teclas comuns (tema escuro AMOLED)
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x1E293B), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb, lv_color_hex(0xF8FAFC), LV_PART_ITEMS);
    lv_obj_set_style_border_color(kb, lv_color_hex(0x334155), LV_PART_ITEMS);
    lv_obj_set_style_border_width(kb, 1, LV_PART_ITEMS);
    lv_obj_set_style_radius(kb, 6, LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(kb, 0, LV_PART_ITEMS);

    // Teclas de controle (ABC, 1#, Backspace, Enter, setas)
    auto sel_chk = lv_sel(LV_PART_ITEMS, LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x0F172A), sel_chk);
    lv_obj_set_style_text_color(kb, lv_color_hex(0x38BDF8), sel_chk);
    lv_obj_set_style_border_color(kb, lv_color_hex(0x1E293B), sel_chk);

    // Tecla pressionada
    auto sel_prs = lv_sel(LV_PART_ITEMS, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x0284C7), sel_prs);
    lv_obj_set_style_text_color(kb, lv_color_white(), sel_prs);
}

void switch_screen_locked(lv_obj_t *next_scr)
{
    lv_obj_t *old = s_active_scr;
    s_active_scr = next_scr;
    lv_screen_load(next_scr);
    if (old && old != next_scr) {
        if (old == s_scr_hosts) {
            s_scr_hosts = nullptr;
            s_lbl_wifi = nullptr;
            s_del_ov = nullptr;
            s_del_lbl = nullptr;
        } else if (old == s_scr_editor) {
            s_scr_editor = nullptr;
            s_ed_kb = nullptr;
            s_ed_err = nullptr;
            s_ta_name = s_ta_host = s_ta_port = s_ta_user = s_ta_pass = s_ta_key = nullptr;
        } else if (old == s_scr_term) {
            s_scr_term = nullptr;
            s_canvas = nullptr;
            s_kb = nullptr;
            s_sp_bar = nullptr;
            s_btn_ctrl = nullptr;
            s_btn_font = nullptr;
            s_lbl_title = nullptr;
            s_macro_ov = nullptr;
        }
        lv_obj_delete(old);
    }
}

int cur_char_h(void)  { return s_large_font ? 16 : 10; } // 10 px da folga vertical de 2 px na UNSCII 8x8
int cur_canvas_h(void) { return s_kb_visible ? kCanvasH_WithKb : kCanvasH_Full; }
const lv_font_t *cur_font(void) { return s_large_font ? &lv_font_unscii_16 : &lv_font_unscii_8; }

void apply_terminal_geometry(void)
{
    int ch = cur_char_h();
    int canvas_h = cur_canvas_h();
    int cols = kCanvasW / 8; // 46 colunas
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
// TELA 1: SELETOR DE HOSTS SSH (CONECTAR / EDITAR / EXCLUIR / NOVO)
// ============================================================
void open_hosts_screen(void)
{
    if (!term_hal::display_lock(500)) return;

    lv_obj_t *scr = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(scr);
    lv_label_set_text(hdr, LV_SYMBOL_CALL " SSH Terminal");
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 12);

    s_lbl_wifi = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_wifi, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_wifi, lv_color_hex(0xFBBF24), 0);
    lv_label_set_text(s_lbl_wifi, "Verificando Wi-Fi...");
    lv_obj_align(s_lbl_wifi, LV_ALIGN_TOP_MID, 0, 38);

    lv_obj_t *list = lv_obj_create(scr);
    lv_obj_set_size(list, 376, 336);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 4, 0);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);

    if (s_hosts.empty()) {
        lv_obj_t *hint = lv_label_create(list);
        lv_label_set_text(hint,
            "Nenhum servidor salvo.\n"
            "Toque em '+ Novo' abaixo para cadastrar ou fazer acesso rapido.");
        lv_obj_set_style_text_font(hint, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(hint, lv_color_hex(0x94A3B8), 0);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(hint, 350);
    } else {
        for (size_t i = 0; i < s_hosts.size(); i++) {
            const auto &h = s_hosts[i];

            lv_obj_t *row = lv_obj_create(list);
            lv_obj_set_size(row, lv_pct(100), 62);
            lv_obj_set_style_bg_color(row, lv_color_hex(0x111827), 0);
            lv_obj_set_style_border_color(row, lv_color_hex(0x1E293B), 0);
            lv_obj_set_style_border_width(row, 1, 0);
            lv_obj_set_style_radius(row, 12, 0);
            lv_obj_set_style_pad_all(row, 4, 0);
            lv_obj_set_style_pad_column(row, 4, 0);
            lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

            // Area principal tocavel -> conecta no servidor
            lv_obj_t *btn_conn = lv_button_create(row);
            lv_obj_set_height(btn_conn, 52);
            lv_obj_set_flex_grow(btn_conn, 1);
            lv_obj_set_style_bg_opa(btn_conn, LV_OPA_TRANSP, 0);
            lv_obj_set_style_shadow_width(btn_conn, 0, 0);
            lv_obj_set_style_pad_all(btn_conn, 2, 0);
            lv_obj_set_user_data(btn_conn, reinterpret_cast<void *>(i));
            lv_obj_add_event_cb(btn_conn, [](lv_event_t *e) {
                auto idx = reinterpret_cast<size_t>(
                    lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_target(e))));
                if (idx < s_hosts.size()) {
                    if (!term_hal::wifi_is_connected()) {
                        if (s_lbl_wifi) {
                            lv_obj_set_style_text_color(s_lbl_wifi, lv_color_hex(0xF87171), 0);
                            lv_label_set_text(s_lbl_wifi, "Aguardando Wi-Fi conectar...");
                        }
                        return;
                    }
                    s_pending_cfg = s_hosts[idx];
                    s_ui_action = UiAction::OPEN_TERM;
                }
            }, LV_EVENT_CLICKED, nullptr);

            lv_obj_t *l1 = lv_label_create(btn_conn);
            lv_label_set_text(l1, h.name.c_str());
            lv_obj_set_style_text_font(l1, &lv_font_montserrat_16, 0);
            lv_obj_set_style_text_color(l1, lv_color_white(), 0);
            lv_label_set_long_mode(l1, LV_LABEL_LONG_DOT);
            lv_obj_set_width(l1, 240);
            lv_obj_align(l1, LV_ALIGN_TOP_LEFT, 4, 2);

            lv_obj_t *l2 = lv_label_create(btn_conn);
            char sub[96];
            snprintf(sub, sizeof(sub), "%s@%s:%d", h.user.c_str(), h.host.c_str(), h.port);
            lv_label_set_text(l2, sub);
            lv_obj_set_style_text_font(l2, &lv_font_montserrat_14, 0);
            lv_obj_set_style_text_color(l2, lv_color_hex(0x38BDF8), 0);
            lv_label_set_long_mode(l2, LV_LABEL_LONG_DOT);
            lv_obj_set_width(l2, 240);
            lv_obj_align(l2, LV_ALIGN_BOTTOM_LEFT, 4, -2);

            // Botao Editar
            lv_obj_t *btn_ed = lv_button_create(row);
            lv_obj_set_size(btn_ed, 40, 44);
            lv_obj_set_style_radius(btn_ed, 8, 0);
            lv_obj_set_style_bg_color(btn_ed, lv_color_hex(0x1E293B), 0);
            lv_obj_set_style_pad_all(btn_ed, 0, 0);
            lv_obj_set_user_data(btn_ed, reinterpret_cast<void *>(i));
            lv_obj_add_event_cb(btn_ed, [](lv_event_t *e) {
                auto idx = reinterpret_cast<size_t>(
                    lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_target(e))));
                if (idx < s_hosts.size()) {
                    s_editor_idx = static_cast<int>(idx);
                    s_ui_action = UiAction::OPEN_EDITOR;
                }
            }, LV_EVENT_CLICKED, nullptr);
            lv_obj_t *le = lv_label_create(btn_ed);
            lv_label_set_text(le, LV_SYMBOL_EDIT);
            lv_obj_set_style_text_color(le, lv_color_hex(0x38BDF8), 0);
            lv_obj_center(le);

            // Botao Excluir
            lv_obj_t *btn_del = lv_button_create(row);
            lv_obj_set_size(btn_del, 40, 44);
            lv_obj_set_style_radius(btn_del, 8, 0);
            lv_obj_set_style_bg_color(btn_del, lv_color_hex(0x7F1D1D), 0);
            lv_obj_set_style_pad_all(btn_del, 0, 0);
            lv_obj_set_user_data(btn_del, reinterpret_cast<void *>(i));
            lv_obj_add_event_cb(btn_del, [](lv_event_t *e) {
                auto idx = reinterpret_cast<size_t>(
                    lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_target(e))));
                if (idx < s_hosts.size() && s_del_ov && s_del_lbl) {
                    s_delete_idx = static_cast<int>(idx);
                    char msg[96];
                    snprintf(msg, sizeof(msg), "Excluir '%s'?", s_hosts[idx].name.c_str());
                    lv_label_set_text(s_del_lbl, msg);
                    lv_obj_remove_flag(s_del_ov, LV_OBJ_FLAG_HIDDEN);
                }
            }, LV_EVENT_CLICKED, nullptr);
            lv_obj_t *ld = lv_label_create(btn_del);
            lv_label_set_text(ld, LV_SYMBOL_TRASH);
            lv_obj_center(ld);
        }
    }

    // Rodape seguro acima das curvas inferiores (y = 408..452)
    lv_obj_t *foot = lv_obj_create(scr);
    lv_obj_set_size(foot, 330, 44);
    lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, -48);
    lv_obj_set_style_bg_opa(foot, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(foot, 0, 0);
    lv_obj_set_style_pad_all(foot, 0, 0);
    lv_obj_set_style_pad_column(foot, 10, 0);
    lv_obj_set_flex_flow(foot, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(foot, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *btn_new = lv_button_create(foot);
    lv_obj_set_height(btn_new, 42);
    lv_obj_set_flex_grow(btn_new, 1);
    lv_obj_set_style_radius(btn_new, 10, 0);
    lv_obj_set_style_bg_color(btn_new, lv_color_hex(0x059669), 0);
    lv_obj_add_event_cb(btn_new, [](lv_event_t *) {
        s_editor_idx = -1;
        s_ui_action = UiAction::OPEN_EDITOR;
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *ln = lv_label_create(btn_new);
    lv_label_set_text(ln, LV_SYMBOL_PLUS " Novo");
    lv_obj_set_style_text_font(ln, &lv_font_montserrat_16, 0);
    lv_obj_center(ln);

    lv_obj_t *btn_exit = lv_button_create(foot);
    lv_obj_set_height(btn_exit, 42);
    lv_obj_set_flex_grow(btn_exit, 1);
    lv_obj_set_style_radius(btn_exit, 10, 0);
    lv_obj_set_style_bg_color(btn_exit, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(btn_exit, [](lv_event_t *) {
        s_ui_action = UiAction::EXIT_FACTORY;
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *el = lv_label_create(btn_exit);
    lv_label_set_text(el, LV_SYMBOL_LEFT " Factory");
    lv_obj_set_style_text_font(el, &lv_font_montserrat_16, 0);
    lv_obj_center(el);

    // Modal de confirmacao de exclusao
    s_del_ov = lv_obj_create(scr);
    lv_obj_set_size(s_del_ov, 320, 146);
    lv_obj_center(s_del_ov);
    lv_obj_set_style_bg_color(s_del_ov, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_border_color(s_del_ov, lv_color_hex(0xEF4444), 0);
    lv_obj_set_style_border_width(s_del_ov, 2, 0);
    lv_obj_set_style_radius(s_del_ov, 14, 0);
    lv_obj_set_style_pad_all(s_del_ov, 14, 0);
    lv_obj_remove_flag(s_del_ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_del_ov, LV_OBJ_FLAG_HIDDEN);

    s_del_lbl = lv_label_create(s_del_ov);
    lv_label_set_text(s_del_lbl, "Excluir servidor?");
    lv_obj_set_style_text_font(s_del_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_del_lbl, lv_color_white(), 0);
    lv_obj_align(s_del_lbl, LV_ALIGN_TOP_MID, 0, 8);

    lv_obj_t *d_row = lv_obj_create(s_del_ov);
    lv_obj_set_size(d_row, 280, 42);
    lv_obj_align(d_row, LV_ALIGN_BOTTOM_MID, 0, -4);
    lv_obj_set_style_bg_opa(d_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(d_row, 0, 0);
    lv_obj_set_style_pad_all(d_row, 0, 0);
    lv_obj_set_style_pad_column(d_row, 10, 0);
    lv_obj_set_flex_flow(d_row, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(d_row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *b_canc = lv_button_create(d_row);
    lv_obj_set_height(b_canc, 38);
    lv_obj_set_flex_grow(b_canc, 1);
    lv_obj_set_style_bg_color(b_canc, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(b_canc, [](lv_event_t *) {
        s_delete_idx = -1;
        if (s_del_ov) lv_obj_add_flag(s_del_ov, LV_OBJ_FLAG_HIDDEN);
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *lc = lv_label_create(b_canc);
    lv_label_set_text(lc, "Cancelar");
    lv_obj_center(lc);

    lv_obj_t *b_conf = lv_button_create(d_row);
    lv_obj_set_height(b_conf, 38);
    lv_obj_set_flex_grow(b_conf, 1);
    lv_obj_set_style_bg_color(b_conf, lv_color_hex(0xDC2626), 0);
    lv_obj_add_event_cb(b_conf, [](lv_event_t *) {
        if (s_delete_idx >= 0 && s_delete_idx < static_cast<int>(s_hosts.size())) {
            s_hosts.erase(s_hosts.begin() + s_delete_idx);
            save_hosts_and_macros();
            s_delete_idx = -1;
            s_ui_action = UiAction::OPEN_HOSTS;
        }
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *lcf = lv_label_create(b_conf);
    lv_label_set_text(lcf, "Excluir");
    lv_obj_center(lcf);

    s_scr_hosts = scr;
    switch_screen_locked(scr);
    term_hal::display_unlock();
}

// ============================================================
// TELA 2: FORMULARIO MANUAL (NOVO / EDITAR / CONECTAR AVULSO)
// ============================================================
bool collect_editor_form(SshHostConfig &out, std::string &err)
{
    if (!s_ta_host || !s_ta_user || !s_ta_port || !s_ta_name || !s_ta_pass || !s_ta_key) {
        err = "Formulario indisponivel";
        return false;
    }
    out.host = trim_str(lv_textarea_get_text(s_ta_host));
    if (out.host.empty()) {
        err = "Informe o Host ou IP";
        return false;
    }
    out.user = trim_str(lv_textarea_get_text(s_ta_user));
    if (out.user.empty()) out.user = "root";

    out.name = trim_str(lv_textarea_get_text(s_ta_name));
    if (out.name.empty()) out.name = out.host;

    int p = atoi(lv_textarea_get_text(s_ta_port));
    out.port = (p > 0 && p <= 65535) ? p : 22;

    out.password = lv_textarea_get_text(s_ta_pass);
    out.key_path = trim_str(lv_textarea_get_text(s_ta_key));
    return true;
}

void save_editor_host_to_list(const SshHostConfig &cfg)
{
    if (s_editor_idx >= 0 && s_editor_idx < static_cast<int>(s_hosts.size())) {
        s_hosts[s_editor_idx] = cfg;
    } else {
        s_hosts.push_back(cfg);
    }
    save_hosts_and_macros();
}

void open_editor_screen(int edit_idx)
{
    if (!term_hal::display_lock(500)) return;

    SshHostConfig init_cfg;
    bool is_edit = (edit_idx >= 0 && edit_idx < static_cast<int>(s_hosts.size()));
    if (is_edit) {
        init_cfg = s_hosts[edit_idx];
    } else {
        init_cfg.port = 22;
    }

    lv_obj_t *scr = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // Cabecalho centralizado dentro da area reta superior
    lv_obj_t *top = lv_obj_create(scr);
    lv_obj_set_pos(top, kTopBarX, kTopBarY);
    lv_obj_set_size(top, kTopBarW, kTopBarH);
    lv_obj_set_style_bg_opa(top, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(top, 0, 0);
    lv_obj_set_style_pad_all(top, 0, 0);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(top, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(top);
    lv_label_set_text(title, is_edit ? "Editar Servidor" : "Novo Servidor SSH");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0x38BDF8), 0);

    lv_obj_t *btn_x = lv_button_create(top);
    lv_obj_set_size(btn_x, 34, 26);
    lv_obj_set_style_radius(btn_x, 6, 0);
    lv_obj_set_style_bg_color(btn_x, lv_color_hex(0x475569), 0);
    lv_obj_set_style_pad_all(btn_x, 0, 0);
    lv_obj_add_event_cb(btn_x, [](lv_event_t *) {
        s_ui_action = UiAction::OPEN_HOSTS;
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *lx = lv_label_create(btn_x);
    lv_label_set_text(lx, LV_SYMBOL_CLOSE);
    lv_obj_center(lx);

    // Formulario rolavel (y = 38..264)
    lv_obj_t *form = lv_obj_create(scr);
    lv_obj_set_pos(form, 18, 38);
    lv_obj_set_size(form, 374, 224);
    lv_obj_set_style_bg_opa(form, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(form, 0, 0);
    lv_obj_set_style_pad_all(form, 4, 0);
    lv_obj_set_style_pad_row(form, 6, 0);
    lv_obj_set_flex_flow(form, LV_FLEX_FLOW_COLUMN);

    s_ed_err = lv_label_create(form);
    lv_label_set_text(s_ed_err, "");
    lv_obj_set_style_text_font(s_ed_err, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_ed_err, lv_color_hex(0xF87171), 0);
    lv_obj_add_flag(s_ed_err, LV_OBJ_FLAG_HIDDEN);

    auto make_field = [&](const char *caption, const char *placeholder,
                          const char *initial, bool numeric) -> lv_obj_t * {
        lv_obj_t *row = lv_obj_create(form);
        lv_obj_set_size(row, lv_pct(100), 38);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, caption);
        lv_obj_set_width(lbl, 74);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0x94A3B8), 0);

        lv_obj_t *ta = lv_textarea_create(row);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_placeholder_text(ta, placeholder);
        if (initial && initial[0]) lv_textarea_set_text(ta, initial);
        if (numeric) lv_textarea_set_accepted_chars(ta, "0123456789");
        lv_obj_set_height(ta, 36);
        lv_obj_set_flex_grow(ta, 1);

        lv_obj_set_style_bg_color(ta, lv_color_hex(0x0F172A), LV_PART_MAIN);
        lv_obj_set_style_text_color(ta, lv_color_hex(0xF8FAFC), LV_PART_MAIN);
        lv_obj_set_style_text_font(ta, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_border_color(ta, lv_color_hex(0x334155), LV_PART_MAIN);
        lv_obj_set_style_border_width(ta, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(ta, 8, LV_PART_MAIN);
        lv_obj_set_style_pad_ver(ta, 6, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(ta, 8, LV_PART_MAIN);
        lv_obj_set_style_border_color(ta, lv_color_hex(0x38BDF8), lv_sel(LV_PART_MAIN, LV_STATE_FOCUSED));
        lv_obj_set_style_border_color(ta, lv_color_hex(0x38BDF8), lv_sel(LV_PART_CURSOR, LV_STATE_FOCUSED));

        lv_obj_set_user_data(ta, reinterpret_cast<void *>(numeric ? 1 : 0));
        lv_obj_add_event_cb(ta, [](lv_event_t *e) {
            lv_obj_t *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
            bool is_num = (reinterpret_cast<uintptr_t>(lv_obj_get_user_data(target)) != 0);
            if (s_ed_kb) {
                lv_keyboard_set_textarea(s_ed_kb, target);
                lv_keyboard_set_mode(s_ed_kb, is_num ? LV_KEYBOARD_MODE_NUMBER
                                                     : LV_KEYBOARD_MODE_TEXT_LOWER);
            }
            lv_obj_scroll_to_view(target, LV_ANIM_OFF);
        }, LV_EVENT_FOCUSED, nullptr);

        return ta;
    };

    char port_s[12];
    snprintf(port_s, sizeof(port_s), "%d", init_cfg.port > 0 ? init_cfg.port : 22);

    s_ta_name = make_field("Nome",    "Ex: Servidor Casa",      init_cfg.name.c_str(),     false);
    s_ta_host = make_field("Host/IP", "192.168.0.100",          init_cfg.host.c_str(),     false);
    s_ta_port = make_field("Porta",   "22",                     port_s,                    true);
    s_ta_user = make_field("Usuario", "lucas",                  init_cfg.user.c_str(),     false);
    s_ta_pass = make_field("Senha",   "senha SSH",              init_cfg.password.c_str(), false);
    s_ta_key  = make_field("Chave",   "/sdcard/ssh/id_ed25519", init_cfg.key_path.c_str(), false);

    // Barra de acoes (y = 266..296): Abrir (avulso) | Salvar | Salvar+Ir
    lv_obj_t *act = lv_obj_create(scr);
    lv_obj_set_pos(act, 14, 266);
    lv_obj_set_size(act, 382, 30);
    lv_obj_set_style_bg_opa(act, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(act, 0, 0);
    lv_obj_set_style_pad_all(act, 0, 0);
    lv_obj_set_style_pad_column(act, 6, 0);
    lv_obj_set_flex_flow(act, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(act, LV_OBJ_FLAG_SCROLLABLE);

    auto add_act_btn = [&](const char *txt, uint32_t col, lv_event_cb_t cb) {
        lv_obj_t *b = lv_button_create(act);
        lv_obj_set_height(b, 28);
        lv_obj_set_flex_grow(b, 1);
        lv_obj_set_style_radius(b, 7, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(col), 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_center(l);
    };

    auto show_form_err = [](const std::string &msg) {
        if (s_ed_err) {
            lv_label_set_text(s_ed_err, msg.c_str());
            lv_obj_remove_flag(s_ed_err, LV_OBJ_FLAG_HIDDEN);
            lv_obj_scroll_to_view(s_ed_err, LV_ANIM_OFF);
        }
    };

    add_act_btn("Conectar", 0x0284C7, [](lv_event_t *) {
        SshHostConfig cfg;
        std::string err;
        if (!collect_editor_form(cfg, err)) {
            if (s_ed_err) {
                lv_label_set_text(s_ed_err, err.c_str());
                lv_obj_remove_flag(s_ed_err, LV_OBJ_FLAG_HIDDEN);
                lv_obj_scroll_to_view(s_ed_err, LV_ANIM_OFF);
            }
            return;
        }
        if (!term_hal::wifi_is_connected()) {
            if (s_ed_err) {
                lv_label_set_text(s_ed_err, "Wi-Fi desconectado!");
                lv_obj_remove_flag(s_ed_err, LV_OBJ_FLAG_HIDDEN);
                lv_obj_scroll_to_view(s_ed_err, LV_ANIM_OFF);
            }
            return;
        }
        s_pending_cfg = cfg;
        s_ui_action = UiAction::OPEN_TERM;
    });

    add_act_btn("Salvar", 0x4F46E5, [](lv_event_t *) {
        SshHostConfig cfg;
        std::string err;
        if (!collect_editor_form(cfg, err)) {
            if (s_ed_err) {
                lv_label_set_text(s_ed_err, err.c_str());
                lv_obj_remove_flag(s_ed_err, LV_OBJ_FLAG_HIDDEN);
                lv_obj_scroll_to_view(s_ed_err, LV_ANIM_OFF);
            }
            return;
        }
        save_editor_host_to_list(cfg);
        s_ui_action = UiAction::OPEN_HOSTS;
    });

    add_act_btn("Salvar+Ir", 0x059669, [](lv_event_t *) {
        SshHostConfig cfg;
        std::string err;
        if (!collect_editor_form(cfg, err)) {
            if (s_ed_err) {
                lv_label_set_text(s_ed_err, err.c_str());
                lv_obj_remove_flag(s_ed_err, LV_OBJ_FLAG_HIDDEN);
                lv_obj_scroll_to_view(s_ed_err, LV_ANIM_OFF);
            }
            return;
        }
        save_editor_host_to_list(cfg);
        if (!term_hal::wifi_is_connected()) {
            s_ui_action = UiAction::OPEN_HOSTS;
            return;
        }
        s_pending_cfg = cfg;
        s_ui_action = UiAction::OPEN_TERM;
    });
    (void)show_form_err;

    // Teclado escuro AMOLED elevado das curvas inferiores
    s_ed_kb = lv_keyboard_create(scr);
    lv_obj_set_size(s_ed_kb, kKbW, kKbH);
    lv_obj_align(s_ed_kb, LV_ALIGN_TOP_MID, 0, kKbY);
    lv_keyboard_set_mode(s_ed_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_textarea(s_ed_kb, s_ta_host);
    apply_dark_keyboard_style(s_ed_kb);

    s_scr_editor = scr;
    switch_screen_locked(scr);
    term_hal::display_unlock();
}

// ============================================================
// TELA 3: TERMINAL INTERATIVO VT100 + TECLADO ESCURO + MACROS
// ============================================================
void build_terminal_screen(const std::string &host_title)
{
    if (!term_hal::display_lock(500)) return;

    lv_obj_t *scr = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // Barra superior centralizada dentro da area reta (sem corte nas curvas!)
    lv_obj_t *top = lv_obj_create(scr);
    lv_obj_set_pos(top, kTopBarX, kTopBarY);
    lv_obj_set_size(top, kTopBarW, kTopBarH);
    lv_obj_set_style_bg_color(top, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_radius(top, 8, 0);
    lv_obj_set_style_border_width(top, 0, 0);
    lv_obj_set_style_pad_hor(top, 4, 0);
    lv_obj_set_style_pad_ver(top, 1, 0);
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
        lv_obj_set_size(b, w, 22);
        lv_obj_set_style_radius(b, 5, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(col), 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_center(l);
        return b;
    };

    s_btn_font = make_top_btn(s_large_font ? "8x16" : "8x8", 0x1E293B, 42, [](lv_event_t *) {
        s_large_font = !s_large_font;
        lv_label_set_text(lv_obj_get_child(s_btn_font, 0), s_large_font ? "8x16" : "8x8");
        apply_terminal_geometry();
    });

    make_top_btn("KB", 0x0369A1, 32, [](lv_event_t *) {
        s_kb_visible = !s_kb_visible;
        apply_terminal_geometry();
    });

    make_top_btn("CMD", 0x4F46E5, 42, [](lv_event_t *) {
        if (s_macro_ov) {
            if (lv_obj_has_flag(s_macro_ov, LV_OBJ_FLAG_HIDDEN))
                lv_obj_remove_flag(s_macro_ov, LV_OBJ_FLAG_HIDDEN);
            else
                lv_obj_add_flag(s_macro_ov, LV_OBJ_FLAG_HIDDEN);
        }
    });

    make_top_btn("X", 0x991B1B, 28, [](lv_event_t *) {
        s_ui_action = UiAction::OPEN_HOSTS;
    });

    // Canvas do Terminal VT100 (alinhado dentro das margens laterais)
    s_canvas = lv_canvas_create(scr);
    lv_obj_set_pos(s_canvas, kCanvasX, kCanvasY);
    lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_canvas, [](lv_event_t *) {
        lv_indev_t *indev = lv_indev_active();
        if (!indev) return;
        lv_dir_t dir = lv_indev_get_gesture_dir(indev);
        std::lock_guard<std::mutex> lk(s_term_mtx);
        if (!s_term) return;
        if (dir == LV_DIR_BOTTOM) s_term->scrollView(6);
        else if (dir == LV_DIR_TOP) s_term->scrollView(-6);
    }, LV_EVENT_GESTURE, nullptr);

    // Barra compacta de teclas especiais (24 px, 4 px livres abaixo do canvas)
    s_sp_bar = lv_obj_create(scr);
    lv_obj_set_pos(s_sp_bar, 10, kSpBarY);
    lv_obj_set_size(s_sp_bar, 390, kSpBarH);
    lv_obj_set_style_bg_opa(s_sp_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_sp_bar, 0, 0);
    lv_obj_set_style_pad_all(s_sp_bar, 0, 0);
    lv_obj_set_style_pad_column(s_sp_bar, 3, 0);
    lv_obj_set_flex_flow(s_sp_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_sp_bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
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
        lv_obj_set_height(b, 22);
        lv_obj_set_flex_grow(b, 1);
        lv_obj_set_style_radius(b, 5, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x1E293B), 0);
        lv_obj_set_style_border_color(b, lv_color_hex(0x334155), 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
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
        lv_obj_set_style_text_color(l, lv_color_hex(0xF8FAFC), 0);
        lv_obj_center(l);
    }

    // Teclado virtual com tema escuro AMOLED e margem inferior segura
    s_kb = lv_keyboard_create(scr);
    lv_obj_set_size(s_kb, kKbW, kKbH);
    lv_obj_align(s_kb, LV_ALIGN_TOP_MID, 0, kKbY);
    lv_keyboard_set_mode(s_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    apply_dark_keyboard_style(s_kb);
    lv_obj_add_event_cb(s_kb, [](lv_event_t *e) {
        lv_obj_t *kb = static_cast<lv_obj_t *>(lv_event_get_target(e));
        uint32_t id = lv_buttonmatrix_get_selected_button(kb);
        if (id == LV_BUTTONMATRIX_BUTTON_NONE) return;
        const char *txt = lv_buttonmatrix_get_button_text(kb, id);
        if (!txt || !txt[0]) return;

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

    // Pop-up de Macros
    s_macro_ov = lv_obj_create(scr);
    lv_obj_set_size(s_macro_ov, 320, 250);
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

    s_scr_term = scr;
    apply_terminal_geometry();
    switch_screen_locked(scr);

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

void close_ssh_session_if_active(void)
{
    if (s_scr_term || s_ssh.state() != SshState::DISCONNECTED) {
        s_ssh.disconnect();
        if (term_hal::display_lock(200)) {
            if (s_ui_timer) {
                lv_timer_delete(s_ui_timer);
                s_ui_timer = nullptr;
            }
            term_hal::display_unlock();
        }
    }
}

} // namespace

extern "C" void app_main(void)
{
    term_hal::arm_factory_fallback_boot();

    ESP_LOGI(kTag, "Iniciando apt_ssh...");
    if (!term_hal::init()) {
        term_hal::reboot_to_factory();
    }

    apt_splash::SplashScreen splash;
    if (term_hal::display_lock(500)) {
        splash.show({
            .app_id          = "ssh",
            .title           = "SSH Client",
            .subtitle        = "Terminal VT100",
            .fallback_symbol = LV_SYMBOL_CALL,
            .accent_hex      = 0x38BDF8,
            .min_duration_ms = 1300,
        });
        term_hal::display_unlock();
    }

    // Carrega hosts e ja dispara a conexao Wi-Fi enquanto a splash esta na tela
    load_hosts_and_macros();
    bool wifi_started = term_hal::wifi_start_saved();

    splash.waitRemaining();
    open_hosts_screen();
    if (term_hal::display_lock(300)) {
        splash.cleanup();
        term_hal::display_unlock();
    }
    bool last_wifi = !term_hal::wifi_is_connected();

    while (true) {
        // Executa transicoes de tela fora dos callbacks de clique do LVGL
        if (s_ui_action != UiAction::NONE) {
            UiAction act = s_ui_action;
            s_ui_action = UiAction::NONE;

            if (act == UiAction::EXIT_FACTORY) {
                close_ssh_session_if_active();
                term_hal::reboot_to_factory();
            } else if (act == UiAction::OPEN_HOSTS) {
                close_ssh_session_if_active();
                load_hosts_and_macros();
                open_hosts_screen();
                last_wifi = !term_hal::wifi_is_connected();
            } else if (act == UiAction::OPEN_EDITOR) {
                close_ssh_session_if_active();
                open_editor_screen(s_editor_idx);
            } else if (act == UiAction::OPEN_TERM) {
                start_ssh_session(s_pending_cfg);
            }
        }

        // Atualiza barra de status do Wi-Fi quando na tela de Hosts
        if (s_scr_hosts && s_active_scr == s_scr_hosts && s_lbl_wifi) {
            bool cur_w = term_hal::wifi_is_connected();
            if (cur_w != last_wifi) {
                last_wifi = cur_w;
                if (term_hal::display_lock(80)) {
                    char wbuf[96];
                    if (cur_w) {
                        snprintf(wbuf, sizeof(wbuf), "Wi-Fi: %s (%s) | %u%%",
                                 term_hal::wifi_get_ssid().c_str(),
                                 term_hal::wifi_get_ip().c_str(),
                                 (unsigned)term_hal::get_battery_percent());
                        lv_obj_set_style_text_color(s_lbl_wifi, lv_color_hex(0x34D399), 0);
                    } else if (!wifi_started) {
                        snprintf(wbuf, sizeof(wbuf), "Sem Wi-Fi salvo! Conecte no Factory OS.");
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

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}