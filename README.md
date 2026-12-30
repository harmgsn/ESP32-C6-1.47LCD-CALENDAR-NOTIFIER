# ESP32-C6 Google Calendar Meeting Notifier

Firmware for the **Waveshare ESP32-C6-LCD-1.47** (172×320 ST7789) that displays your upcoming Google Calendar meetings and **flashes white-to-black** starting 1 minute before a meeting begins.

## Features
- Connects to your Wi-Fi network with a custom **hostname** (DHCP + mDNS `<hostname>.local`).
- Syncs local time via NTP.
- Polls your Google Calendar via a free **Google Apps Script** JSON endpoint (no OAuth token management on the ESP32).
- Displays the next meeting with a live countdown plus upcoming meetings.
- Flashes **WHITE ↔ BLACK** starting 60 seconds before a meeting starts.

## Setup

### 1. Get Your Google Calendar Secret iCal URL (Works with Advanced Protection)
1. Open [calendar.google.com](https://calendar.google.com) on a computer.
2. Click the **gear icon → Settings**.
3. On the left sidebar under **Settings for my calendars**, click your calendar.
4. Scroll to **Integrate calendar** and copy **Secret address in iCal format** (a URL ending in `/basic.ics`).

### 2. Configure Wi-Fi, Hostname, and Calendar URL
Edit `include/config.h`:
- `WIFI_SSID` / `WIFI_PASSWORD` — your Wi-Fi credentials.
- `DEVICE_HOSTNAME` — the hostname shown on your network (e.g. `"meeting-display"`).
- `CALENDAR_ICS_URL` — the Secret iCal URL from Step 1.
- `TZ_INFO` — your POSIX timezone string (defaults to US Central `CST6CDT,M3.2.0,M11.1.0`).

### 3. Build & Flash with PlatformIO
Open the `esp32-c6-calendar-notifier` folder in VS Code with the **PlatformIO** extension and click **Upload**, or run from a terminal:

```bash
cd esp32-c6-calendar-notifier
pio run -t upload
pio device monitor
```
