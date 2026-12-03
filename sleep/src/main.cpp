// GSBC CrossFirmware: sleep firmware.
//
// Every power-up boots this. It lights the LEDs from WLED's own saved settings (outputs, boot
// preset, brightness, gamma, current limit), then joins WiFi and asks GitHub what to do:
//   - mode "wled": hand over to WLED (in the other OTA slot) until the next reset
//   - otherwise:   deep-sleep forever with the data line held low; the LEDs keep their colour
// On the way it installs newer releases: WLED into the other slot, or itself (see update()).
// Nothing is written to WLED's filesystem: this firmware only reads it.

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <Adafruit_NeoPixel.h>
#include <esp_ota_ops.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <vector>

// Set by CI from the release tag (e.g. "1.0.3"); empty for local builds, which never replace
// themselves (they still install WLED).
#ifndef FW_VERSION
#define FW_VERSION ""
#endif

static const char *REPO = "Asherslab/GSBC.CrossFirmware";
static const uint32_t WIFI_TIMEOUT_MS = 15000;
static const uint32_t FALLBACK_COLOUR = 0xFFA03C;  // warm white, if WLED has no usable boot preset
static const uint8_t FALLBACK_BRI = 128;
static const uint32_t MA_FOR_ESP = 120;            // WLED's allowance for the ESP32 in its limiter

// ---------- WLED settings ----------

struct Output {
  int pin = -1;
  uint16_t start = 0, len = 0, skip = 0;
  uint8_t type = 22, order = 0, ledma = 55;
  uint16_t maxpwr = 0;
  bool rev = false, white = false;
  Adafruit_NeoPixel *np = nullptr;
};

struct Settings {
  std::vector<Output> outs;
  uint16_t total = 0;
  uint16_t maxpwr = 0;      // global current limit, mA (0: per-output limits)
  bool gammaCol = true, gammaBri = false;
  float gammaVal = 2.2f;
  bool on = true;
  uint8_t bri = FALLBACK_BRI;
  JsonDocument preset;      // the boot preset, if any
  String ssid, psk, hostname;
  IPAddress ip, gw, sn;
  int txpwr = -1;
};

static Settings S;

static bool readJson(const char *path, JsonDocument &doc, JsonDocument *filter = nullptr) {
  File f = LittleFS.open(path, "r");
  if (!f) { Serial.printf("fs: no %s\n", path); return false; }
  DeserializationError e = filter ? deserializeJson(doc, f, DeserializationOption::Filter(*filter))
                                  : deserializeJson(doc, f);
  f.close();
  if (e) { Serial.printf("fs: %s: %s\n", path, e.c_str()); return false; }
  return true;
}

static IPAddress ipFrom(JsonVariant a) {
  if (!a.is<JsonArray>() || a.size() != 4) return IPAddress(0, 0, 0, 0);
  return IPAddress(a[0] | 0, a[1] | 0, a[2] | 0, a[3] | 0);
}

static bool isWhiteType(uint8_t t) { return t == 29 || t == 30 || t == 31; }  // UCS8904, SK6812 RGBW, TM1814

static void loadSettings() {
  if (!LittleFS.begin(false)) {  // never format: it is WLED's filesystem
    Serial.println("fs: mount failed, using defaults");
    return;
  }
  JsonDocument cfg;
  if (readJson("/cfg.json", cfg)) {
    JsonObject led = cfg["hw"]["led"];
    S.total = led["total"] | 0;
    S.maxpwr = led["maxpwr"] | 0;
    for (JsonObject in : led["ins"].as<JsonArray>()) {
      uint8_t type = in["type"] | 22;
      if (type < 16 || type > 39) { Serial.printf("led: type %u not supported, skipped\n", type); continue; }
      Output o;
      o.pin = in["pin"][0] | -1;
      o.start = in["start"] | 0;
      o.len = in["len"] | 0;
      o.skip = in["skip"] | 0;
      o.type = type;
      o.order = (in["order"] | 0) & 0x0F;
      o.rev = in["rev"] | false;
      o.ledma = in["ledma"] | 55;
      o.maxpwr = in["maxpwr"] | 0;
      o.white = isWhiteType(type);
      if (o.pin < 0 || !o.len) continue;
      S.outs.push_back(o);
      uint16_t end = o.start + o.len;
      if (end > S.total) S.total = end;
    }
    JsonObject gc = cfg["light"]["gc"];
    S.gammaBri = (gc["bri"] | 1.0f) != 1.0f;
    S.gammaCol = (gc["col"] | 2.2f) != 1.0f;
    S.gammaVal = gc["val"] | 2.2f;
    if (S.gammaVal <= 1.0f || S.gammaVal > 3.0f) S.gammaBri = S.gammaCol = false;

    JsonObject def = cfg["def"];
    S.on = def["on"] | true;
    S.bri = def["bri"] | FALLBACK_BRI;
    int ps = def["ps"] | 0;

    JsonObject nw = cfg["nw"]["ins"][0];
    S.ssid = nw["ssid"] | "";
    S.ip = ipFrom(nw["ip"]);
    S.gw = ipFrom(nw["gw"]);
    S.sn = ipFrom(nw["sn"]);
    S.hostname = cfg["id"]["mdns"] | "wled";
    S.txpwr = cfg["wifi"]["txpwr"] | -1;

    if (ps > 0) {
      JsonDocument filter;
      filter[String(ps)] = true;
      JsonDocument all;
      if (readJson("/presets.json", all, &filter) && all[String(ps)].is<JsonObject>()) {
        S.preset.set(all[String(ps)]);
        Serial.printf("preset: %d (%s)\n", ps, S.preset["n"] | "");
      } else {
        Serial.printf("preset: %d not found, warm white\n", ps);
      }
    }
  }
  JsonDocument wsec;
  if (readJson("/wsec.json", wsec)) S.psk = wsec["nw"]["ins"][0]["psk"] | "";
  LittleFS.end();
}

// ---------- LEDs ----------
// Same order of operations as WLED 16: segment opacity (inverse-gamma'd when colour gamma is on),
// then colour gamma, then global brightness (gamma'd if brightness gamma is on), then the
// current limiter.

static uint8_t gammaT[256], gammaInvT[256];

static void buildGamma() {
  for (int i = 0; i < 256; i++) {
    gammaT[i] = i ? (uint8_t)(powf(i / 255.0f, S.gammaVal) * 255.0f + 0.5f) : 0;
    gammaInvT[i] = i ? (uint8_t)(powf((i - 0.5f) / 255.0f, 1.0f / S.gammaVal) * 255.0f + 0.5f) : 0;
  }
}

static uint32_t colourFrom(JsonVariant c, bool &ok) {
  ok = true;
  if (c.is<JsonArray>() && c.size() >= 3)
    return ((uint32_t)(c[3] | 0) << 24) | ((uint32_t)(c[0] | 0) << 16) | ((uint32_t)(c[1] | 0) << 8) | (uint32_t)(c[2] | 0);
  if (c.is<const char *>()) {  // "RRGGBB" or "WWRRGGBB"
    String s = c.as<const char *>();
    if (s.length() == 6 || s.length() == 8) return strtoul(s.c_str(), nullptr, 16);
  }
  ok = false;
  return 0;
}

static uint8_t scale8(uint8_t v, uint8_t s) { return (uint16_t)v * s / 255; }

// Fills frame (one 0xWWRRGGBB per LED, by WLED's logical index) from the boot preset.
static void render(std::vector<uint32_t> &frame, uint8_t &bri) {
  bool on = S.on;
  bri = S.bri;
  frame.assign(S.total, 0);
  JsonObject p = S.preset.as<JsonObject>();
  bool drew = false;
  if (!p.isNull()) {
    on = p["on"] | on;
    bri = p["bri"] | bri;
    int idx = 0;
    for (JsonObject seg : p["seg"].as<JsonArray>()) {
      idx++;
      if (seg["stop"].is<int>() && (seg["stop"] | 0) == 0 && !seg["start"].is<int>()) continue;  // unused slot
      if (!(seg["on"] | true)) { drew = true; continue; }
      int start = seg["start"] | 0, stop = seg["stop"] | (int)S.total;
      int grp = max(1, (int)(seg["grp"] | 1)), spc = max(0, (int)(seg["spc"] | 0));
      uint8_t op = seg["bri"] | 255;
      if (S.gammaCol) op = gammaInvT[op];
      bool ok;
      uint32_t c = colourFrom(seg["col"][0], ok);
      if (!ok) continue;
      if ((seg["fx"] | 0) != 0) Serial.printf("seg %d: effect %d not supported, showing its colour\n", idx - 1, (int)(seg["fx"] | 0));
      uint8_t w = c >> 24, r = c >> 16, g = c >> 8, b = c;
      w = scale8(w, op); r = scale8(r, op); g = scale8(g, op); b = scale8(b, op);
      if (S.gammaCol) { w = gammaT[w]; r = gammaT[r]; g = gammaT[g]; b = gammaT[b]; }
      uint32_t px = ((uint32_t)w << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
      for (int i = max(0, start); i < min(stop, (int)S.total); i++)
        if ((i - start) % (grp + spc) < grp) frame[i] = px;
      drew = true;
    }
  }
  if (!drew) {  // no usable preset: the whole strip in warm white
    uint32_t c = FALLBACK_COLOUR;
    uint8_t r = c >> 16, g = c >> 8, b = c;
    if (S.gammaCol) { r = gammaT[r]; g = gammaT[g]; b = gammaT[b]; }
    frame.assign(S.total, ((uint32_t)r << 16) | ((uint32_t)g << 8) | b);
  }
  if (!on) bri = 0;
  if (S.gammaBri) bri = gammaT[bri];
}

static neoPixelType npType(const Output &o) {
  static const neoPixelType rgb[] = {NEO_GRB, NEO_RGB, NEO_BRG, NEO_RBG, NEO_BGR, NEO_GBR};
  static const neoPixelType rgbw[] = {NEO_GRBW, NEO_RGBW, NEO_BRGW, NEO_RBGW, NEO_BGRW, NEO_GBRW};
  uint8_t ord = o.order <= 5 ? o.order : 0;
  return (o.white ? rgbw[ord] : rgb[ord]) + (o.type == 24 ? NEO_KHZ400 : NEO_KHZ800);
}

static void showLeds() {
  if (S.outs.empty()) {  // no WLED config: assume the board this was made for
    Output o;
    o.pin = 2; o.len = 64; o.order = 1; o.ledma = 55;
    S.outs.push_back(o);
    S.total = 64;
    Serial.println("led: no WLED outputs, using GPIO2 x64 RGB");
  }
  std::vector<uint32_t> frame;
  uint8_t bri;
  render(frame, bri);

  // Scale every output by the global brightness, and sum what WLED's limiter would estimate.
  std::vector<std::vector<uint32_t>> px(S.outs.size());
  std::vector<uint32_t> mA(S.outs.size());
  uint32_t mASum = 0, ledSum = 0;
  for (size_t n = 0; n < S.outs.size(); n++) {
    Output &o = S.outs[n];
    uint64_t sum = 0;
    px[n].resize(o.len);
    for (uint16_t i = 0; i < o.len; i++) {
      uint32_t c = (o.start + i < frame.size()) ? frame[o.start + i] : 0;
      uint8_t w = scale8(c >> 24, bri), r = scale8(c >> 16, bri), g = scale8(c >> 8, bri), b = scale8(c, bri);
      if (!o.white) w = 0;
      sum += r + g + b + w;
      px[n][i] = ((uint32_t)w << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    }
    uint32_t perLed = o.ledma, units = o.white ? 4 * 255 : 3 * 255;
    if (o.ledma == 255) { sum *= 3; perLed = 12; }  // WLED's WS2815 model
    mA[n] = sum * perLed / units + o.len;
    mASum += mA[n];
    ledSum += o.len;
  }
  std::vector<uint8_t> limit(S.outs.size(), 255);
  if (S.maxpwr > 0) {
    uint32_t budget = S.maxpwr > MA_FOR_ESP ? S.maxpwr - MA_FOR_ESP : 1;
    uint8_t lb = 255;
    if (budget <= ledSum) lb = 1;
    else if (mASum > budget) lb = budget * 255 / mASum + 1;
    for (size_t n = 0; n < S.outs.size(); n++) if (S.outs[n].ledma > 0) limit[n] = lb;
  } else {
    for (size_t n = 0; n < S.outs.size(); n++) {
      const Output &o = S.outs[n];
      if (!o.maxpwr || !o.ledma) continue;
      if (o.maxpwr <= o.len) limit[n] = 1;
      else if (mA[n] > o.maxpwr) limit[n] = (uint32_t)o.maxpwr * 255 / mA[n] + 1;
    }
  }
  Serial.printf("led: bri %u, est %u mA, limit %u\n", bri, mASum, limit.empty() ? 255 : limit[0]);

  for (size_t n = 0; n < S.outs.size(); n++) {
    Output &o = S.outs[n];
    if (!o.np) {
      o.np = new Adafruit_NeoPixel(o.skip + o.len, o.pin, npType(o));
      o.np->begin();
    }
    o.np->clear();
    for (uint16_t i = 0; i < o.len; i++) {
      uint32_t c = px[n][i];
      uint8_t l = limit[n];
      uint16_t at = o.skip + (o.rev ? o.len - 1 - i : i);
      o.np->setPixelColor(at, scale8(c >> 16, l), scale8(c >> 8, l), scale8(c, l), scale8(c >> 24, l));
    }
    o.np->show();
    Serial.printf("led: GPIO%d x%u sent\n", o.pin, o.len);
  }
}

// ---------- OTA slots ----------

static const esp_partition_t *otherSlot() { return esp_ota_get_next_update_partition(nullptr); }

static Preferences prefs;  // namespace "xfw": wledv = release WLED was installed from; ret = slot WLED returns to

static String installedWled() {
  prefs.begin("xfw", true);
  String v = prefs.getString("wledv", "");
  prefs.end();
  esp_app_desc_t d;
  if (v.length() && esp_ota_get_partition_description(otherSlot(), &d) != ESP_OK) v = "";  // slot was overwritten
  return v;
}

static void setInstalledWled(const String &v) {
  prefs.begin("xfw", false);
  prefs.putString("wledv", v);
  prefs.end();
}

static void startWled() {
  const esp_partition_t *run = esp_ota_get_running_partition(), *wled = otherSlot();
  prefs.begin("xfw", false);
  prefs.putString("ret", run->label);  // WLED's xfw_return usermod sends the next boot back here
  prefs.end();
  if (esp_ota_set_boot_partition(wled) != ESP_OK) { Serial.println("wled: could not select its slot"); return; }
  Serial.printf("wled: starting (%s), back to %s on the next reset\n", wled->label, run->label);
  Serial.flush();
  esp_restart();
}

// ---------- GitHub ----------

static long versionNumber(const char *v) {
  if (*v == 'v') v++;
  int a = 0, b = 0, c = 0;
  if (sscanf(v, "%d.%d.%d", &a, &b, &c) < 1) return 0;
  return a * 1000000L + b * 1000L + c;
}

static int getJson(const String &url, JsonDocument &doc, const char *accept, JsonDocument *filter = nullptr) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);
  if (!http.begin(client, url)) return -1;
  http.addHeader("Accept", accept);
  http.setUserAgent("GSBC.CrossFirmware");
  int code = http.GET();
  if (code == 200) {
    String body = http.getString();
    DeserializationError e = filter ? deserializeJson(doc, body, DeserializationOption::Filter(*filter))
                                    : deserializeJson(doc, body);
    if (e) { Serial.printf("github: %s: %s\n", url.c_str(), e.c_str()); code = -2; }
  }
  http.end();
  return code;
}

// mode.json on main: {"mode": "sleep", "devices": {"<mac>": "wled"}}. Anything unreadable: sleep.
static String fetchMode() {
  JsonDocument doc;
  int code = getJson(String("https://api.github.com/repos/") + REPO + "/contents/mode.json?ref=main", doc,
                     "application/vnd.github.raw+json");
  if (code != 200) { Serial.printf("mode: HTTP %d, sleeping\n", code); return "sleep"; }
  String mac = WiFi.macAddress();
  mac.replace(":", "");
  mac.toLowerCase();
  String m = doc["devices"][mac] | (doc["mode"] | "sleep");
  Serial.printf("mode: %s (device %s)\n", m.c_str(), mac.c_str());
  return m;
}

static bool flash(const String &url, bool keepBoot) {
  WiFiClientSecure dl;
  dl.setInsecure();
  httpUpdate.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);  // GitHub redirects to its CDN
  httpUpdate.rebootOnUpdate(false);
  const esp_partition_t *run = esp_ota_get_running_partition();
  t_httpUpdate_return r = httpUpdate.update(dl, url);
  if (r != HTTP_UPDATE_OK) {
    Serial.printf("update: failed (%d) %s\n", r, httpUpdate.getLastErrorString().c_str());
    return false;
  }
  if (keepBoot) esp_ota_set_boot_partition(run);  // installed into the other slot, but keep booting this one
  return true;
}

// Both firmwares live in the two OTA slots, so there is never a free slot. A newer sleep
// firmware is installed over WLED and booted; it then reinstalls WLED into the slot it came from.
static void update() {
  JsonDocument filter;
  filter["tag_name"] = true;
  filter["assets"][0]["name"] = true;
  filter["assets"][0]["browser_download_url"] = true;
  JsonDocument rel;
  int code = getJson(String("https://api.github.com/repos/") + REPO + "/releases/latest", rel,
                     "application/vnd.github+json", &filter);
  if (code != 200) { Serial.printf("update: check HTTP %d\n", code); return; }
  String tag = rel["tag_name"] | "", sleepUrl, wledUrl;
  for (JsonObject a : rel["assets"].as<JsonArray>()) {
    String n = a["name"] | "";
    if (n == "sleep.bin") sleepUrl = a["browser_download_url"] | "";
    if (n == "wled.bin") wledUrl = a["browser_download_url"] | "";
  }
  String wledv = installedWled();
  Serial.printf("update: latest %s, sleep %s, wled %s\n", tag.c_str(), *FW_VERSION ? FW_VERSION : "local build",
                wledv.length() ? wledv.c_str() : "none");

  if (*FW_VERSION && sleepUrl.length() && versionNumber(tag.c_str()) > versionNumber(FW_VERSION)) {
    Serial.printf("update: installing sleep %s over WLED\n", tag.c_str());
    setInstalledWled("");
    if (flash(sleepUrl, false)) { Serial.flush(); esp_restart(); }
    return;
  }
  if (wledUrl.length() && wledv != tag) {
    Serial.printf("update: installing WLED from %s\n", tag.c_str());
    if (flash(wledUrl, true)) setInstalledWled(tag);
  }
}

// ---------- WiFi and sleep ----------

static bool connectWifi() {
  if (!S.ssid.length()) { Serial.println("wifi: no SSID in WLED's settings"); return false; }
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(S.hostname.c_str());
  if (S.ip != IPAddress(0, 0, 0, 0)) WiFi.config(S.ip, S.gw, S.sn, S.gw);
  WiFi.begin(S.ssid.c_str(), S.psk.c_str());
  if (S.txpwr > 0) WiFi.setTxPower((wifi_power_t)S.txpwr);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_TIMEOUT_MS) delay(50);
  if (WiFi.status() != WL_CONNECTED) { Serial.printf("wifi: %s not reached\n", S.ssid.c_str()); return false; }
  Serial.printf("wifi: %s, %s, %d dBm, %lu ms\n", S.ssid.c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                millis() - t0);
  return true;
}

[[noreturn]] static void sleepForever() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  showLeds();  // again, in case the LED supply came up after the first frame
  delay(5);
  for (const Output &o : S.outs) {  // hold every data line low, so the LEDs keep their colour
    pinMode(o.pin, OUTPUT);
    digitalWrite(o.pin, LOW);
    gpio_hold_en((gpio_num_t)o.pin);
  }
  gpio_deep_sleep_hold_en();
  Serial.println("sleep: until the next power cycle");
  Serial.flush();
  esp_deep_sleep_start();  // no wake source: only a reset or power cycle ends it
  for (;;) {}
}

void setup() {
  gpio_deep_sleep_hold_dis();
  Serial.begin(115200);
  delay(300);  // let USB CDC attach so the log is readable
  const esp_partition_t *run = esp_ota_get_running_partition();
  Serial.printf("\nGSBC CrossFirmware sleep %s, slot %s\n", *FW_VERSION ? FW_VERSION : "(local build)", run->label);
  esp_ota_mark_app_valid_cancel_rollback();

  loadSettings();
  buildGamma();
  showLeds();

  if (connectWifi()) {
    update();
    if (fetchMode() == "wled") {
      if (installedWled().length()) startWled();
      else Serial.println("wled: not installed yet, staying asleep");
    }
  }
  sleepForever();
}

void loop() {}
