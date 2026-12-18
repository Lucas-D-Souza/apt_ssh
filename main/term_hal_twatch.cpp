#include "term_hal.hpp"

#include <cstdio>
#include <cstring>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "apt_ctrl.hpp"
#include "bsp_twatch_ultra.hpp"

namespace {

constexpr const char *kTag         = "TermHalTW";
constexpr const char *kWifiNvsNs   = "twatch_wifi";
constexpr const char *kSdWifiJson  = "/sdcard/config/wifi.json";

bool        s_wifi_inited    = false;
bool        s_wifi_connected = false;
std::string s_wifi_ip;
std::string s_wifi_ssid;

void wifi_event_handler(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            esp_wifi_connect();
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            s_wifi_connected = false;
            s_wifi_ip.clear();
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto *ev = static_cast<ip_event_got_ip_t *>(data);
        char ip_buf[20];
        snprintf(ip_buf, sizeof(ip_buf), IPSTR, IP2STR(&ev->ip_info.ip));
        s_wifi_ip = ip_buf;
        s_wifi_connected = true;
        if (apt_ctrl::is_running()) {
            esp_wifi_set_ps(WIFI_PS_NONE);
        }
        ESP_LOGI(kTag, "Wi-Fi conectado! IP: %s", ip_buf);
    }
}

bool load_saved_wifi_creds(std::string &out_ssid, std::string &out_pass)
{
    // 1. Tenta ultima rede usada no apt_factory via NVS
    nvs_handle_t h = 0;
    if (nvs_open(kWifiNvsNs, NVS_READONLY, &h) == ESP_OK) {
        auto read_str = [&](const char *key, std::string &dst) {
            size_t len = 0;
            dst.clear();
            if (nvs_get_str(h, key, nullptr, &len) == ESP_OK && len > 1) {
                dst.resize(len - 1);
                if (nvs_get_str(h, key, dst.data(), &len) != ESP_OK) dst.clear();
            }
        };
        read_str("last_ssid", out_ssid);
        read_str("last_pass", out_pass);
        nvs_close(h);
        if (!out_ssid.empty()) return true;
    }

    // 2. Fallback: primeira rede em /sdcard/config/wifi.json
    if (!bsp_sd_is_mounted()) return false;
    FILE *f = fopen(kSdWifiJson, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 32768) {
        fclose(f);
        return false;
    }
    std::string raw(static_cast<size_t>(sz), '\0');
    size_t rd = fread(raw.data(), 1, static_cast<size_t>(sz), f);
    fclose(f);
    raw.resize(rd);

    cJSON *root = cJSON_Parse(raw.c_str());
    if (!root) return false;

    cJSON *arr = cJSON_IsArray(root) ? root : cJSON_GetObjectItemCaseSensitive(root, "networks");
    cJSON *item = (arr && cJSON_IsArray(arr)) ? cJSON_GetArrayItem(arr, 0) : root;
    if (item && cJSON_IsObject(item)) {
        cJSON *js = cJSON_GetObjectItemCaseSensitive(item, "ssid");
        cJSON *jp = cJSON_GetObjectItemCaseSensitive(item, "pass");
        if (!jp) jp = cJSON_GetObjectItemCaseSensitive(item, "password");
        if (cJSON_IsString(js) && js->valuestring && js->valuestring[0]) {
            out_ssid = js->valuestring;
            out_pass = (cJSON_IsString(jp) && jp->valuestring) ? jp->valuestring : "";
        }
    }
    cJSON_Delete(root);
    return !out_ssid.empty();
}

} // namespace

namespace term_hal {

void arm_factory_fallback_boot(void)
{
    const esp_partition_t *fpart = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
    if (fpart) {
        esp_err_t err = esp_ota_set_boot_partition(fpart);
        ESP_LOGI(kTag, "Fallback de boot -> factory (%s)", esp_err_to_name(err));
    }
}

void reboot_to_factory(void)
{
    apt_ctrl::deinit();
    arm_factory_fallback_boot();
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_restart();
}

bool init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    if (!bsp_init()) return false;
    bsp_display_set_brightness(80);
    return true;
}

bool sd_is_mounted(void)      { return bsp_sd_is_mounted(); }
int  screen_width(void)       { return 410; }
int  screen_height(void)      { return 502; }
bool display_lock(uint32_t t) { return bsp_display_lock(t); }
void display_unlock(void)     { bsp_display_unlock(); }

void display_set_brightness(uint8_t percent) { bsp_display_set_brightness(percent); }

uint8_t get_battery_percent(void)
{
    BspBatteryInfo info = {};
    return bsp_get_battery_info(info) ? info.percent : 100;
}

void haptic_click(void)       { bsp_haptic_play(BspHapticEffect::CLICK_LIGHT); }
bool poll_hw_button(void)     { return bsp_poll_pmu_short_press(); }

bool wifi_start_saved(void)
{
    std::string ssid, pass;
    if (!load_saved_wifi_creds(ssid, pass)) {
        ESP_LOGW(kTag, "Nenhuma credencial Wi-Fi encontrada na NVS/SD");
        return false;
    }

    if (!s_wifi_inited) {
        ESP_ERROR_CHECK(esp_netif_init());
        ESP_ERROR_CHECK(esp_event_loop_create_default());
        esp_netif_create_default_wifi_sta();

        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, nullptr));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, nullptr));
        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        s_wifi_inited = true;
    }

    wifi_config_t wcfg = {};
    snprintf(reinterpret_cast<char *>(wcfg.sta.ssid), sizeof(wcfg.sta.ssid), "%s", ssid.c_str());
    snprintf(reinterpret_cast<char *>(wcfg.sta.password), sizeof(wcfg.sta.password), "%s", pass.c_str());
    wcfg.sta.threshold.authmode = pass.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;

    s_wifi_ssid = ssid;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    // Se o teclado/controle externo estiver habilitado na NVS, sobe ESP-NOW compartilhando o STA
    if (apt_ctrl::get_saved_enabled()) {
        esp_wifi_set_ps(WIFI_PS_NONE);
        apt_ctrl::init(false);
    }

    ESP_LOGI(kTag, "Conectando ao Wi-Fi salvo: %s", ssid.c_str());
    return true;
}

bool        wifi_is_connected(void) { return s_wifi_connected; }
std::string wifi_get_ip(void)       { return s_wifi_ip; }
std::string wifi_get_ssid(void)     { return s_wifi_ssid; }

bool ext_kb_is_enabled(void)
{
    return apt_ctrl::is_running();
}

bool ext_kb_set_enabled(bool enable)
{
    apt_ctrl::set_saved_enabled(enable);
    if (enable) {
        if (s_wifi_inited) {
            esp_wifi_set_ps(WIFI_PS_NONE);
            return apt_ctrl::init(false);
        }
        return apt_ctrl::init(true);
    }
    apt_ctrl::deinit();
    if (s_wifi_inited) {
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    }
    return true;
}

void ext_kb_start_pairing(uint32_t timeout_ms)
{
    if (!apt_ctrl::is_running()) {
        ext_kb_set_enabled(true);
    }
    apt_ctrl::start_pairing(timeout_ms);
}

bool ext_kb_is_pairing(void)
{
    return apt_ctrl::is_pairing();
}

bool ext_kb_is_connected(void)
{
    return apt_ctrl::is_connected();
}

size_t ext_kb_pop_keys(uint8_t *out, size_t max_len)
{
    return apt_ctrl::pop_keys(out, max_len);
}

void ext_kb_set_status(const char *app_tag, bool in_menu)
{
    apt_ctrl::set_telemetry(APT_WATCH_MODE_SSH, app_tag, get_battery_percent(), in_menu);
}

} // namespace term_hal
