#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace term_hal {

void arm_factory_fallback_boot(void);
void reboot_to_factory(void);

bool init(void);
bool sd_is_mounted(void);

int  screen_width(void);
int  screen_height(void);
bool display_lock(uint32_t timeout_ms);
void display_unlock(void);
void display_set_brightness(uint8_t percent);

uint8_t get_battery_percent(void);
void    haptic_click(void);
bool    poll_hw_button(void);

// Wi-Fi herdado automaticamente da NVS/SD do apt_factory
bool        wifi_start_saved(void);
bool        wifi_is_connected(void);
std::string wifi_get_ip(void);
std::string wifi_get_ssid(void);

// Teclado externo ESP-NOW (compartilha o Wi-Fi STA ja ativo)
bool   ext_kb_is_enabled(void);
bool   ext_kb_set_enabled(bool enable);
void   ext_kb_start_pairing(uint32_t timeout_ms = 15000);
bool   ext_kb_is_pairing(void);
bool   ext_kb_is_connected(void);
size_t ext_kb_pop_keys(uint8_t *out, size_t max_len);
void   ext_kb_set_status(const char *app_tag, bool in_menu);

} // namespace term_hal
