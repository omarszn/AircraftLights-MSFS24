#include <WiFi.h>
#include <WebServer.h>
#include <WiFiUdp.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <ArduinoOTA.h>
#include <Update.h>
#include <string.h>
#include <strings.h>
#include "esp_private/brownout.h"

// ==================================================
// 1. WIFI / SETUP PORTAL
// ==================================================
// No router credentials in firmware. Users join the ESP32 soft-AP once, pick their
// network from a scan, save to NVS (survives OTA). Placeholder strings only:
const char* WIFI_SSID_PLACEHOLDER = "";  // never baked into NVS automatically
const char* WIFI_PASS_PLACEHOLDER = "";
// Open setup hotspot (no password) so Windows/phones list it easily.
// Hold the BOOT button ~2s at power-on to force this portal (clears saved Wi‑Fi).
const char* SETUP_AP_SSID = "AircraftLights-Setup";
const char* SETUP_AP_PASS = "";            // open AP
const int   PIN_BOOT_BTN  = 0;             // ESP32-S3 BOOT button (active LOW)
const char* MDNS_HOST     = "aircraftlights";
const unsigned int UDP_PORT = 4210;
const byte DNS_PORT = 53;

char wifiSsid[33] = {0};
char wifiPass[65] = {0};
bool wifiConfigured = false;  // NVS has a saved router network
bool setupMode = false;       // serving captive setup portal
uint32_t portalTeardownAt = 0;

DNSServer dnsServer;

// ==================================================
// 1b. GITHUB OTA (opt-in online updates from Releases)
// ==================================================
// Default is local-only (air-gapped): no GitHub contact unless the user
// disables Local only in Settings. Manual .bin upload always works offline.
// CI injects -DFW_VERSION=\"1.2.N\" on each push. USB / local builds use 1.2.0 below.
#ifndef FW_VERSION
#define FW_VERSION "1.2.0"
#endif
// Set these to your public GitHub repo (required for online updates)
const char* GH_OWNER = "omarszn";
const char* GH_REPO  = "AircraftLights-MSFS24";
const char* GH_BIN_NAME = "AircraftLights.ino.bin";
const uint32_t GH_CHECK_INTERVAL_MS = 6UL * 60UL * 60UL * 1000UL; // every 6 hours
const uint32_t GH_FIRST_CHECK_MS    = 90UL * 1000UL;              // first check ~90s after boot

// ==================================================
// 2. GPIO PIN DEFINITIONS (MOSFET CHANNELS)
// ==================================================
const int PIN_NAV_L    = 4; // Left Red Nav (6.8 Ohm)
const int PIN_NAV_R    = 5; // Right Green Nav (4.7 Ohm)
const int PIN_STROBE_L = 6; // Left White Strobe (4.7 Ohm)
const int PIN_STROBE_R = 7; // Right White Strobe (4.7 Ohm)
const int PIN_BEACON   = 8; // Top Red Beacon (6.8 Ohm)

const uint32_t PWM_FREQ = 5000;
const uint8_t  PWM_RES  = 8; // 0..255

// ==================================================
// 3. PERSISTENT STATE, BRIGHTNESS & TIMING
// ==================================================
WebServer server(80);
WiFiUDP udp;
Preferences prefs;

int cfgMan  = 1;
int cfgNav  = 1;
int cfgBcn  = 1;
int cfgStr  = 1;
int cfgSync = 1;
int cfgAlt  = 0;
int cfgMtim = 0;

// Default timing ≈ Boeing: single strobe pulse + independent beacon (~50-60 FPM)
int cfgCnt  = 1;
int cfgSc   = 1200;
int cfgSp   = 50;
int cfgBc2  = 1000;
int cfgBp   = 90;

int cfgNl   = 80;
int cfgNr   = 80;
int cfgSl   = 100;
int cfgSr   = 100;
int cfgBc   = 90;
int cfgCap  = 85;
int cfgGhLocal = 1;      // 1 = air-gapped: never contact GitHub (default)
int cfgGhAutoCheck = 0;  // periodic GitHub check (requires Local only OFF)
int cfgGhAutoUpdate = 0; // auto-download+flash when newer (requires auto-check)
int cfgLag = 0;          // browser live-preview delay vs physical LEDs (ms)
char cfgAcft[24] = "";   // Aircraft library id (UDP Auto / dropdown)

bool flashDirty = false;
uint32_t lastChangeMs = 0;
bool otaBusy = false;
bool otaReady = false;
uint32_t lastGhCheckMs = 0;
bool ghFirstCheckDone = false;
String ghLastMsg = "Local only - online updates disabled";
String ghRemoteVersion = "";
String ghReleaseNotes = "";
String ghPendingBinUrl = "";
volatile int otaPercent = -1;          // -1 idle, 0..100 in progress
volatile int otaSpeedBps = 0;          // download throughput (bytes/sec)
char otaPhaseBuf[40] = "Idle";
volatile bool otaTaskActive = false;

// Core 3.x pin-based LEDC API (matches ledcAttach / ledcWrite used below)
void allLedsOff() {
  ledcWrite(PIN_NAV_L, 0);
  ledcWrite(PIN_NAV_R, 0);
  ledcWrite(PIN_STROBE_L, 0);
  ledcWrite(PIN_STROBE_R, 0);
  ledcWrite(PIN_BEACON, 0);
}

bool githubConfigured() {
  return GH_OWNER && GH_REPO
      && strcmp(GH_OWNER, "YOUR_GITHUB_USER") != 0
      && strlen(GH_OWNER) > 0
      && strlen(GH_REPO) > 0;
}

String jsonExtractString(const String& json, const char* key) {
  String pattern = String("\"") + key + "\":\"";
  int start = json.indexOf(pattern);
  if (start < 0) return "";
  start += pattern.length();
  int end = json.indexOf('"', start);
  if (end < 0) return "";
  return json.substring(start, end);
}

// Parse a JSON string value (handles \\n \\r \\t \\\" \\\\); used for release notes body
String jsonExtractJsonString(const String& json, const char* key) {
  String pattern = String("\"") + key + "\":\"";
  int start = json.indexOf(pattern);
  if (start < 0) return "";
  start += pattern.length();
  String out;
  out.reserve(256);
  for (int i = start; i < (int)json.length(); i++) {
    char c = json.charAt(i);
    if (c == '\\' && i + 1 < (int)json.length()) {
      char n = json.charAt(++i);
      if (n == 'n') out += '\n';
      else if (n == 'r') out += '\r';
      else if (n == 't') out += '\t';
      else if (n == '"') out += '"';
      else if (n == '\\') out += '\\';
      else out += n;
    } else if (c == '"') {
      break;
    } else {
      out += c;
    }
  }
  return out;
}

String jsonFindBinDownloadUrl(const String& json) {
  const char* marker = "\"browser_download_url\":\"";
  int pos = 0;
  while (true) {
    int u = json.indexOf(marker, pos);
    if (u < 0) break;
    u += strlen(marker);
    int e = json.indexOf('"', u);
    if (e < 0) break;
    String url = json.substring(u, e);
    if (url.indexOf(".bin") >= 0) {
      if (url.endsWith(GH_BIN_NAME) || url.endsWith(".bin")) return url;
    }
    pos = e + 1;
  }
  return "";
}

bool fetchGithubLatest(String& tagOut, String& binUrlOut, String& notesOut, String& errOut) {
  tagOut = "";
  binUrlOut = "";
  notesOut = "";
  errOut = "";
  if (!githubConfigured()) {
    errOut = "Set GH_OWNER in AircraftLights.ino to your GitHub username";
    return false;
  }
  if (WiFi.status() != WL_CONNECTED) {
    errOut = "Wi-Fi not connected";
    return false;
  }

  String api = String("https://api.github.com/repos/") + GH_OWNER + "/" + GH_REPO + "/releases/latest";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(20000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, api)) {
    errOut = "HTTP begin failed (API)";
    return false;
  }
  http.addHeader("User-Agent", "AircraftLights-OTA");
  http.addHeader("Accept", "application/vnd.github+json");
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    errOut = "GitHub API HTTP " + String(code);
    http.end();
    return false;
  }
  String body = http.getString();
  http.end();

  tagOut = jsonExtractString(body, "tag_name");
  if (tagOut.startsWith("v") || tagOut.startsWith("V")) tagOut.remove(0, 1);
  binUrlOut = jsonFindBinDownloadUrl(body);
  notesOut = jsonExtractJsonString(body, "body");
  notesOut.trim();
  if (tagOut.isEmpty()) {
    errOut = "No releases found (push to GitHub to create one)";
    return false;
  }
  if (binUrlOut.isEmpty()) {
    errOut = "Latest release has no .bin asset";
    return false;
  }
  return true;
}

bool flashFromHttpsUrl(const String& url, String& errOut) {
  errOut = "";
  strncpy(otaPhaseBuf, "Downloading", sizeof(otaPhaseBuf) - 1);
  otaPercent = 0;
  otaSpeedBps = 0;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(60000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) {
    errOut = "HTTP begin failed (bin)";
    return false;
  }
  http.addHeader("User-Agent", "AircraftLights-OTA");
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    errOut = "Bin download HTTP " + String(code);
    http.end();
    return false;
  }

  int contentLen = http.getSize();
  WiFiClient* stream = http.getStreamPtr();
  size_t updateSize = (contentLen > 0) ? (size_t)contentLen : UPDATE_SIZE_UNKNOWN;
  if (!Update.begin(updateSize)) {
    errOut = "Update.begin failed";
    Update.printError(Serial);
    http.end();
    return false;
  }

  uint8_t buf[1024];
  int remaining = contentLen;
  size_t written = 0;
  uint32_t speedWindowStart = millis();
  size_t speedWindowBytes = 0;
  while (http.connected() && (remaining > 0 || contentLen < 0)) {
    size_t avail = stream->available();
    if (avail) {
      int rd = stream->readBytes(buf, min(avail, sizeof(buf)));
      if (rd <= 0) break;
      if (Update.write(buf, rd) != (size_t)rd) {
        errOut = "Update.write failed";
        Update.printError(Serial);
        http.end();
        return false;
      }
      written += (size_t)rd;
      speedWindowBytes += (size_t)rd;
      if (remaining > 0) remaining -= rd;
      if (contentLen > 0) {
        int pct = (int)((written * 90UL) / (size_t)contentLen);
        if (pct > 90) pct = 90;
        otaPercent = pct;
      } else if (written > 0) {
        otaPercent = 45;
      }
      uint32_t elapsed = millis() - speedWindowStart;
      if (elapsed >= 400) {
        otaSpeedBps = (int)((speedWindowBytes * 1000UL) / elapsed);
        speedWindowStart = millis();
        speedWindowBytes = 0;
      }
    } else {
      delay(1);
    }
    if (contentLen < 0 && !stream->available() && !http.connected()) break;
  }

  http.end();
  strncpy(otaPhaseBuf, "Updating system", sizeof(otaPhaseBuf) - 1);
  otaPercent = 95;
  otaSpeedBps = 0;
  if (!Update.end(true)) {
    errOut = "Update.end failed";
    Update.printError(Serial);
    return false;
  }
  otaPercent = 100;
  return true;
}

void otaWorkerTask(void* /*param*/) {
  String err;
  Serial.println(String("GitHub OTA: downloading ") + ghPendingBinUrl);
  if (!flashFromHttpsUrl(ghPendingBinUrl, err)) {
    ghLastMsg = String("Flash failed: ") + err;
    Serial.println(ghLastMsg);
    strncpy(otaPhaseBuf, "Failed", sizeof(otaPhaseBuf) - 1);
    otaPercent = -1;
    otaBusy = false;
    otaTaskActive = false;
    vTaskDelete(NULL);
    return;
  }
  ghLastMsg = String("Updated to version ") + ghRemoteVersion + " - rebooting";
  Serial.println(ghLastMsg);
  delay(600);
  ESP.restart();
}

bool startGithubOtaApply() {
  if (otaTaskActive || ghPendingBinUrl.isEmpty()) return false;
  otaBusy = true;
  otaTaskActive = true;
  otaPercent = 0;
  strncpy(otaPhaseBuf, "Starting", sizeof(otaPhaseBuf) - 1);
  allLedsOff();
  BaseType_t ok = xTaskCreatePinnedToCore(otaWorkerTask, "ghota", 12288, NULL, 1, NULL, 1);
  if (ok != pdPASS) {
    ghLastMsg = "Could not start update task";
    otaBusy = false;
    otaTaskActive = false;
    otaPercent = -1;
    strncpy(otaPhaseBuf, "Failed", sizeof(otaPhaseBuf) - 1);
    return false;
  }
  return true;
}

// applyIfNewer=true starts background download+flash when remote tag != FW_VERSION.
// When Auto-update is ON, install is always started for a newer release.
bool checkGithubOta(bool applyIfNewer) {
  if (cfgGhLocal) {
    ghLastMsg = "Local only - online updates disabled";
    Serial.println("GitHub OTA: blocked (local-only / air-gapped)");
    return false;
  }
  if (cfgGhAutoUpdate) applyIfNewer = true;
  String tag, binUrl, notes, err;
  if (!fetchGithubLatest(tag, binUrl, notes, err)) {
    ghLastMsg = err;
    Serial.println(String("GitHub OTA: ") + err);
    return false;
  }

  ghRemoteVersion = tag;
  ghReleaseNotes = notes;
  ghPendingBinUrl = binUrl;
  if (tag == String(FW_VERSION)) {
    ghLastMsg = String("Up to date (version ") + FW_VERSION + ")";
    Serial.println("GitHub OTA: already on " + tag);
    return true;
  }

  ghLastMsg = String("Update to version ") + tag;
  Serial.println(ghLastMsg);
  if (!applyIfNewer) return true;
  ghLastMsg = String("Auto-installing version ") + tag;
  return startGithubOtaApply();
}

// Lighting prefs only - never writes Wi‑Fi keys (OTA-safe for each user's network)
void savePrefs() {
  prefs.begin("acft_lights", false);
  prefs.putInt("man",  cfgMan);
  prefs.putInt("nav",  cfgNav);
  prefs.putInt("bcn",  cfgBcn);
  prefs.putInt("str",  cfgStr);
  prefs.putInt("sync", cfgSync);
  prefs.putInt("alt",  cfgAlt);
  prefs.putInt("mtim", cfgMtim);
  prefs.putInt("cnt",  cfgCnt);
  prefs.putInt("sc",   cfgSc);
  prefs.putInt("sp",   cfgSp);
  prefs.putInt("bc2",  cfgBc2);
  prefs.putInt("bp",   cfgBp);
  prefs.putInt("nl",   cfgNl);
  prefs.putInt("nr",   cfgNr);
  prefs.putInt("sl",   cfgSl);
  prefs.putInt("sr",   cfgSr);
  prefs.putInt("bc",   cfgBc);
  prefs.putInt("cap",  cfgCap);
  prefs.putInt("ghlag", cfgGhLocal);
  prefs.putInt("ghchk", cfgGhAutoCheck);
  prefs.putInt("ghupd", cfgGhAutoUpdate);
  prefs.putInt("plag",  cfgLag);
  prefs.putString("acft", cfgAcft);
  prefs.end();
  flashDirty = false;
}

void saveWifiCreds() {
  prefs.begin("acft_lights", false);
  prefs.putString("wifi_ssid", wifiSsid);
  prefs.putString("wifi_pass", wifiPass);
  prefs.putBool("wifi_ok", true);
  prefs.end();
  wifiConfigured = (wifiSsid[0] != '\0');
  Serial.printf("Wi-Fi creds saved to NVS (SSID=%s) - survives OTA\n", wifiSsid);
}

void clearWifiCreds() {
  wifiSsid[0] = 0;
  wifiPass[0] = 0;
  wifiConfigured = false;
  prefs.begin("acft_lights", false);
  prefs.remove("wifi_ssid");
  prefs.remove("wifi_pass");
  prefs.putBool("wifi_ok", false);
  prefs.end();
  Serial.println("Wi-Fi creds cleared from NVS");
}

void loadWifiCreds() {
  // Intentionally ignore WIFI_*_PLACEHOLDER - credentials only come from the setup portal / NVS
  (void)WIFI_SSID_PLACEHOLDER;
  (void)WIFI_PASS_PLACEHOLDER;

  prefs.begin("acft_lights", true);
  bool have = prefs.getBool("wifi_ok", false);
  String ss = prefs.getString("wifi_ssid", "");
  String pw = prefs.getString("wifi_pass", "");
  prefs.end();

  wifiSsid[0] = 0;
  wifiPass[0] = 0;
  wifiConfigured = false;

  if (have && ss.length() > 0) {
    ss.toCharArray(wifiSsid, sizeof(wifiSsid));
    pw.toCharArray(wifiPass, sizeof(wifiPass));
    wifiConfigured = true;
    Serial.printf("Wi-Fi loaded from NVS: %s\n", wifiSsid);
  } else {
    Serial.println("No Wi-Fi in NVS - setup portal required");
  }
}

void loadPrefs() {
  prefs.begin("acft_lights", true);
  cfgMan  = prefs.getInt("man",  cfgMan);
  cfgNav  = prefs.getInt("nav",  cfgNav);
  cfgBcn  = prefs.getInt("bcn",  cfgBcn);
  cfgStr  = prefs.getInt("str",  cfgStr);
  cfgSync = prefs.getInt("sync", cfgSync);
  cfgAlt  = prefs.getInt("alt",  cfgAlt);
  cfgMtim = prefs.getInt("mtim", cfgMtim);
  cfgCnt  = prefs.getInt("cnt",  cfgCnt);
  cfgSc   = prefs.getInt("sc",   cfgSc);
  cfgSp   = prefs.getInt("sp",   cfgSp);
  cfgBc2  = prefs.getInt("bc2",  cfgBc2);
  cfgBp   = prefs.getInt("bp",   cfgBp);
  cfgNl   = prefs.getInt("nl",   cfgNl);
  cfgNr   = prefs.getInt("nr",   cfgNr);
  cfgSl   = prefs.getInt("sl",   cfgSl);
  cfgSr   = prefs.getInt("sr",   cfgSr);
  cfgBc   = prefs.getInt("bc",   cfgBc);
  cfgCap  = prefs.getInt("cap",  cfgCap);
  // Secure defaults: local-only. Old "ghauto" is ignored so devices stay air-gapped
  // until the user explicitly enables online updates in Settings.
  cfgGhLocal = prefs.getInt("ghlag", 1) ? 1 : 0;
  cfgGhAutoCheck = prefs.getInt("ghchk", 0) ? 1 : 0;
  cfgGhAutoUpdate = prefs.getInt("ghupd", 0) ? 1 : 0;
  cfgLag = constrain(prefs.getInt("plag", cfgLag), 0, 1000);
  {
    String a = prefs.getString("acft", "");
    a.toCharArray(cfgAcft, sizeof(cfgAcft));
    cfgAcft[sizeof(cfgAcft) - 1] = 0;
  }
  if (cfgGhLocal) {
    cfgGhAutoCheck = 0;
    cfgGhAutoUpdate = 0;
    ghLastMsg = "Local only - online updates disabled";
  } else if (!cfgGhAutoCheck) {
    cfgGhAutoUpdate = 0;
    ghLastMsg = "Not checked yet";
  } else {
    ghLastMsg = "Auto-check enabled";
  }
  prefs.end();
  loadWifiCreds();
}

bool isBurstActive(uint32_t phase, uint32_t offset, uint32_t pulse, uint32_t gap, int count) {
  if (phase < offset) return false;
  uint32_t rel = phase - offset;
  uint32_t step = pulse + gap;
  for (int i = 0; i < count; i++) {
    uint32_t start = (uint32_t)i * step;
    if (rel >= start && rel < start + pulse) return true;
  }
  return false;
}

void updateLightingPattern(uint32_t nowMs) {
  float cap = constrain(cfgCap, 10, 100) / 100.0f;
  auto toDuty = [&](int pct) -> uint8_t {
    return (uint8_t)lroundf((constrain(pct, 0, 100) * cap / 100.0f) * 255.0f);
  };

  int pNavL = cfgNav ? cfgNl : 0;
  int pNavR = cfgNav ? cfgNr : 0;

  int pStrL = 0;
  int pStrR = 0;

  uint32_t sc     = (uint32_t)max(200, cfgSc);
  uint32_t sp     = (uint32_t)max(10, cfgSp);
  uint32_t gap    = (uint32_t)lroundf(sp * 1.1f);
  uint32_t half   = sc / 2;
  uint32_t sPhase = nowMs % sc;

  bool burst1 = isBurstActive(sPhase, 0, sp, gap, cfgCnt);
  bool burst2 = isBurstActive(sPhase, half, sp, gap, cfgCnt);

  if (cfgStr) {
    if (burst1) pStrL = cfgSl;
    if (cfgSync ? burst1 : burst2) pStrR = cfgSr;
  }

  uint32_t bc = (uint32_t)max(200, cfgBc2);
  uint32_t bp = (uint32_t)max(10, cfgBp);
  bool bOn = false;

  if (cfgBcn) {
    if (cfgSync && cfgAlt && cfgStr) {
      uint32_t burstEnd = ((uint32_t)cfgCnt * sp) + ((uint32_t)max(0, cfgCnt - 1) * gap);
      uint32_t bcnStart = max(half, burstEnd + gap);
      bOn = !burst1 && (sPhase >= bcnStart && sPhase < bcnStart + bp);
    } else {
      bOn = ((nowMs % bc) < bp);
    }
  }
  int pBcn = bOn ? cfgBc : 0;

  ledcWrite(PIN_NAV_L,    toDuty(pNavL));
  ledcWrite(PIN_NAV_R,    toDuty(pNavR));
  ledcWrite(PIN_STROBE_L, toDuty(pStrL));
  ledcWrite(PIN_STROBE_R, toDuty(pStrR));
  ledcWrite(PIN_BEACON,   toDuty(pBcn));
}

String configJson() {
  String s = "{";
  s += "\"man\":"  + String(cfgMan)  + ",";
  s += "\"nav\":"  + String(cfgNav)  + ",";
  s += "\"bcn\":"  + String(cfgBcn)  + ",";
  s += "\"str\":"  + String(cfgStr)  + ",";
  s += "\"sync\":" + String(cfgSync) + ",";
  s += "\"alt\":"  + String(cfgAlt)  + ",";
  s += "\"mtim\":" + String(cfgMtim) + ",";
  s += "\"cnt\":"  + String(cfgCnt)  + ",";
  s += "\"sc\":"   + String(cfgSc)   + ",";
  s += "\"sp\":"   + String(cfgSp)   + ",";
  s += "\"bc2\":"  + String(cfgBc2)  + ",";
  s += "\"bp\":"   + String(cfgBp)   + ",";
  s += "\"nl\":"   + String(cfgNl)   + ",";
  s += "\"nr\":"   + String(cfgNr)   + ",";
  s += "\"sl\":"   + String(cfgSl)   + ",";
  s += "\"sr\":"   + String(cfgSr)   + ",";
  s += "\"bc\":"   + String(cfgBc)   + ",";
  s += "\"cap\":"  + String(cfgCap)  + ",";
  s += "\"ghlocal\":" + String(cfgGhLocal) + ",";
  s += "\"ghchk\":" + String(cfgGhAutoCheck) + ",";
  s += "\"ghupd\":" + String(cfgGhAutoUpdate) + ",";
  s += "\"lag\":" + String(cfgLag) + ",";
  s += "\"acft\":\"" + String(cfgAcft) + "\",";
  s += "\"fw\":\"" + String(FW_VERSION) + "\",";
  s += "\"ghok\":" + String(githubConfigured() ? 1 : 0) + ",";
  s += "\"now\":" + String(millis());
  s += "}";
  return s;
}

String jsonEscape(String in) {
  in.replace("\\", "\\\\");
  in.replace("\"", "'");
  in.replace("\r", "");
  in.replace("\n", "\\n");
  return in;
}

String ghStatusJson() {
  bool newer = ghRemoteVersion.length() > 0 && ghRemoteVersion != String(FW_VERSION);
  String s = "{";
  s += "\"fw\":\"" + jsonEscape(String(FW_VERSION)) + "\",";
  s += "\"remote\":\"" + jsonEscape(ghRemoteVersion) + "\",";
  s += "\"msg\":\"" + jsonEscape(ghLastMsg) + "\",";
  s += "\"notes\":\"" + jsonEscape(ghReleaseNotes) + "\",";
  s += "\"newer\":" + String(newer ? 1 : 0) + ",";
  s += "\"busy\":" + String((otaBusy || otaTaskActive) ? 1 : 0) + ",";
  s += "\"pct\":" + String((int)otaPercent) + ",";
  s += "\"bps\":" + String((int)otaSpeedBps) + ",";
  s += "\"phase\":\"" + jsonEscape(String(otaPhaseBuf)) + "\",";
  s += "\"local\":" + String(cfgGhLocal) + ",";
  s += "\"autocheck\":" + String(cfgGhAutoCheck) + ",";
  s += "\"autoupdate\":" + String(cfgGhAutoUpdate) + ",";
  s += "\"ok\":" + String(githubConfigured() ? 1 : 0) + ",";
  s += "\"owner\":\"" + jsonEscape(String(GH_OWNER)) + "\",";
  s += "\"repo\":\"" + jsonEscape(String(GH_REPO)) + "\"";
  s += "}";
  return s;
}

String stateJson() {
  String s = "{";
  s += "\"nav\":" + String(cfgNav) + ",";
  s += "\"bcn\":" + String(cfgBcn) + ",";
  s += "\"str\":" + String(cfgStr) + ",";
  s += "\"now\":" + String(millis()) + ",";
  s += "\"man\":" + String(cfgMan) + ",";
  s += "\"sync\":" + String(cfgSync) + ",";
  s += "\"alt\":" + String(cfgAlt) + ",";
  s += "\"mtim\":" + String(cfgMtim) + ",";
  s += "\"cnt\":" + String(cfgCnt) + ",";
  s += "\"sc\":" + String(cfgSc) + ",";
  s += "\"sp\":" + String(cfgSp) + ",";
  s += "\"bc2\":" + String(cfgBc2) + ",";
  s += "\"bp\":" + String(cfgBp) + ",";
  s += "\"acft\":\"" + String(cfgAcft) + "\"";
  s += "}";
  return s;
}

const char SETUP_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>AircraftLights Wi‑Fi Setup</title>
<style>
  :root { --bg:#070b12; --card:#161b22; --border:#30363d; --text:#e6edf3; --muted:#8b949e; --accent:#2f81f7; --green:#30d158; --red:#f85149; }
  * { box-sizing:border-box; font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif; }
  body { margin:0; min-height:100vh; background:var(--bg); color:var(--text); display:flex; align-items:center; justify-content:center; padding:20px; }
  .card { width:100%; max-width:440px; background:var(--card); border:1px solid var(--border); border-radius:14px; padding:22px 22px 18px; }
  h1 { font-size:1.2rem; margin:0 0 4px; }
  .sub { font-size:0.78rem; color:var(--muted); margin:0 0 16px; line-height:1.45; }
  .step { font-size:0.7rem; color:#58a6ff; letter-spacing:0.06em; text-transform:uppercase; margin-bottom:8px; }
  .list { max-height:220px; overflow:auto; border:1px solid var(--border); border-radius:8px; margin-bottom:12px; background:rgba(13,17,23,0.55); scrollbar-width:thin; scrollbar-color:#484f58 #0d1117; }
  .list::-webkit-scrollbar { width:8px; }
  .list::-webkit-scrollbar-track { background:#0d1117; border-radius:8px; }
  .list::-webkit-scrollbar-thumb { background:#484f58; border-radius:8px; border:2px solid #0d1117; }
  .list::-webkit-scrollbar-thumb:hover { background:#6e7681; }
  .list::-webkit-scrollbar-button { display:none; width:0; height:0; }
  .net { display:flex; justify-content:space-between; gap:8px; padding:10px 12px; border-bottom:1px solid var(--border); cursor:pointer; font-size:0.86rem; }
  .net:last-child { border-bottom:0; }
  .net:hover, .net.active { background:#1f2937; }
  .net .rssi { color:var(--muted); font-size:0.75rem; font-variant-numeric:tabular-nums; }
  .field { margin-bottom:10px; }
  .field label { display:block; font-size:0.72rem; color:var(--muted); margin-bottom:4px; }
  .field input { width:100%; background:#0d1117; border:1px solid var(--border); border-radius:7px; color:var(--text); padding:10px 12px; font-size:0.9rem; }
  .row { display:flex; gap:8px; margin-top:12px; }
  button { flex:1; background:var(--accent); color:#fff; border:1px solid var(--accent); padding:11px 12px; border-radius:8px; cursor:pointer; font-weight:600; font-size:0.86rem; display:inline-flex; align-items:center; justify-content:center; gap:8px; }
  button.secondary { background:#21262d; border-color:var(--border); color:var(--text); }
  button:disabled { opacity:0.55; cursor:not-allowed; }
  .spin { width:14px; height:14px; border:2px solid rgba(139,148,158,0.35); border-top-color:var(--accent); border-radius:50%; animation:spin .7s linear infinite; flex-shrink:0; }
  @keyframes spin { to { transform:rotate(360deg); } }
  #msg { font-size:0.8rem; color:var(--muted); min-height:1.3em; margin-top:12px; line-height:1.4; display:flex; align-items:center; gap:8px; }
  #msg.ok { color:var(--green); }
  #msg.err { color:var(--red); }
  .hint { font-size:0.7rem; color:var(--muted); margin-top:14px; line-height:1.4; }
</style>
</head>
<body>
  <div class="card">
    <div class="step" id="stepLbl">Step 1 of 2</div>
    <h1>Connect AircraftLights</h1>
    <p class="sub">If Windows opens <strong>MSN</strong>, your PC still has internet (Ethernet/other Wi‑Fi). Disconnect those, stay on <strong>AircraftLights-Setup</strong> only, then open <strong>http://4.3.2.1/</strong>. Pick your home network below.</p>
    <div id="panelScan">
      <div class="row" style="margin:0 0 8px;">
        <button type="button" id="btnScan" class="secondary"><span id="scanSpin" class="spin" style="display:none"></span><span id="scanLbl">Scan networks</span></button>
      </div>
      <div class="list" id="netList"><div class="net"><span style="color:var(--muted)">Tap Scan to find routers…</span></div></div>
      <div class="field"><label>Network (SSID)</label><input id="ssid" maxlength="32" placeholder="Select or type SSID"></div>
      <div class="field"><label>Password</label><input id="pass" type="password" maxlength="64" placeholder="Router password"></div>
      <div class="row"><button type="button" id="btnGo">Save &amp; Connect</button></div>
    </div>
    <div id="panelDone" style="display:none;">
      <p class="sub" id="doneText" style="margin:0;"></p>
      <div class="row"><button type="button" id="btnOpen">Open dashboard</button></div>
    </div>
    <div id="msg"></div>
    <div class="row" id="manualRow" style="display:none;margin-top:8px;">
      <button type="button" id="btnOpenManual" class="secondary">Open manually if redirect doesn’t start</button>
    </div>
    <p class="hint">Hotspot: <strong>AircraftLights-Setup</strong> (open) · Portal: <strong>http://4.3.2.1/</strong> · Hold <strong>BOOT</strong> 2s at reset to reopen setup.</p>
  </div>
<script>
const list = document.getElementById('netList');
const ssidEl = document.getElementById('ssid');
const passEl = document.getElementById('pass');
const msg = document.getElementById('msg');
const btnScan = document.getElementById('btnScan');
const btnGo = document.getElementById('btnGo');
const panelScan = document.getElementById('panelScan');
const panelDone = document.getElementById('panelDone');
const doneText = document.getElementById('doneText');
const stepLbl = document.getElementById('stepLbl');
const manualRow = document.getElementById('manualRow');
let dashUrl = 'http://aircraftlights.local/';
let probeTimer = null;

const scanSpin = document.getElementById('scanSpin');
const scanLbl = document.getElementById('scanLbl');

function setMsg(t, cls, spinning){
  msg.className = cls||'';
  if (spinning) {
    msg.innerHTML = '<span class="spin" aria-hidden="true"></span><span></span>';
    msg.lastChild.textContent = t||'';
  } else {
    msg.textContent = t||'';
  }
}

function setScanning(on){
  btnScan.disabled = on;
  scanSpin.style.display = on ? 'inline-block' : 'none';
  scanLbl.textContent = on ? 'Scanning…' : 'Scan networks';
}

function rssiLabel(v){
  if (v >= -55) return 'Strong';
  if (v >= -70) return 'Good';
  if (v >= -80) return 'Fair';
  return 'Weak';
}

btnScan.onclick = ()=>{
  setScanning(true);
  setMsg('Looking for Wi‑Fi networks…', '', true);
  fetch('/wifi/scan', {cache:'no-store'}).then(r=>r.json()).then(d=>{
    const nets = d.networks || [];
    list.innerHTML = '';
    if (!nets.length) {
      list.innerHTML = '<div class="net"><span style="color:var(--muted)">No networks found - try again</span></div>';
    }
    nets.forEach(n=>{
      const el = document.createElement('div');
      el.className = 'net';
      el.innerHTML = '<span>' + (n.secure ? '🔒 ' : '') + n.ssid + '</span><span class="rssi">' + rssiLabel(n.rssi) + ' ' + n.rssi + 'dBm</span>';
      el.onclick = ()=>{
        [...list.children].forEach(c=>c.classList.remove('active'));
        el.classList.add('active');
        ssidEl.value = n.ssid;
        passEl.focus();
      };
      list.appendChild(el);
    });
    setMsg(nets.length ? ('Found ' + nets.length + ' network(s)') : '');
  }).catch(()=>setMsg('Scan failed','err')).finally(()=>setScanning(false));
};

function startProbe(ip){
  const urls = [];
  if (ip) urls.push('http://' + ip + '/');
  urls.push('http://aircraftlights.local/');
  dashUrl = urls[0];
  let i = 0;
  if (probeTimer) clearInterval(probeTimer);
  probeTimer = setInterval(()=>{
    const u = urls[i % urls.length];
    i++;
    fetch(u + 'config', {cache:'no-store', mode:'cors'})
      .then(r=>{ if (!r.ok) throw 0; dashUrl = u; clearInterval(probeTimer); location.replace(u); })
      .catch(()=>{});
  }, 1600);
}

btnGo.onclick = ()=>{
  const ssid = ssidEl.value.trim();
  const pass = passEl.value;
  if (!ssid) { setMsg('Select or enter an SSID','err'); return; }
  btnGo.disabled = true; btnScan.disabled = true;
  stepLbl.textContent = 'Step 2 of 2';
  setMsg('Saving & joining “' + ssid + '”… keep this page open.');
  const body = 'ssid=' + encodeURIComponent(ssid) + '&pass=' + encodeURIComponent(pass);
  fetch('/wifi/connect', {method:'POST', headers:{'Content-Type':'application/x-www-form-urlencoded'}, body, cache:'no-store'})
    .then(r=>r.json()).then(d=>{
      if (!d.ok) {
        setMsg(d.msg || 'Could not connect - check password','err');
        btnGo.disabled = false; btnScan.disabled = false;
        stepLbl.textContent = 'Step 1 of 2';
        return;
      }
      panelScan.style.display = 'none';
      panelDone.style.display = 'block';
      manualRow.style.display = 'flex';
      dashUrl = d.ip ? ('http://' + d.ip + '/') : 'http://aircraftlights.local/';
      doneText.innerHTML = 'Joined <strong>' + (d.ssid||ssid) + '</strong> as <strong>' + (d.ip||'…') + '</strong>. Setup hotspot is closing - reconnect this browser to that Wi‑Fi, then this page opens the dashboard.';
      setMsg('Waiting for your browser to reach the device on your router…','ok');
      startProbe(d.ip);
    }).catch(()=>{
      setMsg('Request failed - if the hotspot dropped, join your router and open http://aircraftlights.local/','err');
      btnGo.disabled = false; btnScan.disabled = false;
    });
};

function openDash(){ location.href = dashUrl; }
document.getElementById('btnOpen').onclick = openDash;
document.getElementById('btnOpenManual').onclick = openDash;
fetch('/wifi/status', {cache:'no-store'}).then(r=>r.json()).then(d=>{
  if (d.ssid) ssidEl.value = d.ssid;
}).catch(()=>{});
setTimeout(()=>btnScan.click(), 400);
</script>
</body>
</html>
)rawliteral";

const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, viewport-fit=cover">
<title>MSFS 2024 Exterior Lights</title>
<style>
  :root { --bg:#0d1117; --card:#161b22; --border:#30363d; --text:#e6edf3; --muted:#8b949e; --accent:#2f81f7; --green:#30d158; }
  * { box-sizing:border-box; font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif; scrollbar-width:thin; scrollbar-color:#484f58 #0d1117; }
  *::-webkit-scrollbar { width:8px; height:8px; }
  *::-webkit-scrollbar-track { background:#0d1117; border-radius:8px; }
  *::-webkit-scrollbar-thumb { background:#484f58; border-radius:8px; border:2px solid #0d1117; }
  *::-webkit-scrollbar-thumb:hover { background:#6e7681; }
  *::-webkit-scrollbar-button { display:none !important; width:0 !important; height:0 !important; }
  *::-webkit-scrollbar-corner { background:transparent; }
  html, body { height:100%; margin:0; background:var(--bg); color:var(--text); overflow:hidden; }
  body { display:flex; align-items:center; justify-content:center; padding:10px 16px; }
  .shell { width:100%; max-width:1180px; height:100%; max-height:800px; display:flex; flex-direction:column; gap:9px; overflow:hidden; min-height:0; }
  .topbar { display:flex; align-items:flex-start; justify-content:space-between; gap:14px; flex-shrink:0; max-height:42%; min-height:0; }
  .topbar-left { display:flex; flex-direction:column; gap:2px; min-width:0; flex:1; }
  h1 { font-size:1.12rem; margin:0; display:flex; align-items:center; gap:10px; flex-wrap:wrap; }
  .sub { font-size:0.73rem; color:var(--muted); }
  .sys-panel { width:300px; max-width:100%; max-height:100%; background:var(--card); border:1px solid var(--border); border-radius:10px; padding:10px 12px; flex-shrink:0; display:flex; flex-direction:column; gap:8px; overflow-y:auto; }
  .sys-head { display:flex; align-items:center; justify-content:space-between; gap:8px; }
  .sys-ver { font-size:0.72rem; color:var(--muted); }
  .sys-ver strong { color:var(--text); font-weight:600; }
  .sys-head a { color:#58a6ff; font-size:0.72rem; text-decoration:none; font-weight:600; white-space:nowrap; }
  .sys-head a:hover { text-decoration:underline; }
  .sys-panel #btnFwCheck, .sys-panel #btnFwApply { width:100%; padding:7px 10px; font-size:0.72rem; }
  .sys-panel #btnFwApply { background:var(--accent); border-color:var(--accent); color:#fff; }
  .sys-upd { display:none; flex-direction:column; gap:8px; padding-top:8px; border-top:1px solid var(--border); }
  .sys-upd.show { display:flex; }
  #fwUpdTitle { font-size:0.78rem; color:var(--text); font-weight:600; margin:0; }
  #fwUpdMsg { display:block; font-size:0.68rem; color:var(--muted); min-height:0; }
  .badge { font-size:0.7rem; padding:2px 9px; border-radius:12px; background:#1f2937; color:var(--green); border:1px solid var(--border); transition:0.2s; }
  .link-badge { font-size:0.7rem; padding:2px 9px; border-radius:12px; border:1px solid var(--border); font-weight:600; transition:0.2s; }
  .link-badge.online { background:#12261a; color:var(--green); border-color:#238636; }
  .link-badge.offline { background:#2a1214; color:#f85149; border-color:#8b2e2e; }
  .link-badge.checking { background:#1f2937; color:var(--muted); }
  .grid { flex:1; min-height:0; display:grid; grid-template-columns:1.08fr 1fr; gap:11px; overflow:hidden; }
  .col { display:flex; flex-direction:column; gap:11px; min-height:0; overflow:hidden; }
  .card { background:var(--card); border:1px solid var(--border); border-radius:10px; padding:10px 14px; display:flex; flex-direction:column; justify-content:flex-start; gap:4px; min-height:0; overflow:auto; flex:0 1 auto; }
  .card.grow { flex:1 1 0; }
  h2 { font-size:0.78rem; margin:0 0 6px; color:#c9d1d9; letter-spacing:0.04em; text-transform:uppercase; display:flex; justify-content:space-between; align-items:center; flex-shrink:0; gap:8px; }
  .stage { position:relative; flex:1; min-height:120px; background:radial-gradient(circle at 50% 48%, #1a2333 0%, #0b0f15 88%); border:1px solid var(--border); border-radius:8px; overflow:hidden; display:flex; align-items:center; justify-content:center; }
  .plane-svg { width:100%; height:100%; max-width:440px; max-height:360px; filter:drop-shadow(0 12px 18px rgba(0,0,0,0.65)); }
  .acft-badge {
    position:absolute; left:50%; bottom:10px; transform:translateX(-50%);
    max-width:calc(100% - 24px); z-index:2; pointer-events:none;
    padding:5px 12px; border-radius:8px; text-align:center;
    background:rgba(227,179,65,0.12); border:1px solid #e3b341;
    color:#e3b341; font-size:0.72rem; font-weight:700; letter-spacing:0.02em;
    white-space:nowrap; overflow:hidden; text-overflow:ellipsis;
    box-shadow:0 0 0 1px rgba(227,179,65,0.08), 0 6px 16px rgba(0,0,0,0.35);
  }
  .acft-badge .acft-badge-kicker { display:block; font-size:0.58rem; font-weight:600; opacity:0.85; letter-spacing:0.06em; text-transform:uppercase; margin-bottom:1px; }
  .acft-badge.dim { opacity:0.55; border-color:#8a7340; color:#c9b06a; background:rgba(227,179,65,0.06); }
  .btn-group { display:grid; grid-template-columns:1fr 1fr; gap:7px; }
  .btn-3 { display:grid; grid-template-columns:1fr 1fr 1fr; gap:7px; margin-top:7px; }
  .btn-phase { display:grid; grid-template-columns:repeat(5, 1fr); gap:6px; margin-top:7px; }
  .btn-acft { display:grid; grid-template-columns:repeat(3, 1fr); gap:6px; margin-bottom:6px; }
  .acft-select-wrap { margin-bottom:8px; }
  .acft-select-wrap label { display:block; font-size:0.72rem; color:var(--muted); margin-bottom:4px; }
  #acftSelect { width:100%; background:#0d1117; color:var(--text); border:1px solid var(--border); border-radius:7px; padding:8px 10px; font-size:0.8rem; font-weight:600; }
  #acftSelect:disabled { opacity:0.45; cursor:not-allowed; }
  #acftSelect:focus { outline:none; border-color:#58a6ff; }
  button { background:#21262d; color:var(--text); border:1px solid var(--border); padding:6px 6px; border-radius:7px; cursor:pointer; font-weight:600; font-size:0.74rem; transition:0.15s; touch-action:manipulation; }
  button:hover:not(:disabled) { border-color:#58a6ff; }
  button.active { background:var(--accent); border-color:var(--accent); color:#fff; }
  button.off-btn { background:#3d1214; border-color:#8b2e2e; color:#f85149; margin-top:7px; width:100%; }
  button.off-btn:hover:not(:disabled) { border-color:#f85149; background:#4d1719; }
  button:disabled { opacity:0.38; cursor:not-allowed; }
  .row { display:flex; align-items:center; justify-content:space-between; margin-bottom:5px; gap:8px; }
  .row:last-child { margin-bottom:0; }
  .row-ctrl { display:flex; align-items:center; gap:8px; flex-shrink:0; min-width:0; }
  label { font-size:0.77rem; font-weight:500; }
  .hint { font-size:0.65rem; color:var(--muted); display:block; }
  input[type=range] { width:150px; accent-color:var(--accent); cursor:pointer; height:12px; }
  input[type=range]:disabled { opacity:0.38; cursor:not-allowed; }
  .val { width:46px; text-align:right; font-variant-numeric:tabular-nums; font-size:0.74rem; color:var(--muted); flex-shrink:0; }
  .fw-bar { height:7px; background:#0d1117; border:1px solid var(--border); border-radius:6px; overflow:hidden; margin:8px 0 6px; }
  .fw-fill { height:100%; width:0%; background:var(--accent); transition:width 0.2s ease; }
  .fw-notes { margin:0 0 2px; padding:8px 10px; background:#0d1117; border:1px solid var(--border); border-radius:7px; }
  .fw-notes-label { font-size:0.62rem; letter-spacing:0.06em; text-transform:uppercase; color:#58a6ff; margin-bottom:4px; font-weight:600; }
  .fw-notes-body { color:#c9d1d9; font-size:0.7rem; white-space:pre-wrap; line-height:1.4; max-height:72px; overflow:auto; overflow-x:hidden; }
  .fw-spin { display:inline-block; width:11px; height:11px; border:2px solid rgba(139,148,158,0.35); border-top-color:var(--accent); border-radius:50%; animation:fwspin .7s linear infinite; vertical-align:-2px; margin-right:6px; }
  #fwProgRow { font-size:0.68rem; color:var(--muted); }
  @keyframes fwspin { to { transform:rotate(360deg); } }

  /* Tablet / phone: scrollable single column, no clipped overlays */
  @media (max-width: 860px) {
    html, body { height:auto; min-height:100%; overflow-x:hidden; overflow-y:auto; -webkit-overflow-scrolling:touch; }
    body { align-items:flex-start; justify-content:flex-start; padding:12px 12px calc(20px + env(safe-area-inset-bottom, 0px)); }
    .shell { max-height:none; height:auto; overflow:visible; gap:12px; }
    .topbar { flex-direction:column; max-height:none; gap:10px; }
    .topbar-left .sub { display:none; }
    h1 { font-size:1.02rem; gap:6px; line-height:1.35; }
    .badge, .link-badge { font-size:0.65rem; padding:3px 8px; }
    .sys-panel { width:100%; max-height:none; overflow:visible; }
    .sys-panel #btnFwCheck, .sys-panel #btnFwApply { min-height:42px; font-size:0.8rem; }
    .grid { grid-template-columns:1fr; overflow:visible; gap:12px; }
    .col { overflow:visible; gap:12px; }
    .card { overflow:visible; flex:none !important; padding:14px; gap:8px; }
    .card.grow { flex:none !important; }
    h2 { flex-wrap:wrap; align-items:flex-start; margin-bottom:2px; }
    h2 .hint { width:100%; margin-top:2px; }
    .stage { flex:none; width:100%; min-height:0; height:auto; aspect-ratio:1.35 / 1; max-height:320px; }
    .plane-svg { max-width:100%; max-height:100%; height:100%; width:100%; }
    .btn-group, .btn-3, .btn-phase, .btn-acft { gap:8px; }
    .btn-phase { grid-template-columns:repeat(2, 1fr); }
    .btn-phase button:last-child { grid-column:1 / -1; }
    .btn-acft { grid-template-columns:repeat(2, 1fr); }
    button { min-height:44px; padding:10px 8px; font-size:0.8rem; }
    button.off-btn { min-height:48px; margin-top:4px; }
    .row { flex-direction:column; align-items:stretch; gap:6px; margin-bottom:14px; }
    .row-ctrl, .row > div:last-child { display:flex !important; align-items:center; width:100%; gap:10px; }
    input[type=range] { width:100%; flex:1; min-width:0; height:28px; }
    .val { width:52px; font-size:0.8rem; }
    label { font-size:0.82rem; }
    .hint { font-size:0.7rem; line-height:1.35; }
  }

  @media (max-width: 420px) {
    body { padding:10px 8px 24px; }
    .btn-group { grid-template-columns:1fr; }
    .btn-3 { grid-template-columns:1fr; }
    h1 { font-size:0.95rem; }
    .stage { aspect-ratio:1.2 / 1; max-height:280px; }
  }
</style>
</head>
<body>
<div class="shell">
  <div class="topbar">
    <div class="topbar-left">
      <h1>MSFS 2024 Exterior Lights <span class="link-badge checking" id="linkBadge">…</span> <span class="badge" id="statusBadge">SAVED IN FLASH</span></h1>
      <span class="sub">ESP32-S3 5-Channel Hardware &amp; Live Browser Simulator (UDP :4210)</span>
    </div>
    <div class="sys-panel">
      <div class="sys-head">
        <div class="sys-ver">Version <strong id="fwVer">…</strong></div>
        <a href="/update">Settings</a>
      </div>
      <div id="fwUpdMsg"></div>
      <button type="button" id="btnFwCheck">Check for updates</button>
      <div class="sys-upd" id="fwUpdPanel">
        <div id="fwUpdTitle"></div>
        <div class="fw-notes" id="fwNotes" style="display:none;"><div class="fw-notes-label">What&apos;s new</div><div class="fw-notes-body" id="fwNotesBody"></div></div>
        <div class="fw-bar" id="fwBarWrap" style="display:none;"><div class="fw-fill" id="fwBar"></div></div>
        <div id="fwProgRow" style="display:none;"><span class="fw-spin" id="fwSpin"></span><span id="fwProgText"></span></div>
        <button type="button" id="btnFwApply">Update</button>
      </div>
    </div>
  </div>

  <div class="grid">
    <!-- LEFT COLUMN: 4-ENGINE AIRLINER + SWITCHES / PHASES -->
    <div class="col">
      <div class="card grow">
        <h2>Live LED Output Monitor <span class="hint" id="modeBadge">Synced L+R Strobes (1x)</span></h2>
        <div class="stage">
          <svg class="plane-svg" viewBox="-45 0 450 300" fill="none">
            <defs>
              <linearGradient id="fuseGrad" x1="167" y1="0" x2="193" y2="0" gradientUnits="userSpaceOnUse">
                <stop offset="0%" stop-color="#222a36"/>
                <stop offset="50%" stop-color="#364152"/>
                <stop offset="100%" stop-color="#222a36"/>
              </linearGradient>
              <linearGradient id="wingL" x1="180" y1="120" x2="36" y2="185" gradientUnits="userSpaceOnUse">
                <stop offset="0%" stop-color="#2c3545"/>
                <stop offset="100%" stop-color="#1b222c"/>
              </linearGradient>
              <linearGradient id="wingR" x1="180" y1="120" x2="324" y2="185" gradientUnits="userSpaceOnUse">
                <stop offset="0%" stop-color="#2c3545"/>
                <stop offset="100%" stop-color="#1b222c"/>
              </linearGradient>
              <radialGradient id="glowRed"><stop offset="0%" stop-color="#ff3b30" stop-opacity="0.95"/><stop offset="45%" stop-color="#ff3b30" stop-opacity="0.35"/><stop offset="100%" stop-color="#ff3b30" stop-opacity="0"/></radialGradient>
              <radialGradient id="glowGreen"><stop offset="0%" stop-color="#30d158" stop-opacity="0.95"/><stop offset="45%" stop-color="#30d158" stop-opacity="0.35"/><stop offset="100%" stop-color="#30d158" stop-opacity="0"/></radialGradient>
              <radialGradient id="glowWhite"><stop offset="0%" stop-color="#ffffff" stop-opacity="1"/><stop offset="45%" stop-color="#dbeafe" stop-opacity="0.45"/><stop offset="100%" stop-color="#ffffff" stop-opacity="0"/></radialGradient>
            </defs>

            <!-- Radar Range Rings -->
            <circle cx="180" cy="150" r="82" stroke="#30363d" stroke-width="0.7" stroke-dasharray="3 3" opacity="0.5"/>
            <circle cx="180" cy="150" r="136" stroke="#30363d" stroke-width="0.7" stroke-dasharray="3 3" opacity="0.35"/>

            <!-- 4 UNDER-WING TURBOFAN ENGINES -->
            <g>
              <rect x="76" y="137" width="13" height="24" rx="4.5" fill="#181e28" stroke="#5c697d" stroke-width="1"/>
              <line x1="78" y1="137" x2="87" y2="137" stroke="#a3b1c6" stroke-width="1.8"/>
              <path d="M80 161 L85 161 L84 165 L81 165 Z" fill="#2c3545" stroke="#5c697d" stroke-width="0.8"/>
            </g>
            <g>
              <rect x="121" y="114" width="15" height="28" rx="5" fill="#181e28" stroke="#5c697d" stroke-width="1.1"/>
              <line x1="123" y1="114" x2="134" y2="114" stroke="#a3b1c6" stroke-width="2"/>
              <path d="M126 142 L131 142 L130 147 L127 147 Z" fill="#2c3545" stroke="#5c697d" stroke-width="0.8"/>
            </g>
            <g>
              <rect x="224" y="114" width="15" height="28" rx="5" fill="#181e28" stroke="#5c697d" stroke-width="1.1"/>
              <line x1="226" y1="114" x2="237" y2="114" stroke="#a3b1c6" stroke-width="2"/>
              <path d="M229 142 L234 142 L233 147 L230 147 Z" fill="#2c3545" stroke="#5c697d" stroke-width="0.8"/>
            </g>
            <g>
              <rect x="271" y="137" width="13" height="24" rx="4.5" fill="#181e28" stroke="#5c697d" stroke-width="1"/>
              <line x1="273" y1="137" x2="282" y2="137" stroke="#a3b1c6" stroke-width="1.8"/>
              <path d="M275 161 L280 161 L279 165 L276 165 Z" fill="#2c3545" stroke="#5c697d" stroke-width="0.8"/>
            </g>

            <!-- Left & Right Swept Main Wings -->
            <path d="M167 108 L40 174 L38 184 L167 156 Z" fill="url(#wingL)" stroke="#58657a" stroke-width="1.2" stroke-linejoin="round"/>
            <path d="M193 108 L320 174 L322 184 L193 156 Z" fill="url(#wingR)" stroke="#58657a" stroke-width="1.2" stroke-linejoin="round"/>

            <!-- Wing Panel Lines & Flap Tracks -->
            <path d="M166 138 L46 178" stroke="#485366" stroke-width="0.8"/>
            <path d="M194 138 L314 178" stroke="#485366" stroke-width="0.8"/>
            <line x1="128" y1="150" x2="128" y2="167" stroke="#485366" stroke-width="1.1"/>
            <line x1="83" y1="162" x2="83" y2="176" stroke="#485366" stroke-width="1.1"/>
            <line x1="232" y1="150" x2="232" y2="167" stroke="#485366" stroke-width="1.1"/>
            <line x1="277" y1="162" x2="277" y2="176" stroke="#485366" stroke-width="1.1"/>

            <!-- Winglets -->
            <path d="M40 174 L30 165 L32 183 L38 184 Z" fill="#3a4659" stroke="#6e7c91" stroke-width="1"/>
            <path d="M320 174 L330 165 L328 183 L322 184 Z" fill="#3a4659" stroke="#6e7c91" stroke-width="1"/>

            <!-- Horizontal Stabilizers -->
            <path d="M172 232 L124 264 L124 271 L174 256 Z" fill="#252d3a" stroke="#58657a" stroke-width="1.1" stroke-linejoin="round"/>
            <path d="M188 232 L236 264 L236 271 L186 256 Z" fill="#252d3a" stroke="#58657a" stroke-width="1.1" stroke-linejoin="round"/>

            <!-- Fuselage Body -->
            <path d="M180 22 C191 22 195 44 195 64 L195 226 C195 248 186 272 180 278 C174 272 165 248 165 226 L165 64 C165 44 169 22 180 22 Z" fill="url(#fuseGrad)" stroke="#768499" stroke-width="1.3"/>

            <!-- Cockpit Windshield Panes -->
            <path d="M171 42 L176 37 L180 37 L180 43 L172 46 Z" fill="#0d1117" stroke="#8b949e" stroke-width="0.8"/>
            <path d="M189 42 L184 37 L180 37 L180 43 L188 46 Z" fill="#0d1117" stroke="#8b949e" stroke-width="0.8"/>

            <!-- Wing-Root Fairing & Vertical Stabilizer Fin -->
            <rect x="167" y="104" width="26" height="58" rx="8" fill="#232b38" stroke="#4f5b6e" stroke-width="0.9"/>
            <path d="M180 218 L182 276 L178 276 Z" fill="#465366" stroke="#8b949e" stroke-width="1"/>

            <!-- 1. LEFT WINGTIP RED NAV -->
            <circle id="hNavL" cx="38" cy="173" r="24" fill="url(#glowRed)" opacity="0"/>
            <circle id="bNavL_dot" cx="38" cy="173" r="4.5" fill="#21262d" stroke="#58657a" stroke-width="1"/>
            <g transform="translate(-38, 152)">
              <rect x="0" y="0" width="64" height="15" rx="4" fill="#0d1117" fill-opacity="0.85" stroke="#30363d" stroke-width="0.8"/>
              <text id="txtNavL" x="32" y="10.5" fill="#c9d1d9" font-size="8.5" font-weight="600" text-anchor="middle">L NAV 0%</text>
            </g>

            <!-- 2. LEFT WINGTIP WHITE STROBE -->
            <circle id="hStrL" cx="36" cy="185" r="28" fill="url(#glowWhite)" opacity="0"/>
            <circle id="bStrL_dot" cx="36" cy="185" r="4.5" fill="#21262d" stroke="#58657a" stroke-width="1"/>
            <g transform="translate(-40, 192)">
              <rect x="0" y="0" width="68" height="15" rx="4" fill="#0d1117" fill-opacity="0.85" stroke="#30363d" stroke-width="0.8"/>
              <text id="txtStrL" x="34" y="10.5" fill="#c9d1d9" font-size="8.2" font-weight="600" text-anchor="middle">L STR 0%</text>
            </g>

            <!-- 3. RIGHT WINGTIP GREEN NAV -->
            <circle id="hNavR" cx="322" cy="173" r="24" fill="url(#glowGreen)" opacity="0"/>
            <circle id="bNavR_dot" cx="322" cy="173" r="4.5" fill="#21262d" stroke="#58657a" stroke-width="1"/>
            <g transform="translate(334, 152)">
              <rect x="0" y="0" width="64" height="15" rx="4" fill="#0d1117" fill-opacity="0.85" stroke="#30363d" stroke-width="0.8"/>
              <text id="txtNavR" x="32" y="10.5" fill="#c9d1d9" font-size="8.5" font-weight="600" text-anchor="middle">R NAV 0%</text>
            </g>

            <!-- 4. RIGHT WINGTIP WHITE STROBE -->
            <circle id="hStrR" cx="324" cy="185" r="28" fill="url(#glowWhite)" opacity="0"/>
            <circle id="bStrR_dot" cx="324" cy="185" r="4.5" fill="#21262d" stroke="#58657a" stroke-width="1"/>
            <g transform="translate(332, 192)">
              <rect x="0" y="0" width="68" height="15" rx="4" fill="#0d1117" fill-opacity="0.85" stroke="#30363d" stroke-width="0.8"/>
              <text id="txtStrR" x="34" y="10.5" fill="#c9d1d9" font-size="8.2" font-weight="600" text-anchor="middle">R STR 0%</text>
            </g>

            <!-- 5. UPPER FUSELAGE RED BEACON -->
            <circle id="hBcn" cx="180" cy="102" r="26" fill="url(#glowRed)" opacity="0"/>
            <circle id="bBcn_dot" cx="180" cy="102" r="4.5" fill="#21262d" stroke="#58657a" stroke-width="1"/>
            <g transform="translate(150, 77)">
              <rect x="0" y="0" width="60" height="15" rx="4" fill="#0d1117" fill-opacity="0.88" stroke="#30363d" stroke-width="0.8"/>
              <text id="txtBcn" x="30" y="10.5" fill="#c9d1d9" font-size="8.5" font-weight="600" text-anchor="middle">BCN 0%</text>
            </g>
          </svg>
          <div id="acftBadge" class="acft-badge dim" title="Aircraft blink library">
            <span class="acft-badge-kicker">Aircraft</span>
            <span id="acftBadgeName">Custom timing</span>
          </div>
        </div>
      </div>

      <div class="card">
        <h2>Master Cockpit Switches <span class="hint">5 LEDs: Nav L/R · Strobes L/R · Beacon</span></h2>
        <div class="btn-group">
          <button id="btnAuto" onclick="setMode(0)">MSFS 2024 UDP Auto</button>
          <button id="btnMan" class="active" onclick="setMode(1)">Simulation / Manual</button>
        </div>
        <div class="btn-3">
          <button id="tNav" class="active" onclick="toggle('nav')">NAV</button>
          <button id="tBcn" class="active" onclick="toggle('beacon')">BEACON</button>
          <button id="tStr" class="active" onclick="toggle('strobe')">STROBES</button>
        </div>
        <div class="btn-phase">
          <button id="phTaxi" onclick="phasePreset('taxi',1,1,0)">Taxi</button>
          <button id="phTof" onclick="phasePreset('tof',1,1,1)">Takeoff</button>
          <button id="phCruise" onclick="phasePreset('cruise',1,1,1)">Cruise</button>
          <button id="phLand" onclick="phasePreset('land',1,1,0)">Landing</button>
          <button id="phNight" onclick="phasePreset('night',1,0,0)">Night Park</button>
        </div>
        <button class="off-btn" onclick="allOff()">ALL OFF</button>
      </div>
    </div>

    <!-- RIGHT COLUMN: TIMING/SYNC + BRIGHTNESS/POWER -->
    <div class="col">
      <div class="card" id="timingCard">
        <h2>Strobe Sync &amp; Flash Timing <span class="hint" id="timingLockHint"></span></h2>
        <div class="btn-3" style="margin-top:0; margin-bottom:6px;">
          <button id="btnSync" onclick="toggleSync()">Sync L+R: OFF</button>
          <button id="btnAlt" onclick="toggleAlt()" disabled>Alt Beacon: OFF</button>
          <button id="btnTim" class="active" onclick="toggleTiming()">Pulse: AUTO</button>
        </div>
        <div class="acft-select-wrap">
          <label for="acftSelect">Aircraft blink library</label>
          <select id="acftSelect" onchange="aircraftPreset(this.value)"></select>
        </div>
        <div class="row">
          <div><label>Flashes per Burst</label><span class="hint">Pulses per strobe trigger (1x - 10x)</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="sCnt" min="1" max="10" step="1" value="1" oninput="upd()"><span class="val" id="vSCnt">1x</span></div>
        </div>
        <div class="row">
          <div><label>Strobe Cycle Speed</label><span class="hint">Repeat interval for strobe sequence</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="sCyc" min="600" max="2500" step="50" value="1200" oninput="upd()"><span class="val" id="vSCyc">1200ms</span></div>
        </div>
        <div class="row">
          <div><label>Strobe Flash Pulse</label><span class="hint" id="hintSPls">Auto-fitted to burst count &amp; cycle</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="sPls" min="15" max="150" step="5" value="50" disabled oninput="upd()"><span class="val" id="vSPls">50ms</span></div>
        </div>
        <div class="row">
          <div><label id="lblBCyc">Beacon Cycle Speed</label><span class="hint" id="hintBCyc">Independent beacon interval</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="bCyc" min="500" max="2200" step="50" value="1000" oninput="upd()"><span class="val" id="vBCyc">1000ms</span></div>
        </div>
        <div class="row">
          <div><label>Beacon Pulse Width</label><span class="hint">Duration red beacon stays lit</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="bPls" min="30" max="200" step="5" value="90" oninput="upd()"><span class="val" id="vBPls">90ms</span></div>
        </div>
      </div>

      <div class="card grow">
        <h2>Channel Brightness &amp; Power Limit</h2>
        <div class="row">
          <div><label>Left Red Nav (GPIO 4)</label><span class="hint">6.8&Omega; Resistor</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="bNavL" min="0" max="100" value="80" oninput="upd()"><span class="val" id="vNavL">80%</span></div>
        </div>
        <div class="row">
          <div><label>Right Green Nav (GPIO 5)</label><span class="hint">4.7&Omega; Resistor</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="bNavR" min="0" max="100" value="80" oninput="upd()"><span class="val" id="vNavR">80%</span></div>
        </div>
        <div class="row">
          <div><label>Left White Strobe (GPIO 6)</label><span class="hint">4.7&Omega; Flash Brightness</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="bStrL" min="0" max="100" value="100" oninput="upd()"><span class="val" id="vStrL">100%</span></div>
        </div>
        <div class="row">
          <div><label>Right White Strobe (GPIO 7)</label><span class="hint">4.7&Omega; Flash Brightness</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="bStrR" min="0" max="100" value="100" oninput="upd()"><span class="val" id="vStrR">100%</span></div>
        </div>
        <div class="row">
          <div><label>Top Red Beacon (GPIO 8)</label><span class="hint">6.8&Omega; Anti-Collision</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="bBcn" min="0" max="100" value="90" oninput="upd()"><span class="val" id="vBcn">90%</span></div>
        </div>
        <div class="row">
          <div><label>USB-A Current Safety Cap</label><span class="hint">Scales peak current draw</span></div>
          <div style="display:flex;align-items:center;"><input type="range" id="bCap" min="30" max="100" value="85" oninput="upd()"><span class="val" id="vCap">85%</span></div>
        </div>
      </div>
    </div>
  </div>
</div>

<script>
const statusEl = document.getElementById('statusBadge');
let st = { man:1, nav:1, beacon:1, strobe:1, sync:1, alt:0, mtim:0 };
let activeAircraft = 'boeing';
let activePhase = '';
let saveBadgeTimer = null;
let syncTimer = null;
let syncInFlight = false;
let syncPending = false;
let espClockOffset = null; // espMillis ≈ performance.now() + espClockOffset
// Physical LEDs lag the math slightly (PWM/driver + perception); adjustable in Settings.
let previewLagMs = 0;

function applyEspClock(espNow, tSend, tRecv){
  if (typeof espNow !== 'number') return;
  const rtt = Math.max(0, tRecv - tSend);
  // Bias toward later ESP time (full RTT) so preview does not run ahead of hardware
  const sample = (espNow + rtt) - tRecv;
  espClockOffset = (espClockOffset == null) ? sample : (espClockOffset * 0.72 + sample * 0.28);
}

function espNowMs(){
  return Math.floor(performance.now() + (espClockOffset || 0) - previewLagMs);
}

// Approximate exterior strobe/beacon patterns (not official OEM timing).
// Keep ids short (<=23 chars). Groups feed the dropdown optgroups.
const AIRCRAFT = {
  // Families / generic
  boeing:  { label:'Boeing (generic 1×)', group:'Families', sync:1, alt:0, cnt:1, sc:1200, sp:50, bc:1000, bp:90 },
  airbus:  { label:'Airbus (generic 2×)', group:'Families', sync:1, alt:1, cnt:2, sc:1100, sp:45, bc:1100, bp:100 },
  embraer: { label:'Embraer (generic 2×)', group:'Families', sync:1, alt:0, cnt:2, sc:1200, sp:50, bc:1000, bp:90 },
  cessna:  { label:'GA / Cessna (alt 1×)', group:'Families', sync:0, alt:0, cnt:1, sc:1200, sp:60, bc:1200, bp:100 },
  comet:   { label:'Whelen CometFlash 4×', group:'Families', sync:1, alt:0, cnt:4, sc:1400, sp:35, bc:1100, bp:90 },
  bizjet:  { label:'Bizjet (generic 2×)', group:'Families', sync:1, alt:1, cnt:2, sc:1000, sp:40, bc:1000, bp:80 },
  // Boeing
  b737:    { label:'Boeing 737 / MAX', group:'Boeing', sync:1, alt:0, cnt:1, sc:1200, sp:50, bc:1000, bp:90 },
  b747:    { label:'Boeing 747', group:'Boeing', sync:1, alt:0, cnt:1, sc:1250, sp:55, bc:1050, bp:95 },
  b757:    { label:'Boeing 757', group:'Boeing', sync:1, alt:0, cnt:1, sc:1200, sp:50, bc:1000, bp:90 },
  b767:    { label:'Boeing 767', group:'Boeing', sync:1, alt:0, cnt:1, sc:1200, sp:50, bc:1000, bp:90 },
  b777:    { label:'Boeing 777', group:'Boeing', sync:1, alt:0, cnt:1, sc:1150, sp:50, bc:1000, bp:90 },
  b787:    { label:'Boeing 787', group:'Boeing', sync:1, alt:0, cnt:1, sc:1100, sp:45, bc:950, bp:85 },
  // Airbus
  a220:    { label:'Airbus A220', group:'Airbus', sync:1, alt:1, cnt:2, sc:1150, sp:45, bc:1150, bp:95 },
  a320:    { label:'Airbus A320 family', group:'Airbus', sync:1, alt:1, cnt:2, sc:1100, sp:45, bc:1100, bp:100 },
  a330:    { label:'Airbus A330', group:'Airbus', sync:1, alt:1, cnt:2, sc:1100, sp:45, bc:1100, bp:100 },
  a350:    { label:'Airbus A350', group:'Airbus', sync:1, alt:1, cnt:2, sc:1050, sp:40, bc:1050, bp:95 },
  a380:    { label:'Airbus A380', group:'Airbus', sync:1, alt:1, cnt:2, sc:1100, sp:45, bc:1100, bp:100 },
  // Regional / other airliners
  e170:    { label:'Embraer E-Jets', group:'Regional', sync:1, alt:0, cnt:2, sc:1200, sp:50, bc:1000, bp:90 },
  crj:     { label:'CRJ / Bombardier RJ', group:'Regional', sync:1, alt:0, cnt:2, sc:1150, sp:45, bc:1000, bp:90 },
  dash8:   { label:'Dash 8 / Q400', group:'Regional', sync:1, alt:0, cnt:1, sc:1200, sp:55, bc:1100, bp:95 },
  atr:     { label:'ATR 42/72', group:'Regional', sync:1, alt:0, cnt:1, sc:1250, sp:55, bc:1150, bp:95 },
  md80:    { label:'MD-80 / MD-90', group:'Regional', sync:1, alt:0, cnt:1, sc:1200, sp:50, bc:1000, bp:90 },
  // Bizjets
  citation:{ label:'Cessna Citation', group:'Bizjet', sync:1, alt:1, cnt:2, sc:1000, sp:40, bc:1000, bp:80 },
  learjet: { label:'Learjet', group:'Bizjet', sync:1, alt:1, cnt:2, sc:950, sp:40, bc:950, bp:80 },
  gulfstrm:{ label:'Gulfstream', group:'Bizjet', sync:1, alt:1, cnt:2, sc:1000, sp:40, bc:1000, bp:85 },
  challeng:{ label:'Challenger / Global', group:'Bizjet', sync:1, alt:1, cnt:2, sc:1000, sp:40, bc:1000, bp:80 },
  // GA
  c172:    { label:'Cessna 172', group:'General Aviation', sync:0, alt:0, cnt:1, sc:1200, sp:60, bc:1200, bp:100 },
  c208:    { label:'Cessna 208 Caravan', group:'General Aviation', sync:0, alt:0, cnt:1, sc:1250, sp:60, bc:1200, bp:100 },
  sr22:    { label:'Cirrus SR20/SR22', group:'General Aviation', sync:0, alt:0, cnt:1, sc:1150, sp:55, bc:1150, bp:95 },
  da40:    { label:'Diamond DA40/DA62', group:'General Aviation', sync:0, alt:0, cnt:1, sc:1200, sp:55, bc:1200, bp:100 },
  piper:   { label:'Piper (generic GA)', group:'General Aviation', sync:0, alt:0, cnt:1, sc:1200, sp:60, bc:1200, bp:100 }
};

function fillAircraftSelect(){
  const sel = document.getElementById('acftSelect');
  if (!sel) return;
  const groups = {};
  Object.entries(AIRCRAFT).forEach(([id, p])=>{
    const g = p.group || 'Other';
    if (!groups[g]) groups[g] = [];
    groups[g].push({ id, label: p.label || id });
  });
  sel.innerHTML = '';
  Object.keys(groups).forEach(g=>{
    const og = document.createElement('optgroup');
    og.label = g;
    groups[g].forEach(item=>{
      const opt = document.createElement('option');
      opt.value = item.id;
      opt.textContent = item.label;
      og.appendChild(opt);
    });
    sel.appendChild(og);
  });
  if (activeAircraft && AIRCRAFT[activeAircraft]) sel.value = activeAircraft;
  else sel.value = 'boeing';
}

function setMode(m){ st.man = m; sync(true); }
function toggle(k){ st[k] = st[k] ? 0 : 1; activePhase = ''; sync(true); }
function allOff(){
  st.man = 1;
  st.nav = 0; st.beacon = 0; st.strobe = 0;
  activePhase = '';
  sync(true);
}
function phasePreset(name, nav, bcn, str){
  st.man = 1;
  st.nav = nav; st.beacon = bcn; st.strobe = str;
  activePhase = name;
  sync(true);
}
function toggleSync(){
  st.sync = st.sync ? 0 : 1;
  if (!st.sync) st.alt = 0;
  activeAircraft = '';
  upd(true);
}
function toggleAlt(){
  if (!st.sync) return;
  st.alt = st.alt ? 0 : 1;
  activeAircraft = '';
  upd(true);
}
function toggleTiming(){
  st.mtim = st.mtim ? 0 : 1;
  activeAircraft = '';
  upd(true);
}
function aircraftPreset(name){
  const p = AIRCRAFT[name];
  if (!p) return;
  activeAircraft = name;
  st.man = 1;
  st.sync = p.sync;
  st.alt = p.alt;
  st.mtim = 0;
  sCnt.value = p.cnt;
  sCyc.value = p.sc;
  sPls.value = p.sp;
  bCyc.value = p.bc;
  bPls.value = p.bp;
  st.nav = 1; st.beacon = 1; st.strobe = 1;
  upd(true);
}

function computeAutoPulse(){
  const cnt = Number(sCnt.value);
  const sc  = Number(sCyc.value);
  const split = (!st.sync || st.alt) ? 0.44 : 0.72;
  const budget = sc * split;
  const raw = Math.floor(budget / (cnt * 2.1 - 1.1));
  return Math.max(15, Math.min(70, Math.round(raw / 5) * 5));
}

function applyUiLabels(){
  ['NavL','NavR','StrL','StrR','Bcn','Cap'].forEach(id=>{
    document.getElementById('v'+id).innerText = document.getElementById('b'+id).value + '%';
  });
  vSCnt.innerText = sCnt.value + 'x';
  vSCyc.innerText = sCyc.value + 'ms';
  vSPls.innerText = sPls.value + 'ms';
  vBCyc.innerText = bCyc.value + 'ms';
  vBPls.innerText = bPls.value + 'ms';

  btnAuto.className = st.man ? '' : 'active';
  btnMan.className  = st.man ? 'active' : '';
  tNav.className = st.nav ? 'active' : '';
  tBcn.className = st.beacon ? 'active' : '';
  tStr.className = st.strobe ? 'active' : '';

  phTaxi.className   = activePhase === 'taxi'  ? 'active' : '';
  phTof.className    = activePhase === 'tof'   ? 'active' : '';
  phCruise.className = activePhase === 'cruise'? 'active' : '';
  phLand.className   = activePhase === 'land'  ? 'active' : '';
  phNight.className  = activePhase === 'night' ? 'active' : '';

  const acftSel = document.getElementById('acftSelect');
  if (acftSel && activeAircraft && AIRCRAFT[activeAircraft]) acftSel.value = activeAircraft;

  btnSync.className = st.sync ? 'active' : '';
  btnSync.innerText = st.sync ? 'Sync L+R: ON' : 'Sync L+R: OFF';

  btnAlt.disabled = !st.sync;
  btnAlt.className = (st.sync && st.alt) ? 'active' : '';
  btnAlt.innerText = (st.sync && st.alt) ? 'Alt Beacon: ON' : 'Alt Beacon: OFF';

  btnTim.className = !st.mtim ? 'active' : '';
  btnTim.innerText = !st.mtim ? 'Pulse: AUTO' : 'Pulse: MANUAL';
  sPls.disabled = !st.mtim;
  hintSPls.innerText = !st.mtim ? 'Auto-fitted to burst count & cycle' : 'Manual pulse override active';

  const locked = (st.sync && st.alt);
  bCyc.disabled = locked;
  hintBCyc.innerText = locked ? 'Fires strictly after strobe burst finishes' : 'Independent beacon interval';

  // MSFS UDP Auto: timing is driven by detected aircraft - lock the whole timing card
  const msfsLock = !st.man;
  const timingControls = [
    btnSync, btnAlt, btnTim,
    document.getElementById('acftSelect'),
    sCnt, sCyc, sPls, bCyc, bPls
  ];
  timingControls.forEach(el=>{
    if (!el) return;
    if (msfsLock) el.disabled = true;
    else if (el === btnAlt) el.disabled = !st.sync;
    else if (el === sPls) el.disabled = !st.mtim;
    else if (el === bCyc) el.disabled = locked;
    else el.disabled = false;
  });
  const lockHint = document.getElementById('timingLockHint');
  const acftLabel = (activeAircraft && AIRCRAFT[activeAircraft])
    ? AIRCRAFT[activeAircraft].label
    : (activeAircraft || '');
  if (lockHint) {
    lockHint.textContent = msfsLock
      ? ('MSFS auto' + (acftLabel ? (': ' + acftLabel) : ''))
      : '';
  }
  const timingCard = document.getElementById('timingCard');
  if (timingCard) timingCard.style.opacity = msfsLock ? '0.72' : '1';

  const badge = document.getElementById('acftBadge');
  const badgeName = document.getElementById('acftBadgeName');
  const badgeKicker = badge ? badge.querySelector('.acft-badge-kicker') : null;
  if (badge && badgeName && badgeKicker) {
    if (acftLabel) {
      badgeKicker.textContent = msfsLock ? 'Detected' : 'Library';
      badgeName.textContent = acftLabel;
      badge.classList.remove('dim');
      badge.title = msfsLock
        ? ('MSFS detected: ' + acftLabel)
        : ('Aircraft blink library: ' + acftLabel);
    } else {
      badgeKicker.textContent = 'Aircraft';
      badgeName.textContent = 'Custom timing';
      badge.classList.add('dim');
      badge.title = 'No library match - custom flash timing';
    }
  }

  const modeTxt = !st.sync
    ? `Alternating L/R (${sCnt.value}x)`
    : (st.alt ? `Synced L+R / Seq Beacon (${sCnt.value}x)` : `Synced L+R Strobes (${sCnt.value}x)`);
  modeBadge.innerText = modeTxt;
}

function upd(push = true){
  if (!st.mtim) {
    sPls.value = computeAutoPulse();
  }
  if (push) matchAircraftFromConfig();
  applyUiLabels();
  if (push) sync(true);
}

function flushSync(){
  syncTimer = null;
  if (syncInFlight) {
    syncPending = true;
    return;
  }
  syncInFlight = true;
  syncPending = false;
  const q = `/set?man=${st.man}&nav=${st.nav}&bcn=${st.beacon}&str=${st.strobe}`
          + `&sync=${st.sync}&alt=${st.alt}&cnt=${sCnt.value}&mtim=${st.mtim}`
          + `&nl=${bNavL.value}&nr=${bNavR.value}&sl=${bStrL.value}&sr=${bStrR.value}&bc=${bBcn.value}&cap=${bCap.value}`
          + `&sc=${sCyc.value}&sp=${sPls.value}&bc2=${bCyc.value}&bp=${bPls.value}`
          + `&acft=${encodeURIComponent(activeAircraft || '')}`;
  const tSend = performance.now();
  fetch(q, { cache: 'no-store' }).then(r=>r.json().catch(()=>({})).then(d=>({d, tRecv: performance.now()}))).then(({d, tRecv})=>{
    if (d && typeof d.now === 'number') applyEspClock(d.now, tSend, tRecv);
    clearTimeout(saveBadgeTimer);
    saveBadgeTimer = setTimeout(()=>{
      statusEl.innerText = 'SAVED IN FLASH';
      statusEl.style.color = '#30d158';
    }, 850);
  }).catch(()=>{
    statusEl.innerText = 'OFFLINE';
    statusEl.style.color = '#f85149';
  }).finally(()=>{
    syncInFlight = false;
    if (syncPending) flushSync();
  });
}

function sync(push){
  applyUiLabels();
  if (!push) return;
  statusEl.innerText = 'SAVING...';
  statusEl.style.color = '#e3b341';
  if (!syncTimer) {
    syncTimer = setTimeout(flushSync, 40);
  }
}

function isBurstActive(phase, offset, pulse, gap, count){
  if (phase < offset) return false;
  const rel = phase - offset;
  const step = pulse + gap;
  for (let i = 0; i < count; i++) {
    const start = i * step;
    if (rel >= start && rel < start + pulse) return true;
  }
  return false;
}

function paintSvgLed(haloId, dotId, txtId, label, pct, color){
  const halo = document.getElementById(haloId);
  const dot  = document.getElementById(dotId);
  const txt  = document.getElementById(txtId);
  txt.textContent = `${label} ${pct}%`;
  if (pct > 0) {
    const alpha = Math.min(1, 0.35 + (pct / 100) * 0.65);
    halo.setAttribute('opacity', alpha.toFixed(2));
    halo.setAttribute('r', (16 + (pct / 100) * 16).toFixed(1));
    dot.setAttribute('fill', color);
    dot.setAttribute('stroke', '#ffffff');
    dot.setAttribute('r', (4.5 + (pct / 100) * 1.8).toFixed(1));
  } else {
    halo.setAttribute('opacity', '0');
    dot.setAttribute('fill', '#21262d');
    dot.setAttribute('stroke', '#58657a');
    dot.setAttribute('r', '4.5');
  }
}

function renderLoop(){
  // Match ESP lighting phase: same millis() timeline as updateLightingPattern()
  const t = espNowMs(), cap = Number(bCap.value) / 100;
  const pNavL = st.nav ? Math.round(Number(bNavL.value) * cap) : 0;
  const pNavR = st.nav ? Math.round(Number(bNavR.value) * cap) : 0;

  let pStrL = 0, pStrR = 0;
  if (st.strobe) {
    const cnt = Number(sCnt.value);
    const sc = Number(sCyc.value), sp = Number(sPls.value), gap = Math.round(sp * 1.1), half = Math.floor(sc / 2), sPhase = t % sc;
    const burst1 = isBurstActive(sPhase, 0, sp, gap, cnt);
    const burst2 = isBurstActive(sPhase, half, sp, gap, cnt);
    if (burst1) pStrL = Math.round(Number(bStrL.value) * cap);
    if (st.sync ? burst1 : burst2) pStrR = Math.round(Number(bStrR.value) * cap);
  }

  const cnt = Number(sCnt.value);
  const sc = Number(sCyc.value), sp = Number(sPls.value), gap = Math.round(sp * 1.1), half = Math.floor(sc / 2), sPhase = t % sc;
  const burst1 = isBurstActive(sPhase, 0, sp, gap, cnt);
  const bc = Number(bCyc.value), bp = Number(bPls.value);
  let bOn = false;
  if (st.beacon) {
    if (st.sync && st.alt && st.strobe) {
      const burstEnd = (cnt * sp) + ((cnt - 1) * gap);
      const bcnStart = Math.max(half, burstEnd + gap);
      bOn = !burst1 && (sPhase >= bcnStart && sPhase < bcnStart + bp);
    } else {
      bOn = ((t % bc) < bp);
    }
  }
  const pBcn = bOn ? Math.round(Number(bBcn.value) * cap) : 0;

  paintSvgLed('hNavL', 'bNavL_dot', 'txtNavL', 'L NAV', pNavL, '#ff3b30');
  paintSvgLed('hNavR', 'bNavR_dot', 'txtNavR', 'R NAV', pNavR, '#30d158');
  paintSvgLed('hStrL', 'bStrL_dot', 'txtStrL', 'L STR', pStrL, '#ffffff');
  paintSvgLed('hStrR', 'bStrR_dot', 'txtStrR', 'R STR', pStrR, '#ffffff');
  paintSvgLed('hBcn',  'bBcn_dot',  'txtBcn',  'BCN',   pBcn,  '#ff3b30');
  requestAnimationFrame(renderLoop);
}

function matchAircraftFromConfig(){
  // Prefer the current library id when several entries share the same timing.
  if (activeAircraft && AIRCRAFT[activeAircraft]) {
    const p = AIRCRAFT[activeAircraft];
    if (st.sync===p.sync && st.alt===p.alt && Number(sCnt.value)===p.cnt
        && Number(sCyc.value)===p.sc && Number(sPls.value)===p.sp
        && Number(bCyc.value)===p.bc && Number(bPls.value)===p.bp) {
      return;
    }
  }
  for (const [name, p] of Object.entries(AIRCRAFT)) {
    if (st.sync===p.sync && st.alt===p.alt && Number(sCnt.value)===p.cnt
        && Number(sCyc.value)===p.sc && Number(sPls.value)===p.sp
        && Number(bCyc.value)===p.bc && Number(bPls.value)===p.bp) {
      activeAircraft = name;
      return;
    }
  }
  activeAircraft = '';
}

function setLinkOnline(on){
  const el = document.getElementById('linkBadge');
  if (!el) return;
  el.textContent = on ? 'Online' : 'Offline';
  el.className = 'link-badge ' + (on ? 'online' : 'offline');
}

(()=>{
  const tSend = performance.now();
  fetch('/config', { cache: 'no-store' }).then(r=>r.json().then(c=>({c, tRecv: performance.now()}))).then(({c, tRecv})=>{
  setLinkOnline(true);
  applyEspClock(c.now, tSend, tRecv);
  st.man = c.man; st.nav = c.nav; st.beacon = c.bcn; st.strobe = c.str;
  st.sync = c.sync; st.alt = c.alt; st.mtim = c.mtim;
  sCnt.value = c.cnt; sCyc.value = c.sc; sPls.value = c.sp;
  bCyc.value = c.bc2; bPls.value = c.bp;
  bNavL.value = c.nl; bNavR.value = c.nr;
  bStrL.value = c.sl; bStrR.value = c.sr;
  bBcn.value = c.bc; bCap.value = c.cap;
  const fv = document.getElementById('fwVer');
  if (fv && c.fw) fv.textContent = c.fw;
  if (typeof c.lag === 'number') previewLagMs = Math.max(0, Math.min(1000, c.lag|0));
  if (c.acft) activeAircraft = c.acft;
  else matchAircraftFromConfig();
  window.__ghLocal = c.ghlocal ? 1 : 0;
  window.__ghAutoUpdate = c.ghupd ? 1 : 0;
  const fwMsg = document.getElementById('fwUpdMsg');
  const fwChk = document.getElementById('btnFwCheck');
  if (fwMsg && c.ghlocal) {
    fwMsg.textContent = 'Local only';
    fwMsg.style.color = 'var(--muted)';
  }
  if (fwChk && c.ghlocal) fwChk.title = 'Online checks disabled - turn Local only off in Settings';
  fillAircraftSelect();
  upd(false);
}).catch(()=>{ setLinkOnline(false); fillAircraftSelect(); upd(false); });
})();

(function(){
  const btn = document.getElementById('btnFwCheck');
  const btnApply = document.getElementById('btnFwApply');
  const msg = document.getElementById('fwUpdMsg');
  const panel = document.getElementById('fwUpdPanel');
  const title = document.getElementById('fwUpdTitle');
  const notes = document.getElementById('fwNotes');
  const barWrap = document.getElementById('fwBarWrap');
  const bar = document.getElementById('fwBar');
  const progRow = document.getElementById('fwProgRow');
  const progText = document.getElementById('fwProgText');
  if (!btn || !msg) return;
  let pollTimer = null;

  function friendlyNotes(raw, version){
    const lines = (raw || '').replace(/\\n/g, '\n').split('\n').map(l=>l.trim()).filter(l=>{
      if (!l) return false;
      if (/^#+\s*/.test(l) && /what'?s new/i.test(l)) return false;
      if (/automatic ota build/i.test(l)) return false;
      if (/commit\s*`?[0-9a-f]{7,}/i.test(l)) return false;
      if (/[0-9a-f]{40}/i.test(l)) return false;
      if (/AircraftLights\.ino\.bin/i.test(l)) return false;
      if (/\/releases\/latest/i.test(l)) return false;
      if (/ESP32 boards with GitHub/i.test(l)) return false;
      if (/Baseline USB builds/i.test(l)) return false;
      if (/Install from the device/i.test(l)) return false;
      if (/Install from the dashboard/i.test(l)) return false;
      if (/OTA package/i.test(l)) return false;
      return true;
    }).map(l=>l.replace(/^[-*•]\s+/, '• '));
    if (!lines.length) {
      return 'Version ' + (version || 'new') + ' is ready to install.\nBug fixes and improvements.';
    }
    return lines.join('\n');
  }

  function showNotes(text, version){
    const body = document.getElementById('fwNotesBody');
    const t = friendlyNotes(text, version);
    notes.style.display = 'block';
    if (body) body.textContent = t; else notes.textContent = t;
  }

  function paintUpdate(d){
    if (d.fw) document.getElementById('fwVer').textContent = d.fw;
    window.__ghLocal = d.local ? 1 : 0;
    window.__ghAutoUpdate = d.autoupdate ? 1 : 0;
    msg.textContent = d.busy ? '' : (d.newer ? '' : (d.msg || ''));
    msg.style.color = (d.msg||'').indexOf('Up to date')>=0 ? 'var(--green)' : ((d.msg||'').toLowerCase().indexOf('fail')>=0 ? 'var(--red)' : 'var(--muted)');
    if (d.busy || d.newer) {
      panel.classList.add('show');
      title.textContent = d.busy
        ? ('Updating to version ' + (d.remote || '…'))
        : (d.autoupdate ? ('Auto-installing ' + (d.remote || '…')) : ('Update to version ' + (d.remote || '…')));
      showNotes(d.notes, d.remote);
      // Hide manual Install while busy or while Auto-update owns the install
      btnApply.style.display = (d.busy || d.autoupdate) ? 'none' : 'block';
      btnApply.textContent = 'Install ' + (d.remote || '');
    } else {
      panel.classList.remove('show');
    }
    if (d.busy) {
      barWrap.style.display = 'block';
      progRow.style.display = 'block';
      const pct = (d.pct >= 0) ? d.pct : 0;
      bar.style.width = Math.max(0, Math.min(100, pct)) + '%';
      const phase = d.phase || 'Updating';
      let line = phase + ' - ' + pct + '%';
      if (d.bps > 0 && /download/i.test(phase)) {
        const bps = Number(d.bps);
        const spd = bps >= 1048576 ? (bps/1048576).toFixed(1) + ' MB/s'
                  : bps >= 1024 ? Math.round(bps/1024) + ' KB/s'
                  : bps + ' B/s';
        line += ' · ' + spd;
      }
      progText.textContent = line;
      if (!pollTimer) startPoll();
    } else if (!d.busy) {
      barWrap.style.display = 'none';
      progRow.style.display = 'none';
    }
  }

  function stopPoll(){ if (pollTimer) { clearInterval(pollTimer); pollTimer = null; } }

  function startPoll(){
    stopPoll();
    pollTimer = setInterval(()=>{
      fetch('/ghota/progress', {cache:'no-store'}).then(r=>r.json()).then(d=>{
        paintUpdate(d);
        if (!d.busy) {
          stopPoll();
          btn.disabled = false;
          if ((d.msg||'').indexOf('rebooting')>=0 || (d.phase||'') === 'Updating system') {
            progText.textContent = 'Rebooting into new firmware…';
            setTimeout(()=>location.reload(), 6000);
          }
        }
      }).catch(()=>{});
    }, 400);
  }

  btn.onclick = ()=>{
    if (window.__ghLocal) {
      msg.textContent = 'Local only - enable online updates in Settings';
      msg.style.color = 'var(--muted)';
      return;
    }
    btn.disabled = true;
    const willApply = !!window.__ghAutoUpdate;
    msg.textContent = willApply ? 'Checking / auto-installing…' : 'Checking…';
    fetch('/ghota/check?apply=' + (willApply ? 1 : 0), {cache:'no-store'}).then(r=>r.json()).then(d=>{
      window.__ghLocal = d.local ? 1 : 0;
      window.__ghAutoUpdate = d.autoupdate ? 1 : 0;
      paintUpdate(d);
      if (d.local) {
        msg.textContent = 'Local only - enable online updates in Settings';
        msg.style.color = 'var(--muted)';
      }
      if (d.busy) startPoll();
    }).catch(()=>{
      msg.textContent = 'Check failed';
      msg.style.color = 'var(--red)';
    }).finally(()=>{ btn.disabled = false; });
  };

  // Catch auto-install started from Settings / boot timer
  setInterval(()=>{
    if (pollTimer || window.__ghLocal) return;
    fetch('/ghota/status', {cache:'no-store'}).then(r=>r.json()).then(d=>{
      if (d.busy || (d.autoupdate && d.newer)) paintUpdate(d);
      if (d.busy) startPoll();
    }).catch(()=>{});
  }, 2500);

  if (btnApply) btnApply.onclick = ()=>{
    if (window.__ghLocal) {
      msg.textContent = 'Local only - enable online updates in Settings';
      msg.style.color = 'var(--muted)';
      return;
    }
    btn.disabled = true;
    btnApply.disabled = true;
    barWrap.style.display = 'block';
    progRow.style.display = 'block';
    bar.style.width = '0%';
    progText.textContent = 'Starting - 0%';
    fetch('/ghota/check?apply=1', {cache:'no-store'}).then(r=>r.json()).then(d=>{
      paintUpdate(d);
      if (d.busy) startPoll();
      else {
        btn.disabled = false;
        btnApply.disabled = false;
      }
    }).catch(()=>{
      progText.textContent = 'Update request failed';
      btn.disabled = false;
      btnApply.disabled = false;
    });
  };
})();

setInterval(()=>{
  const tSend = performance.now();
  fetch('/state', { cache: 'no-store' }).then(r=>{
    if (!r.ok) throw 0;
    return r.json().then(d=>({d, tRecv: performance.now()}));
  }).then(({d, tRecv})=>{
    setLinkOnline(true);
    applyEspClock(d.now, tSend, tRecv);
    if (!st.man && !syncInFlight && !syncTimer) {
      st.nav = d.nav; st.beacon = d.bcn; st.strobe = d.str;
      if (typeof d.man === 'number') st.man = d.man;
      if (typeof d.sync === 'number') st.sync = d.sync;
      if (typeof d.alt === 'number') st.alt = d.alt;
      if (typeof d.mtim === 'number') st.mtim = d.mtim;
      if (typeof d.cnt === 'number') sCnt.value = d.cnt;
      if (typeof d.sc === 'number') sCyc.value = d.sc;
      if (typeof d.sp === 'number') sPls.value = d.sp;
      if (typeof d.bc2 === 'number') bCyc.value = d.bc2;
      if (typeof d.bp === 'number') bPls.value = d.bp;
      if (d.acft) activeAircraft = d.acft;
      else matchAircraftFromConfig();
      applyUiLabels();
    } else if (typeof d.man === 'number' && d.man !== st.man) {
      st.man = d.man;
      applyUiLabels();
    }
  }).catch(()=>setLinkOnline(false));
}, 180);

requestAnimationFrame(renderLoop);
</script>
</body>
</html>
)rawliteral";

const char UPDATE_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, viewport-fit=cover">
<title>AircraftLights Settings</title>
<style>
  :root { --bg:#0d1117; --card:#161b22; --border:#30363d; --text:#e6edf3; --muted:#8b949e; --accent:#2f81f7; --green:#30d158; --red:#f85149; }
  * { box-sizing:border-box; font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif; scrollbar-width:thin; scrollbar-color:#484f58 #0d1117; }
  *::-webkit-scrollbar { width:8px; height:8px; }
  *::-webkit-scrollbar-track { background:#0d1117; border-radius:8px; }
  *::-webkit-scrollbar-thumb { background:#484f58; border-radius:8px; border:2px solid #0d1117; }
  *::-webkit-scrollbar-thumb:hover { background:#6e7681; }
  *::-webkit-scrollbar-button { display:none !important; width:0 !important; height:0 !important; }
  *::-webkit-scrollbar-corner { background:transparent; }
  body { margin:0; min-height:100vh; background:var(--bg); color:var(--text); display:flex; align-items:flex-start; justify-content:center; padding:20px 16px calc(24px + env(safe-area-inset-bottom, 0px)); }
  .wrap { width:100%; max-width:480px; display:flex; flex-direction:column; gap:12px; }
  .card { background:var(--card); border:1px solid var(--border); border-radius:12px; padding:22px 24px; }
  h1 { font-size:1.15rem; margin:0 0 6px; }
  h2 { font-size:0.78rem; margin:0 0 10px; color:#c9d1d9; letter-spacing:0.04em; text-transform:uppercase; }
  .sub { font-size:0.78rem; color:var(--muted); margin:0 0 14px; line-height:1.45; }
  .sub a { color:#58a6ff; text-decoration:none; }
  .meta { font-size:0.8rem; color:var(--muted); margin-bottom:12px; line-height:1.5; }
  .meta strong { color:var(--text); font-weight:600; }
  .row { display:flex; gap:8px; margin-bottom:10px; }
  label.file { display:block; border:1px dashed var(--border); border-radius:8px; padding:18px 14px; text-align:center; color:var(--muted); font-size:0.85rem; cursor:pointer; margin-bottom:14px; transition:0.15s; }
  label.file:hover { border-color:#58a6ff; color:#c9d1d9; }
  input[type=file] { display:none; }
  #fileName { display:block; margin-top:8px; color:var(--text); font-size:0.8rem; word-break:break-all; }
  .bar { height:10px; background:#21262d; border:1px solid var(--border); border-radius:6px; overflow:hidden; margin-bottom:10px; }
  .fill { height:100%; width:0%; background:var(--accent); transition:width 0.15s ease; }
  #status, #ghMsg { font-size:0.8rem; color:var(--muted); min-height:1.2em; margin-bottom:12px; }
  #status.ok, #ghMsg.ok { color:var(--green); }
  #status.err, #ghMsg.err { color:var(--red); }
  button, .btn { flex:1; background:var(--accent); color:#fff; border:1px solid var(--accent); padding:10px 12px; border-radius:8px; cursor:pointer; font-weight:600; font-size:0.84rem; display:inline-flex; align-items:center; justify-content:center; gap:8px; }
  button.secondary, .btn.secondary { background:#21262d; border-color:var(--border); color:var(--text); }
  button:disabled { opacity:0.45; cursor:not-allowed; }
  .spin { width:14px; height:14px; border:2px solid rgba(139,148,158,0.35); border-top-color:var(--accent); border-radius:50%; animation:spin .7s linear infinite; flex-shrink:0; }
  @keyframes spin { to { transform:rotate(360deg); } }
  .toggle { display:flex; align-items:center; justify-content:space-between; gap:10px; margin-bottom:12px; font-size:0.82rem; }
  .hint { font-size:0.72rem; color:var(--muted); margin-top:12px; line-height:1.4; }
  #ghNotes { display:none; margin:0 0 12px; padding:12px 14px; background:linear-gradient(180deg,#121821 0%,#0d1117 100%); border:1px solid var(--border); border-radius:8px; }
  #ghNotes .fw-notes-label { font-size:0.65rem; letter-spacing:0.06em; text-transform:uppercase; color:#58a6ff; margin-bottom:6px; font-weight:600; }
  #ghNotes .fw-notes-body { color:#c9d1d9; font-size:0.78rem; white-space:pre-wrap; line-height:1.45; max-height:120px; overflow:auto; overflow-x:hidden; }
  #ghProgWrap { display:none; margin-bottom:12px; }
  #ghProgLabel { font-size:0.78rem; color:var(--muted); margin-bottom:6px; display:flex; align-items:center; gap:8px; }
  .field { margin-bottom:10px; }
  .field label { display:block; font-size:0.75rem; color:var(--muted); margin-bottom:4px; }
  .field input { width:100%; background:#0d1117; border:1px solid var(--border); border-radius:7px; color:var(--text); padding:8px 10px; font-size:0.85rem; }
  #wifiMsg { font-size:0.8rem; color:var(--muted); min-height:1.2em; margin:8px 0 10px; }
  #wifiMsg.ok { color:var(--green); }
  #wifiMsg.err { color:var(--red); }
  #lagSlider { width:100%; accent-color:var(--accent); }
  @media (max-width: 480px) {
    body { padding:12px 10px calc(20px + env(safe-area-inset-bottom, 0px)); }
    .card { padding:16px; }
    .toggle { flex-direction:column; align-items:stretch; gap:8px; }
    .toggle button { width:100%; min-height:44px; }
    .row { flex-direction:column; }
    button, .btn { min-height:44px; }
    #lagSlider { height:28px; }
  }
</style>
</head>
<body>
  <div class="wrap">
    <div class="card">
      <h1>Settings</h1>
      <p class="sub"><a href="/">← Back to dashboard</a> · Wi‑Fi, firmware updates &amp; OTA</p>
      <h2>Wi‑Fi (stored in device NVS)</h2>
      <p class="sub" style="margin-bottom:10px;">Router credentials live only in NVS on this board - OTA never overwrites them. Change network here, or forget to re-run the setup portal.</p>
      <div class="meta" id="wifiLinkMeta">
        Connected to: <strong id="wifiConnSsid">…</strong><br>
        Board IP: <strong id="wifiConnIp">…</strong>
      </div>
      <div class="field"><label for="wifiSsid">SSID</label><input id="wifiSsid" type="text" maxlength="32" autocomplete="off"></div>
      <div class="field"><label for="wifiPass">Password (leave blank to keep current)</label><input id="wifiPass" type="password" maxlength="64" autocomplete="new-password" placeholder="••••••••"></div>
      <div id="wifiMsg"></div>
      <div class="row">
        <button type="button" id="btnWifiForget" class="secondary">Forget &amp; Setup Portal</button>
        <button type="button" id="btnWifi">Save &amp; Reboot</button>
      </div>
      <p class="hint">Setup hotspot: <code>AircraftLights-Setup</code> (open) → <code>http://4.3.2.1/</code> · Or hold <strong>BOOT</strong> 2s at reset.</p>
    </div>
    <div class="card">
      <h2>Live preview delay</h2>
      <p class="sub" style="margin-bottom:10px;">Compensates for physical LED lag so the dashboard plane matches the hardware. Higher = preview waits longer.</p>
      <div class="field">
        <label for="lagSlider">Delay <strong id="lagVal">0</strong> ms</label>
        <input id="lagSlider" type="range" min="0" max="1000" step="10" value="0">
      </div>
      <div class="row">
        <button type="button" id="btnLagReset" class="secondary">Reset 0 ms</button>
      </div>
      <p class="hint">Saved to flash with your other lighting prefs. Range 0-1000 ms. Default is 0 (no delay).</p>
    </div>
    <div class="card">
      <h2>Firmware updates</h2>
      <div class="meta">
        Running: <strong id="fwLocal">…</strong><br>
        Latest release: <strong id="fwRemote">…</strong><br>
        Repo: <strong id="fwRepo">…</strong>
      </div>
      <div class="toggle">
        <span><strong>Local only</strong> - never contact GitHub (air-gapped)</span>
        <button type="button" id="btnLocal" class="secondary" style="flex:0 0 auto;padding:6px 10px;font-size:0.75rem;">…</button>
      </div>
      <div class="toggle">
        <span>Auto-check every 6 hours</span>
        <button type="button" id="btnAutoCheck" class="secondary" style="flex:0 0 auto;padding:6px 10px;font-size:0.75rem;">…</button>
      </div>
      <div class="toggle">
        <span>Auto-install when a newer release is found (shows progress; no manual Install click)</span>
        <button type="button" id="btnAutoUpdate" class="secondary" style="flex:0 0 auto;padding:6px 10px;font-size:0.75rem;">…</button>
      </div>
      <div id="ghMsg">Loading…</div>
      <div id="ghNotes"><div class="fw-notes-label">What&apos;s new</div><div class="fw-notes-body" id="ghNotesBody"></div></div>
      <div id="ghProgWrap">
        <div id="ghProgLabel"><span class="spin" id="ghProgSpin"></span><span id="ghProgText">Preparing…</span></div>
        <div class="bar"><div class="fill" id="ghFill"></div></div>
      </div>
      <div class="row">
        <button type="button" id="btnCheck" class="secondary"><span id="chkSpin" class="spin" style="display:none;width:12px;height:12px;border-width:2px;"></span><span id="chkLbl">Check for updates</span></button>
        <button type="button" id="btnApply">Update to latest</button>
      </div>
      <p class="hint">Default is <strong>Local only</strong> - no outbound update traffic. Turn Local only off to allow GitHub checks. Manual .bin upload below always works offline.</p>
    </div>
    <div class="card">
      <h2>Manual .bin upload</h2>
      <p class="sub">From Arduino IDE: <em>Sketch → Export Compiled Binary</em>.</p>
      <form id="frm" method="POST" action="/update" enctype="multipart/form-data">
        <label class="file" for="fw">Choose firmware .bin<span id="fileName">No file selected</span></label>
        <input id="fw" type="file" name="firmware" accept=".bin,application/octet-stream" required>
        <div class="bar"><div class="fill" id="fill"></div></div>
        <div id="status">Ready</div>
        <button id="btn" type="submit" disabled>Upload &amp; Flash</button>
      </form>
      <p class="hint">Use partition scheme <strong>8M with SPIFFS (3MB APP / 1.5MB SPIFFS)</strong>. Keep power &amp; Wi‑Fi on during flash.</p>
    </div>
  </div>
<script>
const fw = document.getElementById('fw');
const btn = document.getElementById('btn');
const fill = document.getElementById('fill');
const statusEl = document.getElementById('status');
const fileName = document.getElementById('fileName');
const ghMsg = document.getElementById('ghMsg');
const btnLocal = document.getElementById('btnLocal');
const btnAutoCheck = document.getElementById('btnAutoCheck');
const btnAutoUpdate = document.getElementById('btnAutoUpdate');
const btnCheck = document.getElementById('btnCheck');
const btnApply = document.getElementById('btnApply');
const chkSpin = document.getElementById('chkSpin');
const chkLbl = document.getElementById('chkLbl');
const ghNotes = document.getElementById('ghNotes');
const ghProgWrap = document.getElementById('ghProgWrap');
const ghProgText = document.getElementById('ghProgText');
const ghFill = document.getElementById('ghFill');
let localOn = 1;
let autoCheckOn = 0;
let autoUpdateOn = 0;
let pollTimer = null;

function paintPrefBtn(el, on, onLabel, offLabel){
  el.textContent = on ? onLabel : offLabel;
  el.className = on ? '' : 'secondary';
}

function setGhPrefs(patch){
  const q = [];
  if (patch.local !== undefined) q.push('local=' + (patch.local ? 1 : 0));
  if (patch.check !== undefined) q.push('check=' + (patch.check ? 1 : 0));
  if (patch.update !== undefined) q.push('update=' + (patch.update ? 1 : 0));
  return fetch('/ghota/prefs?' + q.join('&'), {cache:'no-store'}).then(r=>r.json()).then(paintGh);
}

function friendlyNotes(raw, version){
  const lines = (raw || '').replace(/\\n/g, '\n').split('\n').map(l=>l.trim()).filter(l=>{
    if (!l) return false;
    if (/^#+\s*/.test(l) && /what'?s new/i.test(l)) return false;
    if (/automatic ota build/i.test(l)) return false;
    if (/commit\s*`?[0-9a-f]{7,}/i.test(l)) return false;
    if (/[0-9a-f]{40}/i.test(l)) return false;
    if (/AircraftLights\.ino\.bin/i.test(l)) return false;
    if (/\/releases\/latest/i.test(l)) return false;
    if (/ESP32 boards with GitHub/i.test(l)) return false;
    if (/Baseline USB builds/i.test(l)) return false;
    if (/Install from the device/i.test(l)) return false;
    if (/Install from the dashboard/i.test(l)) return false;
    if (/OTA package/i.test(l)) return false;
    return true;
  }).map(l=>l.replace(/^[-*•]\s+/, '• '));
  if (!lines.length) {
    return 'Version ' + (version || 'new') + ' is ready to install.\nBug fixes and improvements.';
  }
  return lines.join('\n');
}

function showNotes(text, version){
  const body = document.getElementById('ghNotesBody');
  const t = friendlyNotes(text, version);
  ghNotes.style.display = 'block';
  if (body) body.textContent = t; else ghNotes.textContent = t;
}

function paintGh(d){
  document.getElementById('fwLocal').textContent = d.fw || '-';
  document.getElementById('fwRemote').textContent = d.local ? '-' : (d.remote || '-');
  document.getElementById('fwRepo').textContent = d.ok ? (d.owner + '/' + d.repo) : 'Set GH_OWNER in sketch';
  localOn = d.local ? 1 : 0;
  autoCheckOn = d.autocheck ? 1 : 0;
  autoUpdateOn = d.autoupdate ? 1 : 0;
  paintPrefBtn(btnLocal, localOn, 'Local only: ON', 'Local only: OFF');
  paintPrefBtn(btnAutoCheck, autoCheckOn, 'Auto-check: ON', 'Auto-check: OFF');
  paintPrefBtn(btnAutoUpdate, autoUpdateOn, 'Auto-update: ON', 'Auto-update: OFF');
  btnAutoCheck.disabled = !!localOn || !!d.busy;
  btnAutoUpdate.disabled = !!localOn || !autoCheckOn || !!d.busy;
  const localMsg = !!(d.msg||'').match(/local only/i);
  const fail = !localMsg && (!d.ok || (d.msg||'').toLowerCase().indexOf('fail')>=0 || (d.msg||'').indexOf('Set GH_')>=0);
  ghMsg.className = localMsg ? '' : (fail ? 'err' : ((d.msg||'').indexOf('Up to date')>=0 || (d.msg||'').indexOf('Update to version')>=0 || (d.msg||'').indexOf('Auto-install')>=0 || d.busy ? 'ok' : ''));
  ghMsg.textContent = d.busy ? ('Updating to version ' + (d.remote||'') + '…') : (d.msg || '');
  if (!d.local && (d.newer || d.busy)) showNotes(d.notes, d.remote); else { ghNotes.style.display = 'none'; }
  if (d.busy) {
    ghProgWrap.style.display = 'block';
    const pct = (d.pct >= 0) ? d.pct : 0;
    ghFill.style.width = Math.max(0, Math.min(100, pct)) + '%';
    const phase = d.phase || 'Updating';
    let line = phase + ' - ' + pct + '%';
    if (d.bps > 0 && /download/i.test(phase)) {
      const bps = Number(d.bps);
      const spd = bps >= 1048576 ? (bps/1048576).toFixed(1) + ' MB/s'
                : bps >= 1024 ? Math.round(bps/1024) + ' KB/s'
                : bps + ' B/s';
      line += ' · ' + spd;
    }
    ghProgText.textContent = line;
    if (!pollTimer) startPoll();
  } else if (!d.busy) {
    ghProgWrap.style.display = 'none';
  }
  btnCheck.disabled = !!d.local || !d.ok || !!d.busy;
  // Manual Update stays gray while busy, or while Auto-update will install for you
  const autoPending = !!autoUpdateOn && !!d.newer && !d.busy;
  btnApply.disabled = !!d.local || !d.ok || !!d.busy || !d.newer || !!autoUpdateOn;
  if (d.busy) btnApply.textContent = 'Installing…';
  else if (autoPending) btnApply.textContent = 'Auto-installing ' + (d.remote || '') + '…';
  else btnApply.textContent = d.newer ? ('Update to version ' + d.remote) : 'Update to latest';
}

function setChecking(on){
  btnCheck.disabled = on;
  if (!on && btnApply) { /* paintGh sets apply */ }
  if (on) btnApply.disabled = true;
  if (chkSpin) chkSpin.style.display = on ? 'inline-block' : 'none';
  if (chkLbl) chkLbl.textContent = on ? 'Checking…' : 'Check for updates';
}

function stopPoll(){ if (pollTimer) { clearInterval(pollTimer); pollTimer = null; } }

function startPoll(){
  stopPoll();
  pollTimer = setInterval(()=>{
    fetch('/ghota/progress', {cache:'no-store'}).then(r=>r.json()).then(d=>{
      paintGh(d);
      if (!d.busy) {
        stopPoll();
        setChecking(false);
        if ((d.msg||'').indexOf('rebooting')>=0) {
          ghMsg.className = 'ok';
          ghMsg.textContent = 'Rebooting into new firmware…';
          setTimeout(()=>location.href='/', 6000);
        }
      }
    }).catch(()=>{});
  }, 400);
}

function refreshGh(){
  return fetch('/ghota/status', {cache:'no-store'}).then(r=>r.json()).then(d=>{
    paintGh(d);
    if (d.busy) startPoll();
  }).catch(()=>{
    ghMsg.className='err'; ghMsg.textContent='Could not load GitHub OTA status';
  });
}

// Catch background auto-installs started by the board (boot / 6h timer)
setInterval(()=>{
  if (pollTimer || localOn) return;
  fetch('/ghota/status', {cache:'no-store'}).then(r=>r.json()).then(d=>{
    if (d.busy || d.autoupdate || d.autocheck) paintGh(d);
    if (d.busy) startPoll();
  }).catch(()=>{});
}, 2500);

btnLocal.onclick = ()=>{
  // Turning Local only ON forces auto options off on the device
  setGhPrefs({ local: localOn ? 0 : 1 }).catch(()=>{
    ghMsg.className='err'; ghMsg.textContent='Could not save update prefs';
  });
};
btnAutoCheck.onclick = ()=>{
  if (localOn) return;
  setGhPrefs({ check: autoCheckOn ? 0 : 1 }).catch(()=>{
    ghMsg.className='err'; ghMsg.textContent='Could not save update prefs';
  });
};
btnAutoUpdate.onclick = ()=>{
  if (localOn || !autoCheckOn) return;
  const turningOn = !autoUpdateOn;
  if (turningOn) {
    ghMsg.className=''; ghMsg.textContent='Auto-update ON - checking and installing if newer…';
    ghProgWrap.style.display = 'block';
    ghFill.style.width = '0%';
    ghProgText.textContent = 'Starting - 0%';
  }
  setGhPrefs({ update: turningOn ? 1 : 0 }).then(d=>{
    if (d && d.busy) startPoll();
  }).catch(()=>{
    ghMsg.className='err'; ghMsg.textContent='Could not save update prefs';
  });
};
btnCheck.onclick = ()=>{
  if (localOn) {
    ghMsg.className=''; ghMsg.textContent='Local only - turn Local only OFF to check GitHub';
    return;
  }
  setChecking(true);
  const willApply = !!autoUpdateOn;
  ghMsg.className=''; ghMsg.textContent = willApply ? 'Checking and auto-installing if newer…' : 'Refreshing from GitHub…';
  if (willApply) {
    ghProgWrap.style.display = 'block';
    ghFill.style.width = '0%';
    ghProgText.textContent = 'Starting - 0%';
  }
  fetch('/ghota/check?apply=' + (willApply ? 1 : 0), {cache:'no-store'}).then(r=>r.json()).then(d=>{
    paintGh(d);
    if (d.busy) startPoll();
    else setChecking(false);
  }).catch(()=>{
    ghMsg.className='err'; ghMsg.textContent='Check failed';
    setChecking(false);
  });
};
btnApply.onclick = ()=>{
  if (localOn) {
    ghMsg.className=''; ghMsg.textContent='Local only - turn Local only OFF to install from GitHub';
    return;
  }
  setChecking(true);
  ghProgWrap.style.display = 'block';
  ghFill.style.width = '0%';
  ghProgText.textContent = 'Starting - 0%';
  ghMsg.className=''; ghMsg.textContent='Starting update… LEDs turn off during flash.';
  fetch('/ghota/check?apply=1', {cache:'no-store'}).then(r=>r.json()).then(d=>{
    paintGh(d);
    if (d.busy) startPoll();
    else setChecking(false);
  }).catch(()=>{
    ghMsg.className='ok';
    ghMsg.textContent='Device likely rebooting into new firmware…';
    setTimeout(()=>location.href='/', 8000);
  });
};

fw.addEventListener('change', ()=>{
  const f = fw.files[0];
  fileName.textContent = f ? f.name + ' (' + Math.round(f.size/1024) + ' KB)' : 'No file selected';
  btn.disabled = !f;
  statusEl.className = '';
  statusEl.textContent = f ? 'Ready to upload' : 'Ready';
  fill.style.width = '0%';
});

document.getElementById('frm').addEventListener('submit', (e)=>{
  e.preventDefault();
  const f = fw.files[0];
  if (!f) return;
  btn.disabled = true;
  fw.disabled = true;
  statusEl.className = '';
  statusEl.textContent = 'Uploading… LEDs will shut off.';
  const fd = new FormData();
  fd.append('firmware', f, f.name);
  const xhr = new XMLHttpRequest();
  xhr.open('POST', '/update');
  xhr.upload.onprogress = (ev)=>{
    if (!ev.lengthComputable) return;
    const pct = Math.round((ev.loaded / ev.total) * 100);
    fill.style.width = pct + '%';
    statusEl.textContent = 'Uploading… ' + pct + '%';
  };
  xhr.onload = ()=>{
    if (xhr.status === 200 && xhr.responseText.indexOf('OK') >= 0) {
      fill.style.width = '100%';
      statusEl.className = 'ok';
      statusEl.textContent = 'Update successful - rebooting…';
    } else {
      statusEl.className = 'err';
      statusEl.textContent = 'Update failed: ' + (xhr.responseText || ('HTTP ' + xhr.status));
      btn.disabled = false;
      fw.disabled = false;
    }
  };
  xhr.onerror = ()=>{
    statusEl.className = 'err';
    statusEl.textContent = 'Network error during upload.';
    btn.disabled = false;
    fw.disabled = false;
  };
  xhr.send(fd);
});

function loadWifi(){
  fetch('/wifi/status', {cache:'no-store'}).then(r=>r.json()).then(d=>{
    document.getElementById('wifiSsid').value = d.ssid || '';
    document.getElementById('wifiPass').value = '';
    const connSsid = document.getElementById('wifiConnSsid');
    const connIp = document.getElementById('wifiConnIp');
    if (d.connected && d.ip) {
      connSsid.textContent = d.ssid || 'Wi‑Fi';
      const href = 'http://' + d.ip + '/';
      connIp.innerHTML = '<a href="' + href + '" style="color:#58a6ff;text-decoration:none;font-weight:600;">' + d.ip + '</a>'
        + (typeof d.rssi === 'number' && d.rssi ? ' <span style="color:var(--muted);font-weight:400;">(' + d.rssi + ' dBm)</span>' : '');
      document.getElementById('wifiMsg').className = 'ok';
      document.getElementById('wifiMsg').textContent = 'Online on ' + (d.ssid || 'Wi‑Fi') + ' · use this IP from Ethernet PCs';
    } else if (d.setup) {
      connSsid.textContent = 'Setup hotspot';
      connIp.textContent = '4.3.2.1';
      document.getElementById('wifiMsg').className = '';
      document.getElementById('wifiMsg').textContent = d.nvs ? 'Saved in NVS, not joined yet' : 'Not configured';
    } else {
      connSsid.textContent = d.ssid || 'Not connected';
      connIp.textContent = '-';
      document.getElementById('wifiMsg').className = '';
      document.getElementById('wifiMsg').textContent = d.nvs ? 'Saved in NVS (survives OTA)' : 'Not configured';
    }
  }).catch(()=>{
    document.getElementById('wifiMsg').className = 'err';
    document.getElementById('wifiMsg').textContent = 'Could not load Wi‑Fi status';
  });
}
document.getElementById('btnWifi').onclick = ()=>{
  const ssid = document.getElementById('wifiSsid').value.trim();
  const pass = document.getElementById('wifiPass').value;
  const msg = document.getElementById('wifiMsg');
  if (!ssid) { msg.className='err'; msg.textContent='SSID required'; return; }
  msg.className=''; msg.textContent='Saving to NVS…';
  const body = 'ssid=' + encodeURIComponent(ssid) + '&pass=' + encodeURIComponent(pass);
  fetch('/wifi', { method:'POST', headers:{'Content-Type':'application/x-www-form-urlencoded'}, body, cache:'no-store' })
    .then(r=>r.json()).then(d=>{
      if (d.ok) {
        msg.className='ok';
        msg.textContent = 'Saved. Rebooting to join ' + (d.ssid||ssid) + '…';
        setTimeout(()=>location.href='/', 8000);
      } else {
        msg.className='err';
        msg.textContent = d.msg || 'Save failed';
      }
    }).catch(()=>{ msg.className='err'; msg.textContent='Network error while saving'; });
};
document.getElementById('btnWifiForget').onclick = ()=>{
  if (!confirm('Forget Wi‑Fi and reboot into setup portal?')) return;
  fetch('/wifi/forget', {method:'POST', cache:'no-store'}).then(()=>{
    document.getElementById('wifiMsg').className='ok';
    document.getElementById('wifiMsg').textContent='Cleared. Rebooting to setup hotspot…';
  }).catch(()=>{});
};

const lagSlider = document.getElementById('lagSlider');
const lagVal = document.getElementById('lagVal');
function paintLag(ms){
  const v = Math.max(0, Math.min(1000, ms|0));
  lagSlider.value = String(v);
  lagVal.textContent = String(v);
}
function saveLag(ms){
  paintLag(ms);
  fetch('/set?lag=' + encodeURIComponent(ms), {cache:'no-store'}).catch(()=>{});
}
lagSlider.addEventListener('input', ()=>{ lagVal.textContent = lagSlider.value; });
lagSlider.addEventListener('change', ()=>{ saveLag(parseInt(lagSlider.value, 10) || 0); });
document.getElementById('btnLagReset').onclick = ()=>{ saveLag(0); };

fetch('/config', {cache:'no-store'}).then(r=>r.json()).then(c=>{
  if (typeof c.lag === 'number') paintLag(c.lag);
}).catch(()=>{});

refreshGh();
loadWifi();
</script>
</body>
</html>
)rawliteral";

void handleRoot() {
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  if (setupMode) {
    server.send(200, "text/html", SETUP_HTML);
  } else {
    server.send(200, "text/html", INDEX_HTML);
  }
}

String portalHomeUrl() {
  return String("http://") + WiFi.softAPIP().toString() + "/";
}

void sendSetupPortalPage() {
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  server.sendHeader("Pragma", "no-cache");
  server.sendHeader("Expires", "-1");
  server.send(200, "text/html", SETUP_HTML);
}

// OS captive-portal probes (Windows “Sign in to network”, Android, iOS)
void handleCaptivePortal() {
  if (!setupMode) {
    server.send(404, "text/plain", "Not found");
    return;
  }

  String uri = server.uri();
  String host = server.hostHeader();
  uri.toLowerCase();
  host.toLowerCase();

  // Windows WPAD probing - 404 avoids request floods
  if (uri.indexOf("wpad") >= 0) {
    server.send(404, "text/plain", "Not found");
    return;
  }

  // Always prefer serving the setup page (200 HTML) so the captive browser shows our UI.
  // 302 to external hosts (msn / logout.net) fails when the PC still has Ethernet/other Wi‑Fi.
  // Windows NCSI / Android / Apple / MSN wispr / any other path → setup page.
  sendSetupPortalPage();
}

void handleWpad() {
  server.send(404, "text/plain", "Not found");
}

void handleUpdateGet() {
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  server.send(200, "text/html", UPDATE_HTML);
}

void handleUpdatePost() {
  server.sendHeader("Connection", "close");
  server.sendHeader("Cache-Control", "no-store");
  if (Update.hasError()) {
    server.send(500, "text/plain", "FAIL");
    otaBusy = false;
  } else {
    server.send(200, "text/plain", "OK");
    delay(500);
    ESP.restart();
  }
}

void handleUpdateUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    otaBusy = true;
    allLedsOff();
    Serial.printf("OTA Web: start %s\n", upload.filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (Update.end(true)) {
      Serial.printf("OTA Web: success %u bytes\n", upload.totalSize);
    } else {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    otaBusy = false;
    Serial.println("OTA Web: aborted");
  }
}

void handleWifiStatus() {
  prefs.begin("acft_lights", true);
  bool nvs = prefs.getBool("wifi_ok", false);
  prefs.end();
  bool connected = (!setupMode && WiFi.status() == WL_CONNECTED);
  String ip = connected ? WiFi.localIP().toString() : "";
  String s = "{";
  s += "\"ssid\":\"" + jsonEscape(String(wifiSsid)) + "\",";
  s += "\"ip\":\"" + jsonEscape(ip) + "\",";
  s += "\"connected\":" + String(connected ? 1 : 0) + ",";
  s += "\"rssi\":" + String(connected ? WiFi.RSSI() : 0) + ",";
  s += "\"nvs\":" + String(nvs ? 1 : 0) + ",";
  s += "\"setup\":" + String(setupMode ? 1 : 0);
  s += "}";
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", s);
}

void handleWifiScan() {
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Access-Control-Allow-Origin", "*");
  // Scanning needs STA radio; keep AP up via AP_STA
  if (WiFi.getMode() == WIFI_MODE_AP) {
    WiFi.mode(WIFI_AP_STA);
    delay(150);
  }
  int n = WiFi.scanNetworks(/*async=*/false, /*hidden=*/false);
  int idx[32];
  int count = constrain(n, 0, 32);
  for (int i = 0; i < count; i++) idx[i] = i;
  for (int i = 0; i < count; i++) {
    for (int j = i + 1; j < count; j++) {
      if (WiFi.RSSI(idx[j]) > WiFi.RSSI(idx[i])) {
        int t = idx[i]; idx[i] = idx[j]; idx[j] = t;
      }
    }
  }

  String s = "{\"networks\":[";
  bool first = true;
  for (int k = 0; k < count; k++) {
    int i = idx[k];
    String name = WiFi.SSID(i);
    if (name.length() == 0) continue;
    if (!first) s += ",";
    first = false;
    s += "{\"ssid\":\"" + jsonEscape(name) + "\",";
    s += "\"rssi\":" + String(WiFi.RSSI(i)) + ",";
    s += "\"secure\":" + String(WiFi.encryptionType(i) != WIFI_AUTH_OPEN ? 1 : 0) + "}";
  }
  s += "]}";
  WiFi.scanDelete();
  server.send(200, "application/json", s);
}

// Setup-portal connect: save NVS, join router while AP stays up, then schedule AP teardown
void handleWifiConnect() {
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Access-Control-Allow-Origin", "*");
  if (!server.hasArg("ssid")) {
    server.send(400, "application/json", "{\"ok\":0,\"msg\":\"ssid required\"}");
    return;
  }
  String ss = server.arg("ssid");
  ss.trim();
  if (ss.length() == 0 || ss.length() > 32) {
    server.send(200, "application/json", "{\"ok\":0,\"msg\":\"invalid ssid\"}");
    return;
  }
  String pw = server.hasArg("pass") ? server.arg("pass") : "";
  if (pw.length() > 64) {
    server.send(200, "application/json", "{\"ok\":0,\"msg\":\"password too long\"}");
    return;
  }
  ss.toCharArray(wifiSsid, sizeof(wifiSsid));
  pw.toCharArray(wifiPass, sizeof(wifiPass));
  saveWifiCreds();

  // Keep setup AP alive while joining the router
  WiFi.mode(WIFI_AP_STA);
  delay(100);
  WiFi.setSleep(false);
  WiFi.begin(wifiSsid, wifiPass);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - t0) < 25000) {
    delay(250);
    yield();
    server.handleClient();
  }

  if (WiFi.status() != WL_CONNECTED) {
    server.send(200, "application/json", "{\"ok\":0,\"msg\":\"Could not join that network - check password / signal\"}");
    return;
  }

  String ip = WiFi.localIP().toString();
  String s = "{";
  s += "\"ok\":1,";
  s += "\"ssid\":\"" + jsonEscape(String(wifiSsid)) + "\",";
  s += "\"ip\":\"" + ip + "\",";
  s += "\"mdns\":\"http://" + String(MDNS_HOST) + ".local/\"";
  s += "}";
  server.send(200, "application/json", s);
  portalTeardownAt = millis() + 3500;
  Serial.printf("Joined %s (%s) - portal teardown scheduled\n", wifiSsid, ip.c_str());
}

// Change Wi‑Fi while already online (from /update) → save + reboot
void handleWifiSave() {
  if (!server.hasArg("ssid")) {
    server.send(400, "application/json", "{\"ok\":0,\"msg\":\"ssid required\"}");
    return;
  }
  String ss = server.arg("ssid");
  ss.trim();
  if (ss.length() == 0 || ss.length() > 32) {
    server.send(400, "application/json", "{\"ok\":0,\"msg\":\"invalid ssid\"}");
    return;
  }
  String pw = server.hasArg("pass") ? server.arg("pass") : "";
  ss.toCharArray(wifiSsid, sizeof(wifiSsid));
  if (pw.length() > 0) {
    if (pw.length() > 64) {
      server.send(400, "application/json", "{\"ok\":0,\"msg\":\"password too long\"}");
      return;
    }
    pw.toCharArray(wifiPass, sizeof(wifiPass));
  }
  saveWifiCreds();

  String s = "{\"ok\":1,\"ssid\":\"" + jsonEscape(String(wifiSsid)) + "\"}";
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Connection", "close");
  server.send(200, "application/json", s);
  delay(400);
  ESP.restart();
}

void handleWifiForget() {
  clearWifiCreds();
  server.sendHeader("Connection", "close");
  server.send(200, "application/json", "{\"ok\":1}");
  delay(400);
  ESP.restart();
}

void startLanServices() {
  if (MDNS.begin(MDNS_HOST)) {
    Serial.printf("mDNS: http://%s.local/\n", MDNS_HOST);
  }
  ArduinoOTA.setHostname(MDNS_HOST);
  ArduinoOTA.onStart([]() {
    otaBusy = true;
    allLedsOff();
    Serial.println("ArduinoOTA: start - LEDs off");
  });
  ArduinoOTA.onEnd([]() {
    Serial.println("\nArduinoOTA: end");
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    if (total == 0) return;
    Serial.printf("ArduinoOTA: %u%%\r", (progress * 100) / total);
  });
  ArduinoOTA.onError([](ota_error_t error) {
    otaBusy = false;
    Serial.printf("ArduinoOTA error[%u]\n", error);
  });
  ArduinoOTA.begin();
  otaReady = true;
  Serial.println("ArduinoOTA: ready (Tools > Port > Network ports)");
}

void startSetupPortal() {
  setupMode = true;
  otaReady = false;
  portalTeardownAt = 0;

  Serial.println("Starting setup SoftAP…");

  // Safe bring-up order for ESP32-S3 (avoid disconnect/udp before WiFi driver exists)
  WiFi.persistent(false);
  WiFi.mode(WIFI_OFF);
  delay(200);
  WiFi.mode(WIFI_AP);
  delay(200);
  WiFi.setSleep(false);

  // 4.3.2.1 is a common SoftAP captive-portal IP (works better with OS sign-in sheets than 192.168.4.1)
  IPAddress portalIp(4, 3, 2, 1);
  IPAddress gateway(4, 3, 2, 1);
  IPAddress subnet(255, 255, 255, 0);
  WiFi.softAPConfig(portalIp, gateway, subnet);

  // Open AP (no password). Do not call disconnect(true) before this - it crashes on S3.
  bool ok = WiFi.softAP(SETUP_AP_SSID);
  delay(400);
  if (!ok) {
    Serial.println("softAP() returned false - retry once");
    delay(300);
    ok = WiFi.softAP(SETUP_AP_SSID);
    delay(400);
  }

  // DHCP option 114 → portal URL (Arduino-ESP32 3.3+ / IDF 5.4.2+). Prefer this over MSN/wispr.
#if defined(ESP_ARDUINO_VERSION) && (ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 3, 0))
  if (WiFi.AP.enableDhcpCaptivePortal()) {
    Serial.println("DHCP captive portal (opt 114) enabled");
  }
#endif

  dnsServer.stop();
  dnsServer.setTTL(0);
  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  // "*" → every hostname (including msn.com) resolves to SoftAP IP when SoftAP is the only path
  dnsServer.start(DNS_PORT, "*", portalIp);

  ledcWrite(PIN_BEACON, 40);

  Serial.println("========================================");
  Serial.printf("SETUP HOTSPOT: %s  (open / no password)\n", SETUP_AP_SSID);
  Serial.println("Windows should show:  Sign in to network");
  Serial.printf("Or open manually:     http://%s/\n", WiFi.softAPIP().toString().c_str());
  Serial.printf("softAP ok=%d  IP=%s\n", ok ? 1 : 0, WiFi.softAPIP().toString().c_str());
  Serial.println("If browser opens real MSN: disable Ethernet / other Wi-Fi first.");
  Serial.println("========================================");
}

void teardownSetupPortal() {
  if (!setupMode && portalTeardownAt == 0) return;
  portalTeardownAt = 0;
  dnsServer.stop();
  WiFi.softAPdisconnect(true);
  delay(100);
  WiFi.mode(WIFI_STA);
  setupMode = false;
  Serial.println("Setup hotspot closed");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("STA IP: http://%s/\n", WiFi.localIP().toString().c_str());
    startLanServices();
  }
}

void handleGhStatus() {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", ghStatusJson());
}

void handleGhPrefs() {
  bool touched = false;
  bool enableAutoUpdate = false;
  if (server.hasArg("local")) {
    cfgGhLocal = server.arg("local").toInt() ? 1 : 0;
    touched = true;
  }
  if (server.hasArg("check")) {
    cfgGhAutoCheck = server.arg("check").toInt() ? 1 : 0;
    touched = true;
  }
  if (server.hasArg("update")) {
    cfgGhAutoUpdate = server.arg("update").toInt() ? 1 : 0;
    touched = true;
    if (cfgGhAutoUpdate) enableAutoUpdate = true;
  }
  if (touched) {
    if (cfgGhLocal) {
      cfgGhAutoCheck = 0;
      cfgGhAutoUpdate = 0;
      ghRemoteVersion = "";
      ghReleaseNotes = "";
      ghPendingBinUrl = "";
      ghLastMsg = "Local only - online updates disabled";
      ghFirstCheckDone = false;
      enableAutoUpdate = false;
    } else {
      if (!cfgGhAutoCheck) {
        cfgGhAutoUpdate = 0;
        enableAutoUpdate = false;
      }
      if (ghLastMsg.indexOf("Local only") >= 0) ghLastMsg = "Not checked yet";
    }
    flashDirty = true;
    lastChangeMs = millis();
  }

  // Turning Auto-update ON: check now and install immediately if newer
  if (enableAutoUpdate && !cfgGhLocal && !otaTaskActive
      && githubConfigured() && WiFi.status() == WL_CONNECTED) {
    lastGhCheckMs = millis();
    ghFirstCheckDone = true;
    checkGithubOta(true);
  }

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", ghStatusJson());
}

void handleGhCheck() {
  if (cfgGhLocal) {
    ghLastMsg = "Local only - online updates disabled";
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", ghStatusJson());
    return;
  }
  // Auto-update forces install on any check (manual or scheduled)
  bool apply = (server.hasArg("apply") && server.arg("apply").toInt() != 0) || (cfgGhAutoUpdate != 0);
  lastGhCheckMs = millis();
  ghFirstCheckDone = true;
  if (otaTaskActive) {
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", ghStatusJson());
    return;
  }
  checkGithubOta(apply);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", ghStatusJson());
}

void handleGhProgress() {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", ghStatusJson());
}

void handleConfig() {
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", configJson());
}

void handleState() {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", stateJson());
}

bool applyAircraftPreset(const char* name);

void handleSet() {
  if (server.hasArg("man"))  cfgMan  = server.arg("man").toInt() ? 1 : 0;
  if (server.hasArg("nav"))  cfgNav  = server.arg("nav").toInt() ? 1 : 0;
  if (server.hasArg("bcn"))  cfgBcn  = server.arg("bcn").toInt() ? 1 : 0;
  if (server.hasArg("str"))  cfgStr  = server.arg("str").toInt() ? 1 : 0;
  if (server.hasArg("sync")) cfgSync = server.arg("sync").toInt() ? 1 : 0;
  if (server.hasArg("alt"))  cfgAlt  = server.arg("alt").toInt() ? 1 : 0;
  if (server.hasArg("mtim")) cfgMtim = server.arg("mtim").toInt() ? 1 : 0;

  if (server.hasArg("cnt"))  cfgCnt  = constrain(server.arg("cnt").toInt(), 1, 10);
  if (server.hasArg("sc"))   cfgSc   = constrain(server.arg("sc").toInt(), 600, 2500);
  if (server.hasArg("sp"))   cfgSp   = constrain(server.arg("sp").toInt(), 15, 150);
  if (server.hasArg("bc2"))  cfgBc2  = constrain(server.arg("bc2").toInt(), 500, 2200);
  if (server.hasArg("bp"))   cfgBp   = constrain(server.arg("bp").toInt(), 30, 200);

  if (server.hasArg("nl"))   cfgNl   = constrain(server.arg("nl").toInt(), 0, 100);
  if (server.hasArg("nr"))   cfgNr   = constrain(server.arg("nr").toInt(), 0, 100);
  if (server.hasArg("sl"))   cfgSl   = constrain(server.arg("sl").toInt(), 0, 100);
  if (server.hasArg("sr"))   cfgSr   = constrain(server.arg("sr").toInt(), 0, 100);
  if (server.hasArg("bc"))   cfgBc   = constrain(server.arg("bc").toInt(), 0, 100);
  if (server.hasArg("cap"))  cfgCap  = constrain(server.arg("cap").toInt(), 30, 100);
  if (server.hasArg("lag"))  cfgLag  = constrain(server.arg("lag").toInt(), 0, 1000);
  if (server.hasArg("acft")) {
    String name = server.arg("acft");
    name.trim();
    if (name.length() == 0) {
      cfgAcft[0] = 0;
    } else if (!applyAircraftPreset(name.c_str())) {
      // Unknown id: keep timing from query args, remember label if it fits
      strncpy(cfgAcft, name.c_str(), sizeof(cfgAcft) - 1);
      cfgAcft[sizeof(cfgAcft) - 1] = 0;
    }
  }

  flashDirty = true;
  lastChangeMs = millis();
  updateLightingPattern(millis());

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", String("{\"ok\":1,\"now\":") + millis() + "}");
}

struct AcftPreset {
  const char* name;
  int sync;
  int alt;
  int cnt;
  int sc;
  int sp;
  int bc2;
  int bp;
};

// Keep in sync with dashboard AIRCRAFT library in INDEX_HTML
static const AcftPreset ACFT_PRESETS[] = {
  // Families
  {"boeing",   1, 0, 1, 1200, 50, 1000, 90},
  {"airbus",   1, 1, 2, 1100, 45, 1100, 100},
  {"embraer",  1, 0, 2, 1200, 50, 1000, 90},
  {"cessna",   0, 0, 1, 1200, 60, 1200, 100},
  {"comet",    1, 0, 4, 1400, 35, 1100, 90},
  {"bizjet",   1, 1, 2, 1000, 40, 1000, 80},
  // Boeing
  {"b737",     1, 0, 1, 1200, 50, 1000, 90},
  {"b747",     1, 0, 1, 1250, 55, 1050, 95},
  {"b757",     1, 0, 1, 1200, 50, 1000, 90},
  {"b767",     1, 0, 1, 1200, 50, 1000, 90},
  {"b777",     1, 0, 1, 1150, 50, 1000, 90},
  {"b787",     1, 0, 1, 1100, 45,  950, 85},
  // Airbus
  {"a220",     1, 1, 2, 1150, 45, 1150, 95},
  {"a320",     1, 1, 2, 1100, 45, 1100, 100},
  {"a330",     1, 1, 2, 1100, 45, 1100, 100},
  {"a350",     1, 1, 2, 1050, 40, 1050, 95},
  {"a380",     1, 1, 2, 1100, 45, 1100, 100},
  // Regional
  {"e170",     1, 0, 2, 1200, 50, 1000, 90},
  {"crj",      1, 0, 2, 1150, 45, 1000, 90},
  {"dash8",    1, 0, 1, 1200, 55, 1100, 95},
  {"atr",      1, 0, 1, 1250, 55, 1150, 95},
  {"md80",     1, 0, 1, 1200, 50, 1000, 90},
  // Bizjet
  {"citation", 1, 1, 2, 1000, 40, 1000, 80},
  {"learjet",  1, 1, 2,  950, 40,  950, 80},
  {"gulfstrm", 1, 1, 2, 1000, 40, 1000, 85},
  {"challeng", 1, 1, 2, 1000, 40, 1000, 80},
  // GA
  {"c172",     0, 0, 1, 1200, 60, 1200, 100},
  {"c208",     0, 0, 1, 1250, 60, 1200, 100},
  {"sr22",     0, 0, 1, 1150, 55, 1150, 95},
  {"da40",     0, 0, 1, 1200, 55, 1200, 100},
  {"piper",    0, 0, 1, 1200, 60, 1200, 100},
};

bool applyAircraftPreset(const char* name) {
  if (!name || !name[0]) return false;
  for (size_t i = 0; i < sizeof(ACFT_PRESETS) / sizeof(ACFT_PRESETS[0]); i++) {
    if (strcasecmp(ACFT_PRESETS[i].name, name) != 0) continue;
    if (strcasecmp(cfgAcft, ACFT_PRESETS[i].name) == 0
        && cfgSync == ACFT_PRESETS[i].sync
        && cfgAlt == ACFT_PRESETS[i].alt
        && cfgCnt == ACFT_PRESETS[i].cnt
        && cfgSc == ACFT_PRESETS[i].sc
        && cfgSp == ACFT_PRESETS[i].sp
        && cfgBc2 == ACFT_PRESETS[i].bc2
        && cfgBp == ACFT_PRESETS[i].bp) {
      return true;
    }
    cfgSync = ACFT_PRESETS[i].sync;
    cfgAlt  = ACFT_PRESETS[i].alt;
    cfgMtim = 0;
    cfgCnt  = ACFT_PRESETS[i].cnt;
    cfgSc   = ACFT_PRESETS[i].sc;
    cfgSp   = ACFT_PRESETS[i].sp;
    cfgBc2  = ACFT_PRESETS[i].bc2;
    cfgBp   = ACFT_PRESETS[i].bp;
    strncpy(cfgAcft, ACFT_PRESETS[i].name, sizeof(cfgAcft) - 1);
    cfgAcft[sizeof(cfgAcft) - 1] = 0;
    flashDirty = true;
    lastChangeMs = millis();
    Serial.printf("MSFS aircraft preset: %s\n", cfgAcft);
    return true;
  }
  return false;
}

void handleUdp() {
  int packetSize = udp.parsePacket();
  if (packetSize <= 0 || cfgMan) return;

  char buf[192];
  int len = udp.read(buf, sizeof(buf) - 1);
  if (len <= 0) return;
  buf[len] = '\0';
  String msg(buf);
  msg.trim();

  if (msg.indexOf("BCN=0") >= 0) cfgBcn = 0;
  if (msg.indexOf("BCN=1") >= 0) cfgBcn = 1;
  if (msg.indexOf("NAV=0") >= 0) cfgNav = 0;
  if (msg.indexOf("NAV=1") >= 0) cfgNav = 1;
  if (msg.indexOf("STR=0") >= 0) cfgStr = 0;
  if (msg.indexOf("STR=1") >= 0) cfgStr = 1;

  int ac = msg.indexOf("ACFT=");
  if (ac >= 0) {
    int start = ac + 5;
    int end = start;
    while (end < (int)msg.length()) {
      char c = msg.charAt(end);
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') break;
      end++;
    }
    String name = msg.substring(start, end);
    name.trim();
    if (name.length() > 0) applyAircraftPreset(name.c_str());
  }
}

void setup() {
  esp_brownout_disable();

  Serial.begin(115200);
  delay(1200);
  Serial.println("\n=== AircraftLights ESP32-S3 Booting ===");
  Serial.printf("Firmware: %s\n", FW_VERSION);

  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  // Hold BOOT ~2s during/just after reset to wipe Wi‑Fi and force setup hotspot
  bool forceSetup = false;
  if (digitalRead(PIN_BOOT_BTN) == LOW) {
    Serial.println("BOOT held - keep holding 2s to force Wi‑Fi setup…");
    uint32_t t0 = millis();
    while (digitalRead(PIN_BOOT_BTN) == LOW && (millis() - t0) < 2000) {
      delay(20);
    }
    if ((millis() - t0) >= 2000) {
      forceSetup = true;
      Serial.println("Forced setup portal (Wi‑Fi NVS will be cleared)");
    }
  }

  loadPrefs();
  if (forceSetup) {
    clearWifiCreds();
  }

  ledcAttach(PIN_NAV_L,    PWM_FREQ, PWM_RES);
  ledcAttach(PIN_NAV_R,    PWM_FREQ, PWM_RES);
  ledcAttach(PIN_STROBE_L, PWM_FREQ, PWM_RES);
  ledcAttach(PIN_STROBE_R, PWM_FREQ, PWM_RES);
  ledcAttach(PIN_BEACON,   PWM_FREQ, PWM_RES);

  updateLightingPattern(millis());

  server.on("/", handleRoot);
  server.on("/config", handleConfig);
  server.on("/state", handleState);
  server.on("/set", handleSet);
  server.on("/update", HTTP_GET, handleUpdateGet);
  server.on("/update", HTTP_POST, handleUpdatePost, handleUpdateUpload);
  server.on("/ghota/status", handleGhStatus);
  server.on("/ghota/prefs", handleGhPrefs);
  server.on("/ghota/auto", handleGhPrefs); // legacy alias
  server.on("/ghota/check", handleGhCheck);
  server.on("/ghota/progress", handleGhProgress);
  server.on("/wifi/status", handleWifiStatus);
  server.on("/wifi/scan", handleWifiScan);
  server.on("/wifi/connect", HTTP_POST, handleWifiConnect);
  server.on("/wifi", HTTP_POST, handleWifiSave);
  server.on("/wifi/forget", HTTP_POST, handleWifiForget);
  // Captive-portal hooks - triggers Windows “Sign in to network” / phone login sheet
  server.on("/generate_204", handleCaptivePortal);
  server.on("/gen_204", handleCaptivePortal);
  server.on("/hotspot-detect.html", handleCaptivePortal);
  server.on("/library/test/success.html", handleCaptivePortal);
  server.on("/canonical.html", handleCaptivePortal);
  server.on("/success.txt", handleCaptivePortal);
  server.on("/ncsi.txt", handleCaptivePortal);
  server.on("/connecttest.txt", handleCaptivePortal);
  server.on("/redirect", handleCaptivePortal);
  server.on("/fwlink/", handleCaptivePortal);
  server.on("/fwlink", handleCaptivePortal);
  server.on("/wpad.dat", handleWpad);
  server.onNotFound(handleCaptivePortal);

  // Bring Wi‑Fi up BEFORE udp.begin / server.begin (UDP-before-WiFi crashes ESP32-S3)
  if (wifiConfigured && !forceSetup) {
    Serial.printf("Saved Wi‑Fi found (%s) - joining router (no setup hotspot)…\n", wifiSsid);
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    delay(100);
    WiFi.setSleep(false);
    WiFi.begin(wifiSsid, wifiPass);
    uint32_t startAttempt = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - startAttempt < 15000) {
      delay(400);
      Serial.print('.');
    }
    Serial.println();
    if (WiFi.status() == WL_CONNECTED) {
      setupMode = false;
      Serial.println("========================================");
      Serial.println("Already on your home Wi‑Fi - no ESP hotspot.");
      Serial.printf("Open: http://%s/\n", WiFi.localIP().toString().c_str());
      Serial.printf("  or: http://%s.local/\n", MDNS_HOST);
      Serial.println("Hold BOOT 2s at reset to re-show setup hotspot.");
      Serial.println("========================================");
      startLanServices();
    } else {
      Serial.println("Saved Wi‑Fi failed - opening setup portal");
      startSetupPortal();
    }
  } else {
    startSetupPortal();
  }

  udp.begin(UDP_PORT);
  server.begin();
  Serial.println("HTTP server started");
}

void loop() {
  if (setupMode) {
    // Drain DNS queue quickly so OS captive probes resolve to SoftAP IP
    for (int i = 0; i < 6; i++) dnsServer.processNextRequest();
  }
  if (otaReady) ArduinoOTA.handle();
  server.handleClient();

  if (portalTeardownAt && (int32_t)(millis() - portalTeardownAt) >= 0) {
    teardownSetupPortal();
  }

  if (otaBusy) return;
  if (!setupMode) handleUdp();
  uint32_t now = millis();
  updateLightingPattern(now);
  if (flashDirty && (now - lastChangeMs >= 800)) {
    savePrefs();
  }

  // Online GitHub traffic only when Local only is OFF and Auto-check is ON
  if (!setupMode && !cfgGhLocal && cfgGhAutoCheck && githubConfigured()
      && WiFi.status() == WL_CONNECTED) {
    if (!ghFirstCheckDone && now >= GH_FIRST_CHECK_MS) {
      ghFirstCheckDone = true;
      lastGhCheckMs = now;
      checkGithubOta(cfgGhAutoUpdate != 0);
    } else if (ghFirstCheckDone && (now - lastGhCheckMs >= GH_CHECK_INTERVAL_MS)) {
      lastGhCheckMs = now;
      checkGithubOta(cfgGhAutoUpdate != 0);
    }
  }
}