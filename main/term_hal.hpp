#pragma once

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

} // namespace term_hal