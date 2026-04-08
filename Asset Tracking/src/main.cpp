#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <WiFiManager.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <SPIFFS.h>

const char* apSsid     = "St. Joe's Zone Tracker";
const char* apPassword = "stjoes";

// Server config stored in NVS
struct ServerConfig { char serverUrl[128]; char apiKey[64]; };
Preferences prefs;
char g_serverUrl[128] = "";
char g_apiKey[64]     = "";

bool loadServerConfig(ServerConfig& c) {
  prefs.begin("srv-cfg", true);
  bool ok = prefs.isKey("srvUrl");
  if (ok) {
    prefs.getString("srvUrl", c.serverUrl, sizeof(c.serverUrl));
    prefs.getString("apiKey", c.apiKey, sizeof(c.apiKey));
  }
  prefs.end();
  return ok && strlen(c.serverUrl) > 0;
}

void saveServerConfig(const ServerConfig& c) {
  prefs.begin("srv-cfg", false);
  prefs.putString("srvUrl", c.serverUrl);
  prefs.putString("apiKey", c.apiKey);
  prefs.end();
}

void clearServerConfig() {
  prefs.begin("srv-cfg", false);
  prefs.clear();
  prefs.end();
}

bool runWifiPortal(ServerConfig& c) {
  Serial.println("[WiFi] Starting config portal");
  WiFiManager wm;
  wm.setTitle("Zone Tracker - WiFi Setup");

  WiFiManagerParameter p_srv_hdr("<hr><p style='color:#555'><b>Server API</b></p>");
  WiFiManagerParameter p_srv("srv_url", "Server URL", "https://zonetrackers.com/api", 127);
  WiFiManagerParameter p_key("api_key", "API Key", c.apiKey, 63);

  wm.addParameter(&p_srv_hdr);
  wm.addParameter(&p_srv);
  wm.addParameter(&p_key);
  wm.setConfigPortalTimeout(60);
  wm.autoConnect("ZoneTracker-Setup");

  strncpy(c.serverUrl, p_srv.getValue(), 127);
  strncpy(c.apiKey, p_key.getValue(), 63);
  return WiFi.status() == WL_CONNECTED;
}

// ── Local fingerprint storage ────────────────────────────────────────────────
#define SCAN_INTERVAL_MS  2000
#define ALERT_PIN         14
#define MAX_SCAN_APS      7
#define MAX_FINGERPRINTS  20
#define FP_FILE           "/fingerprints.json"

struct APEntry {
  char bssid[20];
  int  rssi;
};

struct Fingerprint {
  char    room[64];
  APEntry aps[MAX_SCAN_APS]; // up to 7 APs for better resolution
  int     apCount;
};

Fingerprint fingerprints[MAX_FINGERPRINTS];
int         fingerprintCount = 0;

void loadFingerprints() {
  if (!SPIFFS.exists(FP_FILE)) return;
  File f = SPIFFS.open(FP_FILE, "r");
  if (!f) return;
  JsonDocument doc;
  if (deserializeJson(doc, f) != DeserializationError::Ok) { f.close(); return; }
  f.close();
  fingerprintCount = 0;
  for (JsonObject fp : doc.as<JsonArray>()) {
    if (fingerprintCount >= MAX_FINGERPRINTS) break;
    Fingerprint& p = fingerprints[fingerprintCount];
    strncpy(p.room, fp["room"] | "", 63);
    p.apCount = 0;
    for (JsonObject ap : fp["aps"].as<JsonArray>()) {
      if (p.apCount >= MAX_SCAN_APS) break;
      strncpy(p.aps[p.apCount].bssid, ap["bssid"] | "", 19);
      p.aps[p.apCount].rssi = ap["rssi"] | 0;
      p.apCount++;
    }
    fingerprintCount++;
  }
  Serial.printf("[FP] Loaded %d fingerprints\n", fingerprintCount);
}

void saveFingerprints() {
  File f = SPIFFS.open(FP_FILE, "w");
  if (!f) { Serial.println("[FP] Save failed"); return; }
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (int i = 0; i < fingerprintCount; i++) {
    JsonObject fp = arr.add<JsonObject>();
    fp["room"] = fingerprints[i].room;
    JsonArray aps = fp["aps"].to<JsonArray>();
    for (int j = 0; j < fingerprints[i].apCount; j++) {
      JsonObject ap = aps.add<JsonObject>();
      ap["bssid"] = fingerprints[i].aps[j].bssid;
      ap["rssi"]  = fingerprints[i].aps[j].rssi;
    }
  }
  serializeJson(doc, f);
  f.close();
  Serial.printf("[FP] Saved %d fingerprints\n", fingerprintCount);
}

// ── Zone matching (local) ────────────────────────────────────────────────────
LiquidCrystal_I2C lcd(0x27, 16, 2);
WebServer   server(80);
String      currentZone    = "Scanning...";
APEntry     scanAps[MAX_SCAN_APS];
int         scanApCount    = 0;
unsigned long lastScanTime   = 0;
bool          scanInProgress = false;
bool          pendingRecord  = false;
char          pendingRoom[64] = "";

String matchZone() {
  if (scanApCount == 0 || fingerprintCount == 0) return "Unknown";
  int bestScore = 0, bestIdx = -1;
  for (int i = 0; i < fingerprintCount; i++) {
    int score = 0;
    for (int j = 0; j < scanApCount; j++) {
      for (int k = 0; k < fingerprints[i].apCount; k++) {
        if (strcasecmp(scanAps[j].bssid, fingerprints[i].aps[k].bssid) == 0) {
          score += max(0, 100 - abs(scanAps[j].rssi - fingerprints[i].aps[k].rssi));
        }
      }
    }
    if (score > bestScore) { bestScore = score; bestIdx = i; }
  }
  if (bestIdx < 0 || bestScore == 0) return "Unknown";
  return String(fingerprints[bestIdx].room);
}

void recordFingerprint() {
  if (scanApCount == 0) return;
  int idx = -1;
  for (int i = 0; i < fingerprintCount; i++) {
    if (strcasecmp(fingerprints[i].room, pendingRoom) == 0) { idx = i; break; }
  }
  if (idx < 0) {
    if (fingerprintCount >= MAX_FINGERPRINTS) return;
    idx = fingerprintCount++;
  }
  strncpy(fingerprints[idx].room, pendingRoom, 63);
  fingerprints[idx].apCount = scanApCount;
  for (int i = 0; i < scanApCount; i++) fingerprints[idx].aps[i] = scanAps[i];
  saveFingerprints();
  Serial.printf("[FP] Recorded: %s\n", pendingRoom);
}

// ── Web UI ───────────────────────────────────────────────────────────────────
void handleRoot() {
  String html =
    "<!DOCTYPE html><html><head>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Zone Tracker</title>"
    "<style>"
    "body{font-family:sans-serif;padding:16px;max-width:420px;margin:0 auto;background:#f0f2f5}"
    "h1{color:#333;margin:0 0 4px}p.sub{color:#888;margin:0 0 12px;font-size:.9em}"
    ".card{background:#fff;border-radius:10px;padding:16px;margin:10px 0;box-shadow:0 1px 4px rgba(0,0,0,.08)}"
    ".label{font-size:.75em;text-transform:uppercase;color:#999;letter-spacing:.05em}"
    ".zone{font-size:2em;font-weight:bold;color:#007bff;margin:2px 0}"
    ".ap{display:flex;justify-content:space-between;align-items:center;"
    "padding:7px 0;border-bottom:1px solid #f0f0f0;font-size:.88em}"
    ".ap:last-child{border-bottom:none}"
    ".bssid{font-family:monospace}"
    ".bars{color:#007bff;font-size:1.1em;letter-spacing:1px}"
    ".rssi{color:#aaa;font-size:.82em;margin-left:6px}"
    ".room-row{display:flex;justify-content:space-between;align-items:center;"
    "padding:6px 0;border-bottom:1px solid #f0f0f0;font-size:.88em}"
    ".room-row:last-child{border-bottom:none}"
    ".room-name{font-weight:bold;color:#333}"
    ".room-ap{font-family:monospace;color:#888;font-size:.82em}"
    ".del{background:none;border:none;color:#dc3545;font-size:.85em;cursor:pointer;"
    "padding:4px 8px;border-radius:4px;width:auto}"
    "input{width:100%;padding:11px;font-size:1em;border:1px solid #ddd;"
    "border-radius:6px;box-sizing:border-box;margin:8px 0}"
    "button{width:100%;padding:12px;background:#28a745;color:#fff;"
    "border:none;border-radius:6px;font-size:1em;cursor:pointer;margin-top:2px}"
    ".reset{display:block;text-align:center;color:#dc3545;font-size:.85em;"
    "margin-top:14px;text-decoration:none}"
    ".tip{color:#aaa;font-size:.78em;margin:4px 0 0}"
    "</style>"
    "<script>"
    "function updateStatus(){"
    "fetch('/status').then(r=>r.json()).then(d=>{"
    "document.getElementById('zone').textContent=d.zone;"
    "var ap=document.getElementById('aps');"
    "ap.innerHTML='';"
    "d.aps.forEach(function(a,i){"
    "var bars='';for(var x=0;x<a.bars;x++)bars+='&#9646;';for(var x=a.bars;x<5;x++)bars+='&#9647;';"
    "ap.innerHTML+=\"<div class='ap'><span class='bssid'>\"+(i+1)+'. '+a.bssid+\"</span><span><span class='bars'>\"+bars+\"</span><span class='rssi'>\"+a.rssi+\" dBm</span></span></div>\";"
    "});"
    "}).catch(function(){});}"
    "setInterval(updateStatus,7000);"
    "</script>"
    "</head><body>"
    "<h1>Zone Tracker</h1>"
    "<p class='sub'>Live &mdash; updates every 7s</p>"

    "<div class='card'>"
    "<div class='label'>Current Zone</div>"
    "<div class='zone' id='zone'>" + currentZone + "</div>"
    "</div>"

    "<div class='card'>"
    "<div class='label'>Top Access Points</div>"
    "<div id='aps'>";
  if (scanApCount == 0) {
    html += "<p style='color:#bbb;margin:8px 0'>Scanning...</p>";
  } else {
    for (int i = 0; i < scanApCount; i++) {
      int bars = map(constrain(scanAps[i].rssi, -90, -30), -90, -30, 1, 5);
      String b = "";
      for (int x = 0; x < bars; x++) b += "&#9646;";
      for (int x = bars; x < 5; x++) b += "&#9647;";
      html += "<div class='ap'>"
              "<span class='bssid'>" + String(i+1) + ". " + String(scanAps[i].bssid) + "</span>"
              "<span><span class='bars'>" + b + "</span>"
              "<span class='rssi'>" + String(scanAps[i].rssi) + " dBm</span></span>"
              "</div>";
    }
  }
  html += "</div></div>"

    "<div class='card'>"
    "<div class='label'>Calibrate &mdash; Record This Room</div>"
    "<p class='tip'>Stand in the room, enter its name, press Record. Repeat 3&ndash;5x per room.</p>"
    "<form action='/record' method='POST'>"
    "<input name='room' placeholder='e.g. Room 2445, ICU Wing, Hallway 3' required>"
    "<button type='submit'>&#9679;&nbsp; Record Top 3 APs for this Room</button>"
    "</form>"
    "</div>";

  // Calibrated rooms list
  html += "<div class='card'>"
    "<div class='label'>Calibrated Rooms (" + String(fingerprintCount) + ")</div>";
  if (fingerprintCount == 0) {
    html += "<p style='color:#bbb;margin:8px 0'>No rooms recorded yet.</p>";
  } else {
    for (int i = 0; i < fingerprintCount; i++) {
      String topAp = fingerprints[i].apCount > 0 ? String(fingerprints[i].aps[0].bssid) : "-";
      String roomEnc = String(fingerprints[i].room);
      html += "<div class='room-row'>"
              "<div><span class='room-name'>" + roomEnc + "</span><br>"
              "<span class='room-ap'>" + topAp + "</span></div>"
              "<form action='/delete' method='POST' style='margin:0'>"
              "<input type='hidden' name='room' value='" + roomEnc + "'>"
              "<button class='del' type='submit' "
              "onclick=\"return confirm('Delete " + roomEnc + "?')\">&#10005; Remove</button>"
              "</form>"
              "</div>";
    }
  }
  html += "</div>"
    "<a class='reset' href='/reset-wifi' "
    "onclick=\"return confirm('Clear WiFi and restart?')\">Reset WiFi credentials</a>"
    "</body></html>";

  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  server.send(200, "text/html", html);
}

void handleStatus() {
  String json = "{\"zone\":\"" + currentZone + "\",\"aps\":[";
  for (int i = 0; i < scanApCount; i++) {
    int bars = map(constrain(scanAps[i].rssi, -90, -30), -90, -30, 1, 5);
    if (i > 0) json += ",";
    json += "{\"bssid\":\"" + String(scanAps[i].bssid) +
            "\",\"rssi\":" + String(scanAps[i].rssi) +
            ",\"bars\":" + String(bars) + "}";
  }
  json += "]}";
  server.sendHeader("Cache-Control", "no-cache");
  server.send(200, "application/json", json);
}

void handleRecord() {
  if (!server.hasArg("room") || server.arg("room").isEmpty()) {
    server.sendHeader("Location", "/");
    server.send(303); return;
  }
  strncpy(pendingRoom, server.arg("room").c_str(), 63);
  pendingRecord = true;
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleDelete() {
  if (server.hasArg("room")) {
    String room = server.arg("room");
    for (int i = 0; i < fingerprintCount; i++) {
      if (room.equalsIgnoreCase(String(fingerprints[i].room))) {
        for (int j = i; j < fingerprintCount - 1; j++) fingerprints[j] = fingerprints[j + 1];
        fingerprintCount--;
        saveFingerprints();
        Serial.printf("[FP] Deleted: %s\n", room.c_str());
        break;
      }
    }
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleResetWifi() {
  clearServerConfig();
  WiFiManager wm;
  wm.resetSettings();
  server.send(200, "text/html",
    "<!DOCTYPE html><html><body>"
    "<p>WiFi credentials cleared. Restarting...</p>"
    "</body></html>");
  delay(1000);
  ESP.restart();
}

// ── Server sync (best-effort) ────────────────────────────────────────────────
void syncToServer() {
  if (WiFi.status() != WL_CONNECTED || strlen(g_serverUrl) == 0) return;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.begin(client, g_serverUrl);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + g_apiKey);
  http.setTimeout(5000);

  JsonDocument doc;
  doc["device_id"] = WiFi.macAddress();
  doc["zone"]      = currentZone;
  doc["uptime_ms"] = millis();
  JsonArray aps = doc["aps"].to<JsonArray>();
  for (int i = 0; i < scanApCount; i++) {
    JsonObject ap = aps.add<JsonObject>();
    ap["bssid"] = scanAps[i].bssid;
    ap["rssi"]  = scanAps[i].rssi;
  }
  String body;
  serializeJson(doc, body);
  int code = http.POST(body);
  Serial.printf("[API] %d\n", code);
  http.end();
}

void calibrateOnServer() {
  if (WiFi.status() != WL_CONNECTED || strlen(g_serverUrl) == 0) return;

  String calUrl = String(g_serverUrl);
  if (!calUrl.endsWith("/calibrate")) {
    if (calUrl.endsWith("/api")) calUrl += "/calibrate";
    else calUrl += "/calibrate";
  }

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.begin(client, calUrl);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + g_apiKey);
  http.setTimeout(5000);

  JsonDocument doc;
  doc["room"] = pendingRoom;
  JsonArray aps = doc["aps"].to<JsonArray>();
  for (int i = 0; i < scanApCount; i++) {
    JsonObject ap = aps.add<JsonObject>();
    ap["bssid"] = scanAps[i].bssid;
    ap["rssi"]  = scanAps[i].rssi;
  }
  String body;
  serializeJson(doc, body);
  int code = http.POST(body);
  Serial.printf("[CAL] %d\n", code);
  http.end();
}

// ── Setup & Loop ─────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(9600);

  if (!SPIFFS.begin(true)) Serial.println("[SPIFFS] Mount failed");
  else loadFingerprints();

  Wire.begin(8, 9); // ESP32-S3: SDA=8, SCL=9
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0); lcd.print("Starting");
  lcd.setCursor(0, 1); lcd.print("Tracker...");

  ServerConfig cfg = {};
  loadServerConfig(cfg);

  lcd.clear();
  lcd.setCursor(0, 0); lcd.print("WiFi Setup...");
  bool wifiOk = runWifiPortal(cfg);
  saveServerConfig(cfg);

  strncpy(g_serverUrl, cfg.serverUrl, 127);
  strncpy(g_apiKey, cfg.apiKey, 63);

  // Force AP+STA after WiFiManager
  delay(500);
  WiFi.mode(WIFI_OFF);
  delay(200);
  WiFi.mode(WIFI_AP_STA);
  delay(200);
  IPAddress localIP(192, 168, 1, 1);
  IPAddress gateway(192, 168, 1, 1);
  IPAddress subnet(255, 255, 255, 0);
  WiFi.softAPConfig(localIP, gateway, subnet);
  WiFi.softAP(apSsid, apPassword);
  delay(500);
  Serial.print("AP IP: "); Serial.println(WiFi.softAPIP());

  lcd.clear();
  lcd.setCursor(0, 0); lcd.print(wifiOk ? "WiFi: OK" : "WiFi: Failed");
  lcd.setCursor(0, 1); lcd.print("Zone: Scanning");
  delay(2000);

  pinMode(ALERT_PIN, OUTPUT);
  digitalWrite(ALERT_PIN, LOW);

  server.on("/",           handleRoot);
  server.on("/status",     handleStatus);
  server.on("/record",     HTTP_POST, handleRecord);
  server.on("/delete",     HTTP_POST, handleDelete);
  server.on("/reset-wifi", handleResetWifi);
  server.onNotFound([]() {
    server.sendHeader("Location", "/");
    server.send(303);
  });
  server.begin();
  Serial.println("HTTP server started");

  lastScanTime = millis();
}

void loop() {
  server.handleClient();

  unsigned long now = millis();
  if (!scanInProgress && (now - lastScanTime >= SCAN_INTERVAL_MS)) {
    WiFi.scanNetworks(true, false, true, 150);
    scanInProgress = true;
    lastScanTime = now;
  }

  if (scanInProgress) {
    int n = WiFi.scanComplete();
    if (n == WIFI_SCAN_FAILED) {
      scanInProgress = false;
      Serial.println("Scan failed, retrying...");
    } else if (n >= 0) {
      scanInProgress = false;
      scanApCount = 0;

      // Deduplicate by physical AP (first 5 octets), keep strongest RSSI
      struct ApBest { char base[15]; char bssid[20]; int rssi; };
      ApBest apBest[20];
      int apBestCount = 0;

      for (int i = 0; i < n && apBestCount < 20; i++) {
        String bssidStr = WiFi.BSSIDstr(i);
        char base[15];
        strncpy(base, bssidStr.c_str(), 14); base[14] = '\0';
        int rssi = WiFi.RSSI(i);
        int found = -1;
        for (int j = 0; j < apBestCount; j++) {
          if (strncmp(apBest[j].base, base, 14) == 0) { found = j; break; }
        }
        if (found >= 0) {
          if (rssi > apBest[found].rssi) {
            apBest[found].rssi = rssi;
            strncpy(apBest[found].bssid, bssidStr.c_str(), 19);
          }
        } else {
          strncpy(apBest[apBestCount].base, base, 15);
          strncpy(apBest[apBestCount].bssid, bssidStr.c_str(), 19);
          apBest[apBestCount].rssi = rssi;
          apBestCount++;
        }
      }

      // Sort by RSSI descending, keep top 3
      for (int i = 0; i < apBestCount - 1; i++)
        for (int j = i + 1; j < apBestCount; j++)
          if (apBest[j].rssi > apBest[i].rssi) {
            ApBest tmp = apBest[i]; apBest[i] = apBest[j]; apBest[j] = tmp;
          }
      scanApCount = min(apBestCount, MAX_SCAN_APS);
      for (int i = 0; i < scanApCount; i++) {
        strncpy(scanAps[i].bssid, apBest[i].bssid, 19);
        scanAps[i].rssi = apBest[i].rssi;
      }

      // Record calibration sample if pending
      if (pendingRecord) {
        recordFingerprint();
        calibrateOnServer();
        pendingRecord = false;
      }

      // Local zone matching
      currentZone = matchZone();
      syncToServer();

      // Update LCD
      lcd.clear();
      lcd.setCursor(0, 0); lcd.print("Zone:");
      lcd.setCursor(0, 1); lcd.print(currentZone.substring(0, 16));

      Serial.printf("Zone: %s | Top: %s(%d)\n",
        currentZone.c_str(),
        scanApCount > 0 ? scanAps[0].bssid : "-",
        scanApCount > 0 ? scanAps[0].rssi : 0);

      WiFi.scanDelete();
      digitalWrite(ALERT_PIN, LOW);
    }
  }
}
