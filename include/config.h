#pragma once

// =============================================================================
// Wi-Fi & Network Configuration
// =============================================================================
#define WIFI_SSID        "YOUR_WIFI_SSID"
#define WIFI_PASSWORD    "YOUR_WIFI_PASSWORD"

// Hostname shown in your router's DHCP table and reachable via <hostname>.local
#define DEVICE_HOSTNAME  "desk-calendar"

// =============================================================================
// Google Calendar (Secret iCal .ics URL — works with Advanced Protection)
// =============================================================================
// In Google Calendar (web):
//   Settings -> [Your Calendar] -> Integrate calendar ->
//   "Secret address in iCal format" (ends in /basic.ics)
#define CALENDAR_ICS_URL "https://calendar.google.com/calendar/ical/YOUR_CALENDAR_ID/private-YOUR_SECRET_KEY/basic.ics"

// How often to fetch updated calendar events (milliseconds)
// 10 minutes (600 seconds)
#define CALENDAR_POLL_INTERVAL_MS 600000UL

// =============================================================================
// Meeting Alert / Flash Behavior
// =============================================================================
// Start flashing this many seconds before a meeting's start time (60 = 1 min)
#define ALERT_BEFORE_SECONDS 60

// How fast the screen alternates between WHITE and BLACK during alert (ms)
#define FLASH_INTERVAL_MS    400

// =============================================================================
// UniFi Doorbell Webhook Alert
// =============================================================================
// Endpoint: http://<ESP32_IP>/doorbell (accepts GET or POST)
#define DOORBELL_FLASH_DURATION_MS 15000UL // 15 seconds
#define DOORBELL_FLASH_INTERVAL_MS 350     // BLUE <-> WHITE toggle speed (ms)

// =============================================================================
// Time & Timezone (POSIX TZ format)
// =============================================================================
// Examples:
//   US Central:  "CST6CDT,M3.2.0,M11.1.0"
//   US Eastern:  "EST5EDT,M3.2.0,M11.1.0"
//   US Mountain: "MST7MDT,M3.2.0,M11.1.0"
//   US Pacific:  "PST8PDT,M3.2.0,M11.1.0"
//   UTC:         "UTC0"
#define NTP_SERVER "pool.ntp.org"
#define TZ_INFO    "CST6CDT,M3.2.0,M11.1.0"

// =============================================================================
// Display Settings (Waveshare ESP32-C6-LCD-1.47, ST7789 172x320)
// =============================================================================
// Rotation: 1 = landscape (320x172), 3 = landscape flipped, 0/2 = portrait
#define SCREEN_ROTATION      1
#define BACKLIGHT_BRIGHTNESS 220  // 0 (off) to 255 (full brightness)
