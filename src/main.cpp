#include <Arduino.h>
#include <WiFi.h>
#include <esp_netif.h>
#include <ESPmDNS.h>
#include <WebServer.h>
#include <Preferences.h>
#include <SPI.h>
#include <SD.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Arduino_GFX_Library.h>
#include <time.h>
#include "config.h"

#ifndef BLACK
#define BLACK  0x0000
#endif
#ifndef WHITE
#define WHITE  0xFFFF
#endif
#ifndef RED
#define RED    0xF800
#endif
#ifndef YELLOW
#define YELLOW 0xFFE0
#endif
#ifndef BLUE
#define BLUE   0x001F
#endif

// =============================================================================
// Waveshare ESP32-C6-LCD-1.47 (ST7789 172x320) Pinout
// =============================================================================
#define LCD_MOSI 6
#define LCD_SCLK 7
#define LCD_CS   14
#define LCD_DC   15
#define LCD_RST  21
#define LCD_BL   22

// Onboard MicroSD card slot (shares MOSI=6, SCLK=7 with LCD)
#define SD_CS    4
#define SD_MISO  5

bool sdAvailable = false;
uint64_t storedIcsHash = 0;
size_t storedIcsSize = 0;

// Shared hardware SPI bus so LCD (CS=14) and MicroSD (CS=4) coexist cleanly
Arduino_DataBus *bus = new Arduino_HWSPI(LCD_DC, LCD_CS, LCD_SCLK, LCD_MOSI, SD_MISO, &SPI, true);

// 172x320 ST7789 panel requires col_offset1 = 34 AND col_offset2 = 34
Arduino_GFX *gfx = new Arduino_ST7789(
    bus,
    LCD_RST,
    SCREEN_ROTATION,
    true,   // IPS
    172,    // native width
    320,    // native height
    34,     // col_offset1
    0,      // row_offset1
    34,     // col_offset2 (prevents static strip in landscape rotation)
    0       // row_offset2
);

// =============================================================================
// Data Structures & State
// =============================================================================
struct CalendarEvent {
  String title;
  time_t startEpoch;
  time_t endEpoch;
};

static const int MAX_EVENTS = 6;
CalendarEvent events[MAX_EVENTS];
int eventCount = 0;

static const int MAX_OOTO = 4;
CalendarEvent ootoEvents[MAX_OOTO];
int ootoCount = 0;
bool lastOotoActive = false;

unsigned long lastPollMs = 0;
unsigned long lastUiUpdateMs = 0;
unsigned long lastFlashToggleMs = 0;

bool flashWhiteState = false;
bool wasFlashing = false;
bool uiNeedsFullRedraw = true;
int lastNextIdx = -2;
String lastClockStr = "";
String lastCountdownStr = "";
String lastError = "";

WebServer server(80);
unsigned long doorbellAlertUntilMs = 0;
unsigned long lastDoorbellToggleMs = 0;
bool doorbellBlueState = false;
bool wasDoorbellFlashing = false;

// =============================================================================
// Time & Formatting Helpers
// =============================================================================
// Convert UTC struct tm to epoch seconds (portable replacement for timegm)
time_t utcTmToEpoch(struct tm *t) {
  int y = t->tm_year + 1900;
  int m = t->tm_mon + 1;
  int d = t->tm_mday;
  if (m <= 2) {
    y -= 1;
    m += 12;
  }
  long days = 365L * y + y / 4 - y / 100 + y / 400 + (153L * m - 457) / 5 + d - 719469;
  return (time_t)days * 86400L + t->tm_hour * 3600L + t->tm_min * 60L + t->tm_sec;
}

// Map common IANA/Windows TZID names to POSIX TZ strings
const char *tzidToPosix(const String &tzid) {
  if (tzid.length() == 0) return nullptr;
  if (tzid.indexOf("New_York") >= 0 || tzid.indexOf("Eastern") >= 0 ||
      tzid.indexOf("Toronto") >= 0 || tzid.indexOf("Detroit") >= 0) {
    return "EST5EDT,M3.2.0,M11.1.0";
  }
  if (tzid.indexOf("Chicago") >= 0 || tzid.indexOf("Central") >= 0 ||
      tzid.indexOf("Winnipeg") >= 0) {
    return "CST6CDT,M3.2.0,M11.1.0";
  }
  if (tzid.indexOf("Phoenix") >= 0 || tzid.indexOf("Arizona") >= 0) {
    return "MST7";
  }
  if (tzid.indexOf("Denver") >= 0 || tzid.indexOf("Mountain") >= 0 ||
      tzid.indexOf("Edmonton") >= 0) {
    return "MST7MDT,M3.2.0,M11.1.0";
  }
  if (tzid.indexOf("Los_Angeles") >= 0 || tzid.indexOf("Pacific") >= 0 ||
      tzid.indexOf("Vancouver") >= 0) {
    return "PST8PDT,M3.2.0,M11.1.0";
  }
  if (tzid == "UTC" || tzid == "GMT" || tzid.indexOf("Etc/UTC") >= 0 || tzid.indexOf("Etc/GMT") >= 0) {
    return "UTC0";
  }
  return nullptr;
}

String extractTzid(const String &line) {
  int tzIdx = line.indexOf("TZID=");
  if (tzIdx < 0) return "";
  int colon = line.indexOf(':', tzIdx);
  if (colon < 0) return "";
  int semi = line.indexOf(';', tzIdx);
  int endIdx = (semi > 0 && semi < colon) ? semi : colon;
  String tz = line.substring(tzIdx + 5, endIdx);
  tz.replace("\"", "");
  return tz;
}

// Parse iCal datetime: YYYYMMDDTHHMMSSZ (UTC) or YYYYMMDDTHHMMSS (with optional TZID)
// Returns 0 for all-day dates (YYYYMMDD without 'T') or invalid strings.
time_t parseIcalDateTime(const String &val, const String &tzid = "") {
  int tIdx = val.indexOf('T');
  if (tIdx < 8 || val.length() < 15) return 0; // Skip all-day events

  struct tm t = {};
  t.tm_year = val.substring(0, 4).toInt() - 1900;
  t.tm_mon  = val.substring(4, 6).toInt() - 1;
  t.tm_mday = val.substring(6, 8).toInt();
  t.tm_hour = val.substring(9, 11).toInt();
  t.tm_min  = val.substring(11, 13).toInt();
  t.tm_sec  = val.substring(13, 15).toInt();
  t.tm_isdst = -1;

  if (val.endsWith("Z")) {
    return utcTmToEpoch(&t);
  }

  const char *posixTz = tzidToPosix(tzid);
  if (posixTz != nullptr) {
    setenv("TZ", posixTz, 1);
    tzset();
    time_t ep = mktime(&t);
    setenv("TZ", TZ_INFO, 1);
    tzset();
    return ep;
  }
  return mktime(&t);
}

String formatDayOfWeek(time_t epoch) {
  static const char *DAYS[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  struct tm t;
  localtime_r(&epoch, &t);
  return String(DAYS[t.tm_wday % 7]);
}

bool isSameLocalDay(time_t a, time_t b) {
  struct tm ta, tb;
  localtime_r(&a, &ta);
  localtime_r(&b, &tb);
  return (ta.tm_year == tb.tm_year && ta.tm_yday == tb.tm_yday);
}

String formatClock(time_t epoch) {
  struct tm t;
  localtime_r(&epoch, &t);
  char buf[16];
  snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
  return String(buf);
}

String formatCountdown(long diffSec) {
  if (diffSec <= 0) return "NOW";
  long hrs = diffSec / 3600;
  long mins = (diffSec % 3600) / 60;
  long secs = diffSec % 60;
  char buf[24];
  if (hrs > 0) {
    snprintf(buf, sizeof(buf), "in %ldh %ldm", hrs, mins);
  } else if (mins > 0) {
    snprintf(buf, sizeof(buf), "in %ldm %02lds", mins, secs);
  } else {
    snprintf(buf, sizeof(buf), "in %lds", secs);
  }
  return String(buf);
}

String truncateText(const String &s, size_t maxChars) {
  if (s.length() <= maxChars) return s;
  return s.substring(0, maxChars - 2) + "..";
}

void wrapTwoLines(const String &s, size_t maxChars, String &line1, String &line2) {
  if (s.length() <= maxChars) {
    line1 = s;
    line2 = "";
    return;
  }
  int splitPos = s.lastIndexOf(' ', maxChars);
  if (splitPos <= 0) {
    line1 = s.substring(0, maxChars);
    line2 = s.substring(maxChars);
  } else {
    line1 = s.substring(0, splitPos);
    line2 = s.substring(splitPos + 1);
  }
  line2.trim();
  line2 = truncateText(line2, maxChars);
}

void drawStatusScreen(const String &line1, const String &line2 = "") {
  gfx->fillScreen(BLACK);
  gfx->setTextColor(WHITE);
  gfx->setTextSize(2);
  gfx->setCursor(12, 60);
  gfx->println(line1);
  if (line2.length() > 0) {
    gfx->setTextColor(0x07FF); // Cyan
    gfx->setTextSize(1);
    gfx->setCursor(12, 95);
    gfx->println(line2);
  }
}

// =============================================================================
// Wi-Fi & NTP
// =============================================================================
void connectWiFi() {
  // Set hostname BEFORE WiFi.mode() and WiFi.begin() for Arduino-ESP32 3.x/4.x
  WiFi.setHostname(DEVICE_HOSTNAME);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(DEVICE_HOSTNAME);
  esp_netif_t *staNetif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (staNetif != nullptr) {
    esp_netif_set_hostname(staNetif, DEVICE_HOSTNAME);
  }
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  drawStatusScreen("Connecting Wi-Fi...", String(WIFI_SSID) + " (" + DEVICE_HOSTNAME + ")");

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(250);
  }

  if (WiFi.status() == WL_CONNECTED) {
    MDNS.begin(DEVICE_HOSTNAME);
    Serial.printf("Connected! IP: %s, Hostname: %s\n",
                  WiFi.localIP().toString().c_str(), DEVICE_HOSTNAME);
  } else {
    Serial.println("Wi-Fi connection failed.");
    drawStatusScreen("Wi-Fi Failed", "Check SSID/password in config.h");
  }
}

void syncTime() {
  configTzTime(TZ_INFO, "time.google.com", NTP_SERVER, "time.nist.gov");
  drawStatusScreen("Syncing clock...", "time.google.com / " NTP_SERVER);

  struct tm timeinfo;
  for (int i = 0; i < 15; i++) {
    if (getLocalTime(&timeinfo, 500)) {
      Serial.println("NTP time synced.");
      return;
    }
  }
  Serial.println("NTP sync timed out; will retry in background.");
}

// =============================================================================
// Streaming iCal (.ics) Parser
// =============================================================================
void insertEventSorted(CalendarEvent *list, int &count, int maxCount, const String &title, time_t startEp, time_t endEp) {
  // Deduplicate identical start time + title
  for (int i = 0; i < count; i++) {
    if (list[i].startEpoch == startEp && list[i].title == title) {
      return;
    }
  }

  // Find insertion position
  int pos = count;
  for (int i = 0; i < count; i++) {
    if (startEp < list[i].startEpoch) {
      pos = i;
      break;
    }
  }
  if (pos >= maxCount) return;

  int limit = (count < maxCount) ? count : (maxCount - 1);
  for (int i = limit; i > pos; i--) {
    list[i] = list[i - 1];
  }
  list[pos].title = title;
  list[pos].startEpoch = startEp;
  list[pos].endEpoch = endEp;
  if (count < maxCount) count++;
}

int dayCodeToWday(const String &code) {
  if (code == "SU") return 0;
  if (code == "MO") return 1;
  if (code == "TU") return 2;
  if (code == "WE") return 3;
  if (code == "TH") return 4;
  if (code == "FR") return 5;
  if (code == "SA") return 6;
  return -1;
}

static const int MAX_EXDATES = 64;

bool isExcluded(time_t occ, const time_t *exdates, int exCount) {
  for (int i = 0; i < exCount; i++) {
    long diff = (long)(occ - exdates[i]);
    if (diff < 0) diff = -diff;
    if (diff <= 3600) return true; // Match within 1h (handles DST shift)
  }
  return false;
}

// Preserve original local wall-clock time across DST (CDT <-> CST) boundaries
time_t snapToLocalWallTime(time_t candidate, int origHour, int origMin, int origSec) {
  struct tm t;
  localtime_r(&candidate, &t);
  t.tm_hour = origHour;
  t.tm_min  = origMin;
  t.tm_sec  = origSec;
  t.tm_isdst = -1;
  return mktime(&t);
}

void addEventOrRecurrences(CalendarEvent *list, int &count, int maxCount,
                           const String &title, time_t startEp, time_t endEp,
                           const String &rrule, const time_t *exdates, int exCount,
                           time_t now, time_t windowEnd) {
  if (startEp == 0) return;
  if (endEp <= startEp) endEp = startEp + 1800; // Default 30m if missing DTEND
  time_t duration = endEp - startEp;

  if (rrule.length() == 0) {
    if (endEp > now && startEp <= windowEnd && !isExcluded(startEp, exdates, exCount)) {
      insertEventSorted(list, count, maxCount, title, startEp, endEp);
    }
    return;
  }

  struct tm origLocal;
  localtime_r(&startEp, &origLocal);

  // Basic RRULE support for DAILY and WEEKLY recurring meetings
  time_t untilEp = windowEnd;
  int uIdx = rrule.indexOf("UNTIL=");
  if (uIdx >= 0) {
    int endSemi = rrule.indexOf(';', uIdx);
    String uStr = (endSemi >= 0) ? rrule.substring(uIdx + 6, endSemi) : rrule.substring(uIdx + 6);
    time_t parsedUntil = parseIcalDateTime(uStr);
    if (parsedUntil > 0 && parsedUntil < untilEp) untilEp = parsedUntil;
  }

  int interval = 1;
  int iIdx = rrule.indexOf("INTERVAL=");
  if (iIdx >= 0) {
    int endSemi = rrule.indexOf(';', iIdx);
    String iStr = (endSemi >= 0) ? rrule.substring(iIdx + 9, endSemi) : rrule.substring(iIdx + 9);
    int parsedInt = iStr.toInt();
    if (parsedInt > 0) interval = parsedInt;
  }

  int maxOccurrences = 0; // 0 = unlimited
  int cIdx = rrule.indexOf("COUNT=");
  if (cIdx >= 0) {
    int endSemi = rrule.indexOf(';', cIdx);
    String cStr = (endSemi >= 0) ? rrule.substring(cIdx + 6, endSemi) : rrule.substring(cIdx + 6);
    maxOccurrences = cStr.toInt();
  }

  if (rrule.indexOf("FREQ=DAILY") >= 0) {
    time_t step = (time_t)interval * 86400L;
    if (maxOccurrences > 0) {
      time_t countEnd = startEp + (time_t)(maxOccurrences - 1) * step + 7200L;
      if (countEnd < untilEp) untilEp = countEnd;
    }
    time_t occ = startEp;
    if (occ + duration <= now) {
      long skips = (now - (occ + duration)) / step;
      occ += skips * step;
    }
    while (occ <= untilEp && occ <= windowEnd) {
      time_t localOcc = snapToLocalWallTime(occ, origLocal.tm_hour, origLocal.tm_min, origLocal.tm_sec);
      if (localOcc <= untilEp && localOcc <= windowEnd &&
          localOcc + duration > now && !isExcluded(localOcc, exdates, exCount)) {
        insertEventSorted(list, count, maxCount, title, localOcc, localOcc + duration);
      }
      occ += step;
    }
  } else if (rrule.indexOf("FREQ=WEEKLY") >= 0) {
    // Check BYDAY mask (default to startEp's weekday)
    bool daysMask[7] = {false};
    int daysPerWeek = 0;
    int bIdx = rrule.indexOf("BYDAY=");
    if (bIdx >= 0) {
      int endSemi = rrule.indexOf(';', bIdx);
      String bStr = (endSemi >= 0) ? rrule.substring(bIdx + 6, endSemi) : rrule.substring(bIdx + 6);
      int p = 0;
      while (p < (int)bStr.length()) {
        int comma = bStr.indexOf(',', p);
        String tok = (comma >= 0) ? bStr.substring(p, comma) : bStr.substring(p);
        int wd = dayCodeToWday(tok);
        if (wd >= 0 && !daysMask[wd]) {
          daysMask[wd] = true;
          daysPerWeek++;
        }
        if (comma < 0) break;
        p = comma + 1;
      }
    } else {
      daysMask[origLocal.tm_wday] = true;
      daysPerWeek = 1;
    }

    time_t weekStep = (time_t)interval * 7L * 86400L;
    if (maxOccurrences > 0 && daysPerWeek > 0) {
      long totalWeeks = (maxOccurrences + daysPerWeek - 1) / daysPerWeek;
      time_t countEnd = startEp + totalWeeks * weekStep + 7200L;
      if (countEnd < untilEp) untilEp = countEnd;
    }

    // Align baseWeek to start of startEp's week, then advance by weekStep
    time_t baseWeek = startEp;
    if (baseWeek + weekStep < now - 86400L) {
      long weeksToSkip = (now - 86400L - baseWeek) / weekStep;
      baseWeek += weeksToSkip * weekStep;
    }
    for (int w = 0; w < 2; w++) {
      time_t wStart = baseWeek + w * weekStep;
      for (int d = 0; d < 7; d++) {
        time_t occ = snapToLocalWallTime(wStart + d * 86400L, origLocal.tm_hour, origLocal.tm_min, origLocal.tm_sec);
        if (occ < startEp || occ > untilEp || occ > windowEnd) continue;
        if (occ + duration <= now) continue;
        struct tm ot;
        localtime_r(&occ, &ot);
        if (daysMask[ot.tm_wday] && !isExcluded(occ, exdates, exCount)) {
          insertEventSorted(list, count, maxCount, title, occ, occ + duration);
        }
      }
    }
  }
}

void initSDCard() {
  if (SD.begin(SD_CS, SPI, 20000000)) {
    sdAvailable = true;
    Serial.println("SD card mounted successfully.");
  } else {
    sdAvailable = false;
    Serial.println("SD card not found; using RAM-only mode.");
  }
}

bool parseIcsFileFromSD(const char *path) {
  if (!sdAvailable || !SD.exists(path)) return false;

  File f = SD.open(path, FILE_READ);
  if (!f) return false;

  time_t now = time(nullptr);
  time_t windowEnd = now + 7L * 24L * 3600L;

  CalendarEvent parsedEvents[MAX_EVENTS];
  int parsedCount = 0;
  CalendarEvent parsedOoto[MAX_OOTO];
  int parsedOotoCount = 0;

  bool inEvent = false;
  bool cancelled = false;
  bool sawEndCalendar = false;
  String evTitle = "";
  String evRrule = "";
  time_t evStart = 0;
  time_t evEnd = 0;
  static time_t evExdates[MAX_EXDATES];
  int evExCount = 0;

  auto processLine = [&](String &line) {
    line.trim();
    if (line.length() == 0) return;

    if (line == "END:VCALENDAR") {
      sawEndCalendar = true;
    } else if (line == "BEGIN:VEVENT") {
      inEvent = true;
      cancelled = false;
      evTitle = "(No title)";
      evRrule = "";
      evStart = 0;
      evEnd = 0;
      evExCount = 0;
    } else if (line == "END:VEVENT") {
      if (inEvent && !cancelled) {
        if (evTitle.equalsIgnoreCase("Out of the office") || evTitle.equalsIgnoreCase("Out of office")) {
          addEventOrRecurrences(parsedOoto, parsedOotoCount, MAX_OOTO, evTitle, evStart, evEnd, evRrule, evExdates, evExCount, now, windowEnd);
        } else {
          addEventOrRecurrences(parsedEvents, parsedCount, MAX_EVENTS, evTitle, evStart, evEnd, evRrule, evExdates, evExCount, now, windowEnd);
        }
      }
      inEvent = false;
    } else if (inEvent) {
      if (line.startsWith("SUMMARY:")) {
        evTitle = line.substring(8);
        evTitle.replace("\\,", ",");
        evTitle.replace("\\;", ";");
      } else if (line.startsWith("DTSTART")) {
        int colon = line.indexOf(':');
        if (colon > 0) evStart = parseIcalDateTime(line.substring(colon + 1), extractTzid(line));
      } else if (line.startsWith("DTEND")) {
        int colon = line.indexOf(':');
        if (colon > 0) evEnd = parseIcalDateTime(line.substring(colon + 1), extractTzid(line));
      } else if (line.startsWith("RRULE:")) {
        evRrule = line.substring(6);
      } else if (line.startsWith("EXDATE")) {
        int colon = line.indexOf(':');
        if (colon > 0) {
          String tzid = extractTzid(line);
          String listStr = line.substring(colon + 1);
          int p = 0;
          while (p < (int)listStr.length() && evExCount < MAX_EXDATES) {
            int comma = listStr.indexOf(',', p);
            String tok = (comma >= 0) ? listStr.substring(p, comma) : listStr.substring(p);
            time_t exEp = parseIcalDateTime(tok, tzid);
            if (exEp > 0) evExdates[evExCount++] = exEp;
            if (comma < 0) break;
            p = comma + 1;
          }
        }
      } else if (line.startsWith("STATUS:CANCELLED")) {
        cancelled = true;
      }
    }
  };

  static uint8_t buf[2048];
  String lineBuf;
  lineBuf.reserve(256);
  uint64_t hash = 14695981039346656037ULL;
  size_t totalBytes = 0;

  while (f.available()) {
    int n = f.read(buf, sizeof(buf));
    if (n <= 0) break;
    totalBytes += n;
    for (int i = 0; i < n; i++) {
      hash ^= buf[i];
      hash *= 1099511628211ULL;
      char c = (char)buf[i];
      if (c == '\n') {
        processLine(lineBuf);
        lineBuf = "";
      } else if (c != '\r') {
        if (lineBuf.length() < 250) lineBuf += c;
      }
    }
    yield();
  }
  if (lineBuf.length() > 0) processLine(lineBuf);
  f.close();

  if (!sawEndCalendar) return false;

  storedIcsHash = hash;
  storedIcsSize = totalBytes;
  eventCount = parsedCount;
  for (int i = 0; i < eventCount; i++) events[i] = parsedEvents[i];
  ootoCount = parsedOotoCount;
  for (int i = 0; i < ootoCount; i++) ootoEvents[i] = parsedOoto[i];
  lastError = "";
  uiNeedsFullRedraw = true;
  Serial.printf("Loaded %d event(s) from SD cache (%u bytes).\n", eventCount, (unsigned)totalBytes);
  return true;
}

void fetchCalendar() {
  if (WiFi.status() != WL_CONNECTED) {
    lastError = "Wi-Fi disconnected";
    return;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(15000);

  if (!http.begin(client, CALENDAR_ICS_URL)) {
    lastError = "HTTP begin failed";
    return;
  }

  int httpCode = http.GET();
  if (httpCode != HTTP_CODE_OK) {
    lastError = "HTTP error: " + String(httpCode);
    Serial.println(lastError);
    http.end();
    return;
  }

  WiFiClient *stream = http.getStreamPtr();
  time_t now = time(nullptr);
  time_t windowEnd = now + 7L * 24L * 3600L; // Look ahead 7 days

  CalendarEvent parsedEvents[MAX_EVENTS];
  int parsedCount = 0;
  CalendarEvent parsedOoto[MAX_OOTO];
  int parsedOotoCount = 0;

  bool inEvent = false;
  bool cancelled = false;
  bool sawEndCalendar = false;
  String evTitle = "";
  String evRrule = "";
  time_t evStart = 0;
  time_t evEnd = 0;
  static time_t evExdates[MAX_EXDATES];
  int evExCount = 0;

  auto processLine = [&](String &line) {
    line.trim();
    if (line.length() == 0) return;

    if (line == "END:VCALENDAR") {
      sawEndCalendar = true;
    } else if (line == "BEGIN:VEVENT") {
      inEvent = true;
      cancelled = false;
      evTitle = "(No title)";
      evRrule = "";
      evStart = 0;
      evEnd = 0;
      evExCount = 0;
    } else if (line == "END:VEVENT") {
      if (inEvent && !cancelled) {
        if (evTitle.equalsIgnoreCase("Out of the office") || evTitle.equalsIgnoreCase("Out of office")) {
          addEventOrRecurrences(parsedOoto, parsedOotoCount, MAX_OOTO, evTitle, evStart, evEnd, evRrule, evExdates, evExCount, now, windowEnd);
        } else {
          addEventOrRecurrences(parsedEvents, parsedCount, MAX_EVENTS, evTitle, evStart, evEnd, evRrule, evExdates, evExCount, now, windowEnd);
        }
      }
      inEvent = false;
    } else if (inEvent) {
      if (line.startsWith("SUMMARY:")) {
        evTitle = line.substring(8);
        evTitle.replace("\\,", ",");
        evTitle.replace("\\;", ";");
      } else if (line.startsWith("DTSTART")) {
        int colon = line.indexOf(':');
        if (colon > 0) evStart = parseIcalDateTime(line.substring(colon + 1), extractTzid(line));
      } else if (line.startsWith("DTEND")) {
        int colon = line.indexOf(':');
        if (colon > 0) evEnd = parseIcalDateTime(line.substring(colon + 1), extractTzid(line));
      } else if (line.startsWith("RRULE:")) {
        evRrule = line.substring(6);
      } else if (line.startsWith("EXDATE")) {
        int colon = line.indexOf(':');
        if (colon > 0) {
          String tzid = extractTzid(line);
          String listStr = line.substring(colon + 1);
          int p = 0;
          while (p < (int)listStr.length() && evExCount < MAX_EXDATES) {
            int comma = listStr.indexOf(',', p);
            String tok = (comma >= 0) ? listStr.substring(p, comma) : listStr.substring(p);
            time_t exEp = parseIcalDateTime(tok, tzid);
            if (exEp > 0) evExdates[evExCount++] = exEp;
            if (comma < 0) break;
            p = comma + 1;
          }
        }
      } else if (line.startsWith("STATUS:CANCELLED")) {
        cancelled = true;
      }
    }
  };

  static uint8_t buf[2048];
  Preferences prefs;
  prefs.begin("cal", true);
  size_t savedTotalBytes = prefs.getULong("ics_size", 0);
  prefs.end();

  File tmpFile;
  if (sdAvailable) {
    SD.remove("/calendar.tmp");
    tmpFile = SD.open("/calendar.tmp", FILE_WRITE);
  }

  String lineBuf;
  lineBuf.reserve(256);
  unsigned long startDlMs = millis();
  unsigned long lastDataMs = startDlMs;
  size_t totalBytes = 0;
  size_t lastReportedKB = 0;
  uint64_t dlHash = 14695981039346656037ULL;
  int contentLen = http.getSize(); // >0 if Content-Length sent, -1 if chunked
  bool isChunked = (contentLen < 0);
  size_t expectedBytes = (contentLen > 0) ? (size_t)contentLen
                         : (savedTotalBytes > 0 ? savedTotalBytes : 2500000UL);

  // Draw progress bar frame on initial loading screen
  const int barX = 12, barY = 126, barW = gfx->width() - 24, barH = 14;
  const int innerW = barW - 4;
  if (uiNeedsFullRedraw) {
    gfx->drawRect(barX, barY, barW, barH, 0x07FF);
    gfx->fillRect(barX + 2, barY + 2, innerW, barH - 4, BLACK);
  }

  auto feedByte = [&](uint8_t b) {
    dlHash ^= b;
    dlHash *= 1099511628211ULL;
    if (tmpFile) tmpFile.write(b);
    char c = (char)b;
    if (c == '\n') {
      processLine(lineBuf);
      lineBuf = "";
    } else if (c != '\r') {
      if (lineBuf.length() < 250) lineBuf += c;
    }
  };

  enum ChunkState { CHUNK_SIZE, CHUNK_DATA, CHUNK_TRAIL_CR, CHUNK_TRAIL_LF, CHUNK_DONE };
  ChunkState cState = isChunked ? CHUNK_SIZE : CHUNK_DATA;
  String chunkSizeHex;
  size_t chunkRemaining = 0;

  while ((http.connected() || stream->available()) && cState != CHUNK_DONE) {
    if (millis() - startDlMs > 60000) {
      Serial.println("Calendar download timed out at 60s.");
      break;
    }
    int avail = stream->available();
    if (avail <= 0) {
      if (millis() - lastDataMs > 5000) break;
      delay(2);
      continue;
    }
    lastDataMs = millis();
    int toRead = (avail > (int)sizeof(buf)) ? (int)sizeof(buf) : avail;
    int n = stream->read(buf, toRead);
    if (n <= 0) continue;
    totalBytes += n;

    size_t kb = totalBytes / 1024;
    if (kb >= lastReportedKB + 16) {
      lastReportedKB = kb;
      if (uiNeedsFullRedraw) {
        if (totalBytes > expectedBytes) expectedBytes = totalBytes;
        int fillW = (int)((totalBytes * (uint64_t)innerW) / expectedBytes);
        if (fillW > innerW) fillW = innerW;
        int pct = (int)((totalBytes * 100ULL) / expectedBytes);
        if (pct > 99) pct = 99;

        gfx->fillRect(barX + 2, barY + 2, fillW, barH - 4, 0x1A9F);
        gfx->setTextColor(0x07FF, BLACK);
        gfx->setTextSize(1);
        gfx->setCursor(12, 112);
        gfx->printf("Downloaded: %u / %u KB (%d%%)   ",
                    (unsigned)kb, (unsigned)(expectedBytes / 1024), pct);
      }
    }
    if (!isChunked) {
      for (int i = 0; i < n; i++) feedByte(buf[i]);
    } else {
      for (int i = 0; i < n && cState != CHUNK_DONE; i++) {
        uint8_t b = buf[i];
        if (cState == CHUNK_SIZE) {
          if (b == '\n') {
            chunkSizeHex.trim();
            int semi = chunkSizeHex.indexOf(';');
            if (semi >= 0) chunkSizeHex = chunkSizeHex.substring(0, semi);
            chunkRemaining = (size_t)strtoul(chunkSizeHex.c_str(), nullptr, 16);
            chunkSizeHex = "";
            cState = (chunkRemaining == 0) ? CHUNK_DONE : CHUNK_DATA;
          } else if (b != '\r') {
            if (chunkSizeHex.length() < 16) chunkSizeHex += (char)b;
          }
        } else if (cState == CHUNK_DATA) {
          feedByte(b);
          if (--chunkRemaining == 0) cState = CHUNK_TRAIL_CR;
        } else if (cState == CHUNK_TRAIL_CR) {
          cState = (b == '\n') ? CHUNK_SIZE : CHUNK_TRAIL_LF;
        } else if (cState == CHUNK_TRAIL_LF) {
          cState = CHUNK_SIZE;
        }
      }
    }
    yield();
  }
  if (lineBuf.length() > 0) processLine(lineBuf);
  if (tmpFile) tmpFile.close();

  http.end();

  if (!sawEndCalendar) {
    if (sdAvailable) SD.remove("/calendar.tmp");
    lastError = "Incomplete calendar download";
    Serial.println("Incomplete .ics (missing END:VCALENDAR); keeping stored calendar.");
    return;
  }

  // Compare downloaded complete .ics against stored copy
  if (sdAvailable) {
    if (storedIcsSize == totalBytes && storedIcsHash == dlHash && SD.exists("/calendar.ics")) {
      SD.remove("/calendar.tmp");
      Serial.println("Calendar unchanged; keeping stored /calendar.ics.");
      return;
    }
    SD.remove("/calendar.ics");
    SD.rename("/calendar.tmp", "/calendar.ics");
    Serial.println("Updated /calendar.ics on SD card.");
  }

  storedIcsHash = dlHash;
  storedIcsSize = totalBytes;

  // Persist exact size in NVS for accurate 0-100% progress bar
  if (totalBytes > 0 && totalBytes != savedTotalBytes) {
    prefs.begin("cal", false);
    prefs.putULong("ics_size", (unsigned long)totalBytes);
    prefs.end();
  }

  eventCount = parsedCount;
  for (int i = 0; i < eventCount; i++) {
    events[i] = parsedEvents[i];
  }
  ootoCount = parsedOotoCount;
  for (int i = 0; i < ootoCount; i++) {
    ootoEvents[i] = parsedOoto[i];
  }

  lastError = "";
  uiNeedsFullRedraw = true;
  Serial.printf("Parsed %d upcoming event(s) from complete iCal feed (%u bytes).\n",
                eventCount, (unsigned)totalBytes);
}

// =============================================================================
// Display Rendering
// =============================================================================
int findNextUpcomingIndex(time_t now) {
  for (int i = 0; i < eventCount; i++) {
    if (events[i].endEpoch > now) {
      return i;
    }
  }
  return -1;
}

bool isOotoActive(time_t now) {
  for (int i = 0; i < ootoCount; i++) {
    if (now >= ootoEvents[i].startEpoch && now < ootoEvents[i].endEpoch) {
      return true;
    }
  }
  return false;
}

void drawDoorbellAlert(long secondsLeft, bool blueBg) {
  uint16_t bg = blueBg ? BLUE : WHITE;
  uint16_t fg = blueBg ? WHITE : BLUE;

  gfx->fillScreen(bg);
  gfx->setTextColor(fg);

  gfx->setTextSize(4);
  gfx->setCursor(28, 42);
  gfx->println("DOORBELL!");

  gfx->drawFastHLine(20, 92, gfx->width() - 40, fg);

  gfx->setTextSize(3);
  gfx->setCursor(118, 112);
  char buf[16];
  snprintf(buf, sizeof(buf), "%lds", secondsLeft > 0 ? secondsLeft : 0);
  gfx->println(buf);
}

void setupWebServer() {
  server.on("/", HTTP_GET, []() {
    String msg = String("desk-calendar OK | IP: ") + WiFi.localIP().toString() +
                 " | Events: " + String(eventCount) + "\n";
    server.send(200, "text/plain", msg);
  });

  auto handleDoorbell = []() {
    doorbellAlertUntilMs = millis() + DOORBELL_FLASH_DURATION_MS;
    lastDoorbellToggleMs = 0;
    Serial.println("Doorbell webhook triggered!");
    server.send(200, "text/plain", "OK\n");
  };

  server.on("/doorbell", HTTP_GET, handleDoorbell);
  server.on("/doorbell", HTTP_POST, handleDoorbell);
  server.begin();
  Serial.println("HTTP webhook server started on port 80 (/doorbell).");
}

void drawFlashAlert(const CalendarEvent &ev, long secondsLeft, bool whiteBg) {
  uint16_t bg = whiteBg ? WHITE : BLACK;
  uint16_t fg = whiteBg ? BLACK : WHITE;

  gfx->fillScreen(bg);
  gfx->setTextColor(fg);

  gfx->setTextSize(2);
  gfx->setCursor(12, 16);
  gfx->println("MEETING STARTING!");

  gfx->drawFastHLine(12, 42, gfx->width() - 24, fg);

  gfx->setTextSize(2);
  gfx->setCursor(12, 56);
  gfx->println(truncateText(ev.title, 24));

  gfx->setTextSize(4);
  gfx->setCursor(12, 102);
  char buf[16];
  snprintf(buf, sizeof(buf), "0:%02ld", secondsLeft > 0 ? secondsLeft : 0);
  gfx->println(buf);
}

void drawNormalUI(time_t now, bool fullRedraw) {
  int nextIdx = findNextUpcomingIndex(now);
  if (nextIdx != lastNextIdx) {
    fullRedraw = true;
    lastNextIdx = nextIdx;
  }

  bool hasMeetingToday = (nextIdx >= 0 && isSameLocalDay(events[nextIdx].startEpoch, now));
  String clockStr = formatClock(now);

  if (fullRedraw) {
    gfx->fillScreen(BLACK);
    lastClockStr = "";
    lastCountdownStr = "";

    // Header bar
    gfx->fillRect(0, 0, gfx->width(), 26, 0x18E3); // Dark slate

    // Hostname on top-right
    gfx->setTextSize(1);
    gfx->setTextColor(0xBDF7, 0x18E3); // Light gray on dark slate
    String hostLabel = String(DEVICE_HOSTNAME);
    int hostX = gfx->width() - (hostLabel.length() * 6) - 8;
    if (hostX > 120) {
      gfx->setCursor(hostX, 9);
      gfx->print(hostLabel);
    }

    if (lastError.length() > 0 && eventCount == 0) {
      gfx->setTextColor(RED, BLACK);
      gfx->setTextSize(2);
      gfx->setCursor(10, 50);
      gfx->println("Sync Error");
      gfx->setTextSize(1);
      gfx->setCursor(10, 80);
      gfx->println(lastError);
    } else if (!hasMeetingToday) {
      // Top box: Nothing more today! in #1F51FF
      gfx->setTextColor(0x1A9F, BLACK);
      gfx->setTextSize(2);
      gfx->setCursor(10, 54);
      gfx->println("Nothing more today!");

      // Divider
      gfx->drawFastHLine(10, 96, gfx->width() - 20, 0x4208);

      // Next upcoming meetings (tomorrow+) below
      if (nextIdx >= 0) {
        int y = 104;
        int shown = 0;
        for (int i = nextIdx; i < eventCount && shown < 3; i++) {
          gfx->setTextSize(2);
          gfx->setTextColor(0x07FF, BLACK);
          gfx->setCursor(10, y);
          gfx->print(formatDayOfWeek(events[i].startEpoch) + " " +
                     formatClock(events[i].startEpoch));

          gfx->setTextColor(WHITE, BLACK);
          gfx->setCursor(124, y);
          gfx->print(truncateText(events[i].title, 15));
          y += 22;
          shown++;
        }
      }
    } else {
      const CalendarEvent &nextEv = events[nextIdx];
      long diffSec = (long)(nextEv.startEpoch - now);

      gfx->setTextColor(0x07FF, BLACK); // Cyan
      gfx->setTextSize(1);
      gfx->setCursor(10, 28);
      gfx->print(diffSec <= 0 ? "CURRENT MEETING" : "NEXT MEETING   ");

      String titleLine1, titleLine2;
      wrapTwoLines(nextEv.title, 25, titleLine1, titleLine2);
      gfx->setTextColor(WHITE, BLACK);
      gfx->setTextSize(2);
      gfx->setCursor(10, 40);
      gfx->print(titleLine1);
      if (titleLine2.length() > 0) {
        gfx->setCursor(10, 58);
        gfx->print(titleLine2);
      }

      gfx->setTextColor(0xBDF7, BLACK);
      gfx->setTextSize(2);
      gfx->setCursor(10, 78);
      gfx->print(formatDayOfWeek(nextEv.startEpoch) + " " +
                 formatClock(nextEv.startEpoch) + " - " +
                 formatClock(nextEv.endEpoch));

      // Divider
      gfx->drawFastHLine(10, 98, gfx->width() - 20, 0x4208);

      // Subsequent meetings list
      int y = 104;
      int shown = 0;
      for (int i = nextIdx + 1; i < eventCount && shown < 3; i++) {
        gfx->setTextSize(2);
        gfx->setTextColor(0x07FF, BLACK);
        gfx->setCursor(10, y);
        gfx->print(formatDayOfWeek(events[i].startEpoch) + " " +
                   formatClock(events[i].startEpoch));

        gfx->setTextColor(WHITE, BLACK);
        gfx->setCursor(124, y);
        gfx->print(truncateText(events[i].title, 15));
        y += 22;
        shown++;
      }
    }
  }

  // Flicker-free partial update: clock in header bar
  if (clockStr != lastClockStr) {
    lastClockStr = clockStr;
    gfx->setTextColor(WHITE, 0x18E3);
    gfx->setTextSize(2);
    gfx->setCursor(8, 5);
    // Pad to 5 chars ("HH:MM")
    while (clockStr.length() < 5) clockStr += ' ';
    gfx->print(clockStr);
  }

  // Flicker-free partial update: centered "OOTO" in header bar
  bool ootoNow = isOotoActive(now);
  if (fullRedraw || ootoNow != lastOotoActive) {
    lastOotoActive = ootoNow;
    gfx->setTextSize(2);
    gfx->setTextColor(YELLOW, 0x18E3);
    int ootoX = (gfx->width() - (4 * 12)) / 2; // Centered horizontally
    gfx->setCursor(ootoX, 5);
    gfx->print(ootoNow ? "OOTO" : "    ");
  }

  // Flicker-free partial update: countdown for next meeting today
  if (hasMeetingToday) {
    long diffSec = (long)(events[nextIdx].startEpoch - now);
    String cd = formatCountdown(diffSec);
    if (cd != lastCountdownStr) {
      lastCountdownStr = cd;
      // Right-aligned in a fixed 12-char slot (72px wide)
      while (cd.length() < 12) cd = " " + cd;
      gfx->setTextSize(1);
      gfx->setTextColor(diffSec <= 300 ? YELLOW : 0x1A9F, BLACK);
      gfx->setCursor(gfx->width() - (12 * 6) - 10, 28);
      gfx->print(cd);
    }
  }
}

// =============================================================================
// Setup & Loop
// =============================================================================
void setup() {
  Serial.begin(115200);
  delay(300);

  // Backlight
  pinMode(LCD_BL, OUTPUT);
  analogWrite(LCD_BL, BACKLIGHT_BRIGHTNESS);

  // Initialize shared SPI bus BEFORE LCD and SD card
  pinMode(LCD_CS, OUTPUT);
  digitalWrite(LCD_CS, HIGH);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
  SPI.begin(LCD_SCLK, SD_MISO, LCD_MOSI, SD_CS);

  // Display init
  gfx->begin();
  gfx->fillScreen(BLACK);

  // Mount onboard MicroSD card (if inserted)
  initSDCard();

  connectWiFi();
  if (WiFi.status() == WL_CONNECTED) {
    setupWebServer();
    syncTime();
    if (parseIcsFileFromSD("/calendar.ics")) {
      // Show cached meetings immediately, then refresh in background on next cycle
      drawNormalUI(time(nullptr), true);
      uiNeedsFullRedraw = false;
    } else {
      drawStatusScreen("Loading calendar...", "Fetching iCal feed");
      fetchCalendar();
    }
  }
  lastPollMs = millis();
}

void loop() {
  unsigned long nowMs = millis();

  // Reconnect Wi-Fi if dropped
  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
    delay(1000);
    return;
  }

  // Handle incoming UniFi doorbell webhook requests
  server.handleClient();

  bool doorbellActive = (doorbellAlertUntilMs != 0 && (long)(doorbellAlertUntilMs - nowMs) > 0);
  if (doorbellActive) {
    long secLeft = (long)((doorbellAlertUntilMs - nowMs + 999) / 1000);
    if (!wasDoorbellFlashing || (nowMs - lastDoorbellToggleMs >= DOORBELL_FLASH_INTERVAL_MS)) {
      doorbellBlueState = !doorbellBlueState;
      lastDoorbellToggleMs = nowMs;
      drawDoorbellAlert(secLeft, doorbellBlueState);
    }
    wasDoorbellFlashing = true;
    delay(20);
    return;
  } else if (wasDoorbellFlashing) {
    wasDoorbellFlashing = false;
    doorbellAlertUntilMs = 0;
    uiNeedsFullRedraw = true;
  }

  time_t now = time(nullptr);

  // Check ALL events so an ongoing/overlapping meeting never blocks the 1-min flash
  int flashIdx = -1;
  long secondsLeft = 0;
  bool nearMeeting = false;
  for (int i = 0; i < eventCount; i++) {
    long diff = (long)(events[i].startEpoch - now);
    if (diff > 0 && diff <= ALERT_BEFORE_SECONDS + 30) {
      nearMeeting = true;
    }
    if (flashIdx < 0 && diff > 0 && diff <= ALERT_BEFORE_SECONDS) {
      flashIdx = i;
      secondsLeft = diff;
    }
  }

  // Defer calendar polling when flashing or within 90s of a meeting start
  // so downloading the .ics feed never freezes the flash animation
  if (!nearMeeting && (nowMs - lastPollMs >= CALENDAR_POLL_INTERVAL_MS)) {
    lastPollMs = nowMs;
    fetchCalendar();
  }

  if (flashIdx >= 0) {
    if (!wasFlashing || (nowMs - lastFlashToggleMs >= FLASH_INTERVAL_MS)) {
      flashWhiteState = !flashWhiteState;
      lastFlashToggleMs = nowMs;
      drawFlashAlert(events[flashIdx], secondsLeft, flashWhiteState);
    }
    wasFlashing = true;
  } else {
    if (wasFlashing || uiNeedsFullRedraw || (nowMs - lastUiUpdateMs >= 1000)) {
      bool full = wasFlashing || uiNeedsFullRedraw;
      wasFlashing = false;
      uiNeedsFullRedraw = false;
      lastUiUpdateMs = nowMs;
      drawNormalUI(now, full);
    }
  }

  delay(20);
}
