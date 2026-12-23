# Pull Request: Added mDNS and WiFi settings using #define

## Summary

This change adds compile-time and runtime configuration support for WiFi and mDNS on the supported network-enabled MCU implementations.

The WiFi SSID, password, hostname, mode, startup state, and OTA password can now be configured through `#define` values. Runtime settings are restored to these defaults when settings are erased, and mDNS can be enabled through `ENABLE_mDNS`.

## Changes

- Added default compile-time definitions for `WIFI_SSID` and `WIFI_PASS`.
- Added `WIFI_HOST`, `WIFI_MODE`, `WIFI_ON`, `OTA_PASS`, and `ENABLE_mDNS` support for network-enabled MCUs.
- Added a stored hostname field to WiFi settings.
- Added mDNS startup, shutdown, status reporting, and periodic update handling.
- Updated access-point SSID handling to use `WIFI_SSID` instead of `BOARD_NAME`.
- Separated OTA authentication password configuration from the WiFi password.
- Updated WiFi settings reset behavior to restore the compile-time defaults instead of deleting settings.
- Updated settings erase event handling so external WiFi settings can restore defaults when settings are erased.
- Updated the ESP32, ESP8266, RP2040, and RP2350 Arduino implementations.

## Configuration

Override the defaults from `cnc_hal_overrides.h` or another included configuration file:

```c
#define WIFI_SSID "My CNC"
#define WIFI_PASS "wifi-password"
#define WIFI_HOST "ucnc"
#define OTA_PASS "ota-password"
#define WIFI_MODE 1
#define WIFI_ON 1
#define ENABLE_mDNS
```

`WIFI_MODE` uses the MCU WiFi implementation values:

- `0`: WiFi off
- `1`: Station mode
- `2`: Access-point mode

`WIFI_HOST` defaults to `BOARD_NAME`, while `WIFI_SSID` and `WIFI_PASS` default to `BOARD_NAME` and `"pass"` respectively.

## Affected Areas

- ESP32 WiFi and mDNS implementation
- ESP8266 WiFi and mDNS implementation
- RP2040 WiFi and mDNS implementation
- RP2350 WiFi and mDNS implementation
- Extended settings erase handling
- HAL configuration helpers
- Build configuration

## Testing

- Verify the ESP32, ESP8266, RP2040, and RP2350 builds that enable WiFi.
- Verify station mode connects using the configured SSID and WiFi password.
- Verify access-point mode uses the configured SSID and WiFi password.
- Verify the configured hostname is applied.
- With `ENABLE_mDNS`, verify that the configured hostname is reachable over mDNS.
- Verify OTA authentication uses `OTA_PASS`.
- Verify full settings erase restores compile-time WiFi defaults.
- Verify `WIFI $ RESET` restores compile-time WiFi defaults.
