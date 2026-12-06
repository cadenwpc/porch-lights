// Porch Lights relay
// ESP32 that keeps one steady Bluetooth LE link to the SurpLife / Zengge
// "Symphony_Line" controller (product 0xAA) and exposes it over Wi-Fi:
//   - http://porchlights.local/  : the Porch Lights web app
//   - Alexa (local Hue emulation): "Porch Lights" plus a few scene devices
//
// First boot: joins nothing, opens a Wi-Fi network called "PorchLights-Setup".
// Connect to it with a phone and pick your home Wi-Fi.

#include <Arduino.h>
#include <stdarg.h>
#include <WiFi.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <ESPmDNS.h>
#include <NimBLEDevice.h>
#include <Espalexa.h>
#include "page.h"    // generated in CI from index.html (gzipped)
#include "scenes.h"
#include "sun.h"
#include "porch_sched.h"
#include <Preferences.h>
#include <time.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>
#include <esp_ota_ops.h>

// ---- settings -------------------------------------------------------------
static const char* HOSTNAME   = "porchlights";            // http://porchlights.local
static const char* TARGET_MAC = "08:65:f0:75:df:1f";      // from the SurpLife app's device page
static const char* SVC_UUID   = "ffff";
static const char* WR_UUID    = "ff01";
static const char* NT_UUID    = "ff02";
static const char* OTA_URL    = "https://cadenwpc.github.io/porch-lights/flash/app.bin";
static const char* FW_BUILD   = __DATE__ " " __TIME__;
static const char* DEFAULT_TZ = "EST5EDT,M3.2.0,M11.1.0"; // US Eastern; changeable in the app

// ---- shared state ---------------------------------------------------------
WebServer server(80);
Espalexa espalexa;
EspalexaDevice* mainDev = nullptr;

struct Cmd { uint8_t id; uint16_t len; uint8_t data[200]; };
static QueueHandle_t cmdQ;

static volatile bool bleUp = false;
static volatile int bleRssi = 0;
static String bleName = "";
static String bleAddr = "";
static NimBLEClient* client = nullptr;
static NimBLERemoteCharacteristic* wr = nullptr;
static uint8_t seqNo = 0;
static uint32_t notes = 0, writes = 0, connects = 0, attempts = 0, scans = 0;
static char lastErr[120] = "";
static void setErr(const char* fmt, ...) {
  char b[120]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
  memcpy(lastErr, b, sizeof(b));  // whole-buffer copy; readers only ever see a terminated string
  Serial.printf("BLE: %s\n", b);
}
static volatile int seenRssi = 0;
static TaskHandle_t bleTaskHandle = nullptr;


// What the lights are showing, so Alexa brightness changes can re-send it.
enum Mode : uint8_t { M_COLOR, M_WHITE, M_SCENE, M_XMAS };
static Mode lastMode = M_COLOR;
static uint16_t lastHue = 30;
static uint8_t lastSat = 100;
static int lastScene = 0;
static uint8_t lastBri = 100;

// ---- command queue --------------------------------------------------------
static bool enqueue(const uint8_t* d, uint16_t n, uint8_t id) {
  if (n == 0 || n > sizeof(Cmd::data)) return false;
  Cmd c; c.id = id; c.len = n; memcpy(c.data, d, n);
  return xQueueSend(cmdQ, &c, pdMS_TO_TICKS(50)) == pdTRUE;
}

static uint8_t clampPct(int v) { return v < 1 ? 1 : (v > 100 ? 100 : v); }

static void cmdPower(bool on) {
  uint8_t p[13] = {0x3B, (uint8_t)(on ? 0x23 : 0x24), 0, 0, 0, 0, 0, 0, 0, 0x32, 0, 0, 0};
  uint8_t s = 0; for (int i = 0; i < 12; i++) s += p[i];
  p[12] = s;
  enqueue(p, sizeof(p), 0x0B);
}

static void cmdColor(uint16_t hue, uint8_t sat, uint8_t bri) {
  const uint8_t n = 20;
  uint8_t p[7 + 4 * n] = {0xE1, 0x03, 0x00, n, 0x00, 0x00, n};
  uint16_t v = ((hue % 360) << 7) | (sat > 100 ? 100 : sat);
  for (int i = 0; i < n; i++) {
    p[7 + i * 4] = 0xA1; p[8 + i * 4] = v >> 8; p[9 + i * 4] = v & 0xFF; p[10 + i * 4] = clampPct(bri);
  }
  enqueue(p, sizeof(p), 0x0B);
}

static void cmdWhite(uint8_t bri) {
  uint8_t p[14] = {0xE0, 0x01, 0x00, 0xB1, 0, 0, 0, 0, clampPct(bri), 0, 0, 0x14, 0, 0};
  enqueue(p, sizeof(p), 0x0A);
}

static void cmdScene(int idx, uint8_t bri) {
  if (idx < 0 || idx >= SCENE_COUNT) return;
  uint8_t p[200];
  uint8_t n = SCENES[idx].len;
  memcpy(p, SCENES[idx].payload, n);
  p[3] = clampPct(bri);
  enqueue(p, n, 0x0B);
}

static void cmdXmasColors(uint8_t bri) {  // static red / green alternating along the roofline
  const uint8_t n = 20;
  uint8_t p[7 + 4 * n] = {0xE1, 0x03, 0x00, n, 0x00, 0x00, n};
  for (int i = 0; i < n; i++) {
    uint16_t v = ((i % 2 ? 120 : 0) << 7) | 100;
    p[7 + i * 4] = 0xA1; p[8 + i * 4] = v >> 8; p[9 + i * 4] = v & 0xFF; p[10 + i * 4] = clampPct(bri);
  }
  enqueue(p, sizeof(p), 0x0B);
}

static void reapply() {
  if (lastMode == M_XMAS) { cmdXmasColors(lastBri); return; }
  if (lastMode == M_COLOR) cmdColor(lastHue, lastSat, lastBri);
  else if (lastMode == M_WHITE) cmdWhite(lastBri);
  else cmdScene(lastScene, lastBri);
}

static void rgbToHs(uint8_t r, uint8_t g, uint8_t b, uint16_t& h, uint8_t& s) {
  uint8_t mx = max(r, max(g, b)), mn = min(r, min(g, b));
  int d = mx - mn;
  if (d == 0) { h = 0; s = 0; return; }
  float hf;
  if (mx == r) hf = 60.0f * fmodf(((float)(g - b) / d), 6.0f);
  else if (mx == g) hf = 60.0f * (((float)(b - r) / d) + 2.0f);
  else hf = 60.0f * (((float)(r - g) / d) + 4.0f);
  if (hf < 0) hf += 360.0f;
  h = (uint16_t)hf % 360;
  s = (uint8_t)((d * 100) / mx);
}

// ---- Bluetooth ------------------------------------------------------------
class ClientCB : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient* c) override { bleUp = false; wr = nullptr; Serial.println("BLE: disconnected"); }
};
static ClientCB clientCB;

static void onNotify(NimBLERemoteCharacteristic*, uint8_t*, size_t, bool) { notes++; }

static bool findAndConnect() {
  NimBLEScan* sc = NimBLEDevice::getScan();
  sc->setActiveScan(true);
  sc->setInterval(100);
  sc->setWindow(99);
  Serial.println("BLE: scanning...");
  NimBLEScanResults res = sc->start(6, false);
  scans++;

  int best = -1, bestScore = -10000;
  for (int i = 0; i < res.getCount(); i++) {
    NimBLEAdvertisedDevice d = res.getDevice(i);
    String addr = d.getAddress().toString().c_str();
    std::string nm = d.getName();
    int score;
    if (addr.equalsIgnoreCase(TARGET_MAC)) score = 1000;          // our lights, by address
    else if (nm.rfind("IOTB", 0) == 0 || nm.rfind("LEDnet", 0) == 0) score = 0;
    else continue;
    score += d.getRSSI();
    if (score > bestScore) { bestScore = score; best = i; }
  }
  if (best < 0) { sc->clearResults(); seenRssi = 0; setErr("lights not seen in scan (out of range or unpowered?)"); return false; }

  NimBLEAdvertisedDevice d = res.getDevice(best);
  seenRssi = d.getRSSI();
  attempts++;
  bleName = d.getName().c_str();
  bleAddr = d.getAddress().toString().c_str();
  Serial.printf("BLE: connecting to %s (%s) rssi %d\n", bleName.c_str(), bleAddr.c_str(), d.getRSSI());
  bool ok = client->connect(&d, true);
  sc->clearResults();
  if (!ok) {
    int e = client->getLastError();
    setErr("connect failed (code %d%s, signal %d dBm)", e, e == 13 ? " timed out" : "", (int)seenRssi);
    return false;
  }

  NimBLERemoteService* svc = client->getService(SVC_UUID);
  if (!svc) { setErr("connected, but light service ffff missing"); client->disconnect(); return false; }
  NimBLERemoteCharacteristic* w = svc->getCharacteristic(WR_UUID);
  NimBLERemoteCharacteristic* nt = svc->getCharacteristic(NT_UUID);
  if (!w || !nt) { setErr("connected, but characteristics missing"); client->disconnect(); return false; }
  if (nt->canNotify()) nt->subscribe(true, onNotify);  // the controller wants notifications on before commands
  wr = w;
  bleUp = true;
  connects++;
  lastErr[0] = 0;
  Serial.println("BLE: ready");
  return true;
}

static void bleTask(void*) {
  NimBLEDevice::init("");
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);  // max transmit power for range
  client = NimBLEDevice::createClient();
  client->setClientCallbacks(&clientCB, false);
  client->setConnectTimeout(10);

  uint32_t backoff = 1000, lastRssi = 0;
  for (;;) {
    if (!bleUp || !client->isConnected()) {
      bleUp = false; wr = nullptr;
      if (findAndConnect()) backoff = 1000;
      else { vTaskDelay(pdMS_TO_TICKS(backoff)); backoff = min<uint32_t>(backoff * 2, 30000); }
      continue;
    }
    Cmd c;
    if (xQueueReceive(cmdQ, &c, pdMS_TO_TICKS(1000)) == pdTRUE) {
      if (!bleUp || !wr) { xQueueSendToFront(cmdQ, &c, 0); continue; }  // keep it for after reconnect
      uint8_t pkt[8 + sizeof(Cmd::data)];
      seqNo++;
      pkt[0] = 0x00; pkt[1] = seqNo; pkt[2] = 0x80; pkt[3] = 0x00;
      pkt[4] = c.len >> 8; pkt[5] = c.len & 0xFF; pkt[6] = (c.len + 1) & 0xFF; pkt[7] = c.id;
      memcpy(pkt + 8, c.data, c.len);
      bool ok = wr->writeValue(pkt, 8 + c.len, !wr->canWriteNoResponse());
      if (ok) writes++; else Serial.println("BLE: write failed");
      vTaskDelay(pdMS_TO_TICKS(40));  // don't flood the controller
    }
    if (millis() - lastRssi > 10000 && client->isConnected()) { bleRssi = client->getRssi(); lastRssi = millis(); }
  }
}

// ---- Alexa ----------------------------------------------------------------
// "Looks" are the Alexa switches besides Porch Lights: the scenes, then Warm White, then Christmas Colors.
static const int LOOK_WHITE = SCENE_COUNT, LOOK_XMAS = SCENE_COUNT + 1, LOOK_COUNT = SCENE_COUNT + 2;
static EspalexaDevice* lookDevs[LOOK_COUNT] = {};

static void looksOffExcept(int keep) {
  for (int i = 0; i < LOOK_COUNT; i++) if (i != keep && lookDevs[i]) lookDevs[i]->setValue(0);
}

static void onMainLight(EspalexaDevice* d) {
  if (!d->getState()) { cmdPower(false); looksOffExcept(-1); return; }
  lastBri = clampPct(d->getPercent());
  EspalexaDeviceProperty p = d->getLastChangedProperty();
  cmdPower(true);
  if (p == EspalexaDeviceProperty::ct) {
    lastMode = M_WHITE;
    looksOffExcept(-1);
  } else if (p == EspalexaDeviceProperty::hs || p == EspalexaDeviceProperty::xy) {
    uint16_t h; uint8_t s;
    rgbToHs(d->getR(), d->getG(), d->getB(), h, s);
    lastMode = M_COLOR; lastHue = h; lastSat = s;
    looksOffExcept(-1);  // a plain color replaces any scene
  }
  reapply();
}

static void onLook(int idx, uint8_t value) {
  if (value == 0) {
    cmdPower(false);
    looksOffExcept(-1);
    if (mainDev) mainDev->setState(false);
    return;
  }
  lastBri = clampPct((value * 100 + 127) / 255);
  cmdPower(true);
  if (idx == LOOK_WHITE) { lastMode = M_WHITE; cmdWhite(lastBri); }
  else if (idx == LOOK_XMAS) { lastMode = M_XMAS; cmdXmasColors(lastBri); }
  else { lastMode = M_SCENE; lastScene = idx; cmdScene(idx, lastBri); }
  looksOffExcept(idx);  // only the look that's playing shows as on
  if (mainDev) mainDev->setPercent(lastBri);
}

// ---- clock & schedules ----------------------------------------------------
Preferences prefs;
static String tzStr = DEFAULT_TZ;
static float latV = NAN, lonV = NAN;
static int schedCount = 0;
static String schedText = "";
static int32_t lastFired[SCHED_MAX];
static int sunDayKey = -1, sunRise = -1, sunSet = -1;

static bool timeOk() { return time(nullptr) > 1700000000; }

static int utcOffsetMin() {
  time_t now = time(nullptr);
  struct tm lt, gt;
  localtime_r(&now, &lt); gmtime_r(&now, &gt);
  int d = (lt.tm_year - gt.tm_year) * 400 + (lt.tm_yday - gt.tm_yday);  // -1, 0 or +1 day
  if (d > 1) d = -1; else if (d < -1) d = 1;
  return d * 1440 + (lt.tm_hour - gt.tm_hour) * 60 + (lt.tm_min - gt.tm_min);
}

static void refreshSun(const struct tm& lt) {
  int key = lt.tm_year * 400 + lt.tm_yday;
  if (key == sunDayKey) return;
  sunDayKey = key;
  if (isnan(latV) || isnan(lonV)) { sunRise = sunSet = -1; return; }
  int off = utcOffsetMin();
  sunRise = sunMinutes(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, latV, lonV, true, off);
  sunSet = sunMinutes(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, latV, lonV, false, off);
}

static void applyTz() { setenv("TZ", tzStr.c_str(), 1); tzset(); sunDayKey = -1; }

// Calls fn(index, sched) for each line of text. Returns the count, or -(line number) if a line is bad.
// Only one schedule is ever held in memory at a time.
template <typename F>
static int schedForEach(const String& text, F fn) {
  int idx = 0, lineNo = 0, start = 0, len = text.length();
  Sched* s = (Sched*)malloc(sizeof(Sched));
  if (!s) return -1;
  while (start < len) {
    int e = text.indexOf('\n', start);
    if (e < 0) e = len;
    lineNo++;
    String line = text.substring(start, e);
    line.trim();
    start = e + 1;
    if (line.length() == 0) continue;
    if (idx >= SCHED_MAX || !schedParse(line.c_str(), *s) ||
        schedEachCmd(s->cmds, [](uint8_t, const uint8_t*, int) {}) < 0) { free(s); return -lineNo; }
    fn(idx, *s);
    idx++;
  }
  free(s);
  return idx;
}

static void runSched(int i) {
  schedForEach(schedText, [i](int idx, const Sched& s) {
    if (idx != i) return;
    Serial.printf("Schedule: %s\n", s.label);
    schedEachCmd(s.cmds, [](uint8_t id, const uint8_t* d, int n) { enqueue(d, n, id); });
  });
}

static bool loadSchedText(const String& text, int* bad) {
  int n = schedForEach(text, [](int, const Sched&) {});
  if (n < 0) { if (bad) *bad = -n; return false; }
  schedCount = n;
  schedText = text;
  for (int i = 0; i < SCHED_MAX; i++) lastFired[i] = -1;
  return true;
}

static void loadSettings() {
  prefs.begin("porch", true);
  tzStr = prefs.getString("tz", DEFAULT_TZ);
  latV = prefs.getFloat("lat", NAN);
  lonV = prefs.getFloat("lon", NAN);
  size_t len = prefs.getBytesLength("sched");
  if (len > 0 && len < 16000) {
    char* buf = (char*)malloc(len + 1);
    if (buf) {
      prefs.getBytes("sched", buf, len); buf[len] = 0;
      int bad = 0;
      if (!loadSchedText(String(buf), &bad)) Serial.printf("Saved schedules invalid at line %d\n", bad);
      free(buf);
    }
  }
  prefs.end();
}

static void schedTick() {
  static uint32_t lastCheck = 0;
  static int lastMinuteKey = -1;
  if (millis() - lastCheck < 1000) return;
  lastCheck = millis();
  if (!timeOk()) return;
  time_t now = time(nullptr);
  struct tm lt; localtime_r(&now, &lt);
  int minuteNow = lt.tm_hour * 60 + lt.tm_min;
  int minuteKey = (lt.tm_yday * 1440) + minuteNow;
  if (minuteKey == lastMinuteKey) return;
  lastMinuteKey = minuteKey;
  refreshSun(lt);
  int dayKey = lt.tm_year * 400 + lt.tm_yday;
  int wday = lt.tm_wday;
  schedForEach(schedText, [&](int i, const Sched& s) {
    if (!s.en || !(s.days & (1 << wday))) return;
    if (schedTarget(s, sunRise, sunSet) != minuteNow) return;
    if (lastFired[i] == dayKey) return;
    lastFired[i] = dayKey;
    Serial.printf("Schedule: %s\n", s.label);
    schedEachCmd(s.cmds, [](uint8_t id, const uint8_t* d, int n) { enqueue(d, n, id); });
  });
}

static String hhmm(int m) {
  if (m < 0) return "";
  char b[8]; snprintf(b, sizeof(b), "%02d:%02d", m / 60, m % 60); return String(b);
}

static String jsonEsc(const String& s) {
  String o; o.reserve(s.length() + 4);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if ((uint8_t)c < 0x20) o += ' ';
    else o += c;
  }
  return o;
}

static void handleClock() {
  String js = "{\"synced\":";
  js += timeOk() ? "true" : "false";
  if (timeOk()) {
    time_t now = time(nullptr);
    struct tm lt; localtime_r(&now, &lt);
    refreshSun(lt);
    char b[40]; strftime(b, sizeof(b), "%a %b %d, %I:%M %p", &lt);
    js += ",\"now\":\""; js += b; js += "\"";
    js += ",\"wday\":"; js += lt.tm_wday;
    js += ",\"sunrise\":\""; js += hhmm(sunRise); js += "\"";
    js += ",\"sunset\":\""; js += hhmm(sunSet); js += "\"";
  }
  js += ",\"tz\":\""; js += jsonEsc(tzStr); js += "\"";
  js += ",\"hasLocation\":"; js += (isnan(latV) || isnan(lonV)) ? "false" : "true";
  if (!isnan(latV) && !isnan(lonV)) { js += ",\"lat\":"; js += String(latV, 4); js += ",\"lon\":"; js += String(lonV, 4); }
  js += "}";
  server.send(200, "application/json", js);
}

static void handleLocation() {
  if (server.hasArg("lat") && server.hasArg("lon")) {
    float la = server.arg("lat").toFloat(), lo = server.arg("lon").toFloat();
    if (la < -90 || la > 90 || lo < -180 || lo > 180) { server.send(400, "text/plain", "bad location"); return; }
    latV = la; lonV = lo;
    prefs.begin("porch", false); prefs.putFloat("lat", latV); prefs.putFloat("lon", lonV); prefs.end();
  }
  if (server.hasArg("tz")) {
    String z = server.arg("tz");
    if (z.length() < 3 || z.length() > 60) { server.send(400, "text/plain", "bad tz"); return; }
    tzStr = z; prefs.begin("porch", false); prefs.putString("tz", tzStr); prefs.end(); applyTz();
  }
  sunDayKey = -1;
  handleClock();
}

static void handleGetSchedules() { server.send(200, "text/plain", schedText); }

static void handleSetSchedules() {
  String body = server.arg("plain");
  if (body.length() > 15000) { server.send(400, "text/plain", "too large"); return; }
  int bad = 0;
  if (!loadSchedText(body, &bad)) { server.send(400, "text/plain", "invalid schedule on line " + String(bad)); return; }
  prefs.begin("porch", false);
  if (body.length() == 0) prefs.remove("sched"); else prefs.putBytes("sched", body.c_str(), body.length());
  prefs.end();
  server.send(200, "text/plain", "saved " + String(schedCount));
}

static void handleRunSchedule() {
  int i = server.arg("i").toInt();
  if (i < 0 || i >= schedCount) { server.send(400, "text/plain", "no such schedule"); return; }
  runSched(i);
  server.send(200, "text/plain", "ok");
}

// ---- updates over Wi-Fi ----------------------------------------------------
static volatile bool otaRequested = false;
static String otaResult = "";

static void doOta() {
  Serial.println("OTA: starting");
  otaResult = "updating";
  if (bleTaskHandle) vTaskSuspend(bleTaskHandle);  // free the radio and memory for the download
  if (client && client->isConnected()) client->disconnect();
  bleUp = false;
  delay(500);
  WiFiClientSecure tls;
  tls.setInsecure();
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(true);
  t_httpUpdate_return r = httpUpdate.update(tls, OTA_URL);
  if (r == HTTP_UPDATE_FAILED) otaResult = "update failed: " + httpUpdate.getLastErrorString();
  else if (r == HTTP_UPDATE_NO_UPDATES) otaResult = "no update available";
  Serial.println("OTA: " + otaResult);
  if (bleTaskHandle) vTaskResume(bleTaskHandle);
}

static String otherAppInfo() {  // the version in the other slot, if any
  const esp_partition_t* other = esp_ota_get_next_update_partition(NULL);
  esp_app_desc_t d;
  if (!other || esp_ota_get_partition_description(other, &d) != ESP_OK) return "";
  return "available";  // build dates in the descriptor are the core library's, so don't show them
}

// ---- web ------------------------------------------------------------------
static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static void handleSend() {
  String hx = server.arg("hex");
  uint8_t id = (uint8_t)server.arg("id").toInt();
  if (id != 0x0A && id != 0x0B) id = 0x0B;
  uint8_t buf[sizeof(Cmd::data)];
  size_t n = 0;
  for (size_t i = 0; i + 1 < hx.length() && n < sizeof(buf); i += 2) {
    int a = hexVal(hx[i]), b = hexVal(hx[i + 1]);
    if (a < 0 || b < 0) { server.send(400, "text/plain", "bad hex"); return; }
    buf[n++] = (a << 4) | b;
  }
  if (!n) { server.send(400, "text/plain", "empty"); return; }
  bool ok = enqueue(buf, n, id);
  server.send(ok ? 200 : 503, "text/plain", ok ? "ok" : "queue full");
}

static void handleStatus() {
  char js[900];
  snprintf(js, sizeof(js),
           "{\"ble\":%s,\"name\":\"%s\",\"addr\":\"%s\",\"rssi\":%d,\"seen_rssi\":%d,\"wifi_rssi\":%d,\"ip\":\"%s\",\"writes\":%u,\"notes\":%u,\"connects\":%u,\"attempts\":%u,\"scans\":%u,\"last_error\":\"%s\",\"ota\":\"%s\",\"build\":\"%s\",\"prev\":\"%s\",\"heap\":%u,\"min_heap\":%u,\"uptime\":%lu}",
           bleUp ? "true" : "false", bleName.c_str(), bleAddr.c_str(), bleUp ? bleRssi : 0, (int)seenRssi, WiFi.RSSI(),
           WiFi.localIP().toString().c_str(), writes, notes, connects, attempts, scans, lastErr, otaResult.c_str(), FW_BUILD, otherAppInfo().c_str(),
           (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(), millis() / 1000);
  server.send(200, "application/json", js);
}

static void handleIndex() {
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html", (const char*)PAGE_GZ, PAGE_GZ_LEN);
}

// ---- setup / loop -----------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\nPorch Lights relay starting");
  cmdQ = xQueueCreate(16, sizeof(Cmd));
  loadSettings();

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFiManager wm;
  wm.setConfigPortalTimeout(600);
  wm.setConnectTimeout(30);
  if (!wm.autoConnect("PorchLights-Setup")) {
    Serial.println("Wi-Fi setup timed out, restarting");
    ESP.restart();
  }
  WiFi.setSleep(true);  // required on ESP32 when Wi-Fi and Bluetooth run together
  Serial.print("Wi-Fi: "); Serial.println(WiFi.localIP());
  configTzTime(tzStr.c_str(), "pool.ntp.org", "time.google.com", "time.nist.gov");
  MDNS.begin(HOSTNAME);
  MDNS.addService("http", "tcp", 80);

  xTaskCreatePinnedToCore(bleTask, "ble", 8192, nullptr, 1, &bleTaskHandle, 0);

  server.on("/", HTTP_GET, handleIndex);
  server.on("/api/send", HTTP_POST, handleSend);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/clock", HTTP_GET, handleClock);
  server.on("/api/location", HTTP_POST, handleLocation);
  server.on("/api/schedules", HTTP_GET, handleGetSchedules);
  server.on("/api/schedules", HTTP_POST, handleSetSchedules);
  server.on("/api/schedules/run", HTTP_POST, handleRunSchedule);
  server.on("/api/update", HTTP_POST, []() {
    otaRequested = true;
    server.send(200, "text/plain", "Updating. The relay will download the new version and restart in about a minute.");
  });
  server.on("/api/rollback", HTTP_POST, []() {
    const esp_partition_t* other = esp_ota_get_next_update_partition(NULL);
    esp_app_desc_t d;
    if (!other || esp_ota_get_partition_description(other, &d) != ESP_OK) { server.send(400, "text/plain", "No previous version stored on the relay"); return; }
    if (esp_ota_set_boot_partition(other) != ESP_OK) { server.send(500, "text/plain", "Could not switch versions"); return; }
    server.send(200, "text/plain", "Switching back to the previous version and restarting");
    delay(500);
    ESP.restart();
  });
  server.on("/api/reset-wifi", HTTP_POST, []() {
    server.send(200, "text/plain", "Wi-Fi settings cleared, restarting into setup mode");
    delay(500);
    WiFiManager wm2; wm2.resetSettings();
    ESP.restart();
  });
  server.onNotFound([]() {
    if (!espalexa.handleAlexaApiCall(server.uri(), server.arg(0))) server.send(404, "text/plain", "Not found");
  });

  mainDev = new EspalexaDevice("Porch Lights", onMainLight, EspalexaDeviceType::extendedcolor, 255);
  espalexa.addDevice(mainDev);
  for (int i = 0; i < LOOK_COUNT; i++) {
    const char* name = i < SCENE_COUNT ? SCENES[i].name : (i == LOOK_WHITE ? "Warm White Lights" : "Christmas Colors");
    lookDevs[i] = new EspalexaDevice(name, [i](uint8_t v) { onLook(i, v); }, 0);
    espalexa.addDevice(lookDevs[i]);
  }
  espalexa.begin(&server);
  Serial.println("Ready: http://porchlights.local/");
}

void loop() {
  espalexa.loop();  // also services the web server
  schedTick();
  if (otaRequested) { otaRequested = false; doOta(); }
  static uint32_t lastWifi = 0;
  if (WiFi.status() != WL_CONNECTED && millis() - lastWifi > 30000) {
    lastWifi = millis();
    Serial.println("Wi-Fi lost, reconnecting");
    WiFi.reconnect();
  }
  delay(1);
}
