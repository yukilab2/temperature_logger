// TMP118 (TI) on Core2 Port A: SDA = G32, SCL = G33. Pull-ups to 3.3 V are on the sensor side.
// Temp_Result is register 0x00, 16-bit two's complement, 1/128 degC per LSB (datasheet SNIS237A 7.3.1).
// An ENV III unit (SHT30, temperature and humidity) may share the bus, alone or with the TMP118. With both, the
// reading is the lower of the two: a chick on a sensor reads high, never low.
// BtnA: graph axis 20-40 <-> 0-50 degC. BtnB: digital -> 30 min -> 12 h -> 48 h graph -> digital. Min/max are cleared only from the web page (POST /api/clear), never by a touch on the device. Serial "T2026-12-14 15:30:00" sets the RTC.
// Every minute one row goes to /LOG/YYYYMMDD.CSV (or /LOG/NOTIME.CSV while the clock is not set).
// With Wi-Fi set over serial (SSID, PASS), http://mtemp.local/ shows a graph page, /api returns the reading as JSON
// and /log/ serves the log files. POST /api/note?text=...[&time=YYYY-MM-DD HH:MM] appends a one-line note ("covered the box")
// to /LOG/NOTES.CSV as "YYYY-MM-DD HH:MM,text", no header; the graph page marks it on the time axis.
// With a server set over serial (PURL https://host/m/push, PKEY key), each minute's log row, plus 1 or 0 for USB power,
// is also POSTed there over HTTPS (server/mtemp_server.py). "PUSH" shows the URL and the last result.
// Heater: a bulb through an SSR on G27 (Core2) or G7 (CoreS3), time-proportional PI on the reading. The bulb is off
// while the reading is missing or at the limit (comfort band top + 3). A 10 kOhm pull-down keeps it off while the pin floats in a reset.
// The integral is saved to flash every 10 min, so a restart resumes near the needed duty instead of from 0.
// Mode (saved): auto runs the PI; on holds the bulb on, still off at the limit; off holds it off. In on and off the
// integral waits, so auto resumes without a dip.
// A bulb at 95 % or more (or 5 % or less) for 20 min in a row turns the bulb text orange: the controller has no room left.
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <SD.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_task_wdt.h>
#include <uri/UriBraces.h>

#include "graph_html.h"
#include "isrg_roots.h"
#include <Wire.h>
#include <math.h>

static const uint16_t CFG = 0x0048;       // 1 Hz, 8x averaging (Configuration register 0x01, SNIS237A 8.1.2)
static const uint16_t CFG_MASK = 0x00CC;  // Conversion_Rate and AVG bits

static uint8_t addr;
static float tmin = 1e9, tmax = -1e9;
static uint32_t since;
static int view;  // 0 = digital, 1.. = SCALES[view - 1]

struct Axis {
  float lo, hi;  // degC
  int step;      // between labelled grid lines
};
static const Axis AXES[] = {{20, 40, 5}, {0, 50, 10}};
static int axis;  // index into AXES; 20-40 after boot
static bool sd_ok;
static const char* sd_msg = "SD --";
static uint32_t graph_drawn;  // 0 = redraw the graph now
static float last_t = NAN;            // latest reading, for the HTTP API
static float last_a = NAN, last_b = NAN, last_rh = NAN;  // TMP118, SHT30 and its humidity (%), each NAN when absent
static bool on_usb = true;            // false: running on the battery until it is empty
static int glitches;                  // readings the median of three replaced by more than 0.5 degC, since boot
static const char* last_err = "starting";
static WebServer web(80);

// Saved in flash (namespace "heat") and changed from the web page, POST /api/heat or the serial HEAT command.
// One comfort band [lo, hi] is drawn on the graphs and sets the bulb: target at its middle, off at hi + 3.
struct HeatCfg {
  float lo = 28, hi = 31;  // comfort band, degC. Chicks by default (adults 25-30), so a fresh device errs warm
  float pb = 3;       // proportional band, degC: the P term alone gives 100 % at sp - pb
  float ti = 10;      // integral time, minutes
  float period = 20;  // one on/off cycle, seconds
  float sp() const { return (lo + hi) / 2; }
  float limit() const { return hi + 3; }
};
struct HeatParam {
  const char* key;
  float HeatCfg::*field;
  float lo, hi;
};
static const HeatParam HEAT_PARAMS[] = {
    {"lo", &HeatCfg::lo, 15, 34}, {"hi", &HeatCfg::hi, 16, 35}, {"pb", &HeatCfg::pb, 0.5, 10},
    {"ti", &HeatCfg::ti, 1, 120}, {"period", &HeatCfg::period, 5, 600}};
static HeatCfg hc;
static int heat_pin = -1;  // -1 on a board with no SSR pin: the bulb stays off
static float h_integ, h_duty, h_cycle_duty;  // 0..1
static float h_integ_saved;  // the integral as last written to flash, so a restart resumes from it
// Saved in flash apart from HeatCfg ("mode"), so a settings blob from before still loads.
enum HeatMode : uint8_t { MODE_OFF, MODE_AUTO, MODE_ON };
static const char* const MODE_NAMES[] = {"off", "auto", "on"};
static HeatMode h_mode = MODE_AUTO;
// Whole minutes in a row with the bulb at 95 % or more (positive) or 5 % or less (negative). Pinned for
// PINNED_ALERT_MIN means the bulb has no room left: add cover at 100 %, take cover off at 0 %.
static int pinned_min;
static const int PINNED_ALERT_MIN = 20;
static int contact_s;  // seconds the bulb has been held at the integral because a chick may be on the sensor; 0 when not
// Two sensors MISMATCH_C apart for MISMATCH_S: one is touched, covered, near the lamp, or out of the box.
// ponytail: the bulb follows the lower sensor, so one lying in cold air drives it to 100 %, and the limit, read on the
// lower sensor, does not cut it. This alert and the 35 degC thermoswitch in the bulb line cover that.
static const float MISMATCH_C = 1.5f;
static const int MISMATCH_S = 5 * 60;
static int mismatch_s;  // seconds in a row the two sensors have been MISMATCH_C or more apart
static uint32_t h_cycle_start;
static const char* h_off = "starting";  // why the bulb is held off; nullptr while the controller runs

// One minute of samples, accumulated for the log row.
static float acc_sum, acc_min, acc_max, acc_duty;
static int acc_n, acc_ticks;
struct Mean {
  float sum;
  int n;
  void add(float v) { if (!isnan(v)) { sum += v; n++; } }
  float get() const { return n ? sum / n : NAN; }
};
static Mean acc_a, acc_b, acc_rh;  // each sensor apart, for the log
static uint32_t minute_start;

// History for the graph, NAN = no data. The minute history is refilled from the SD log at boot.
struct Ring {
  float* v;
  int n;
  int head;  // the oldest sample
  void push(float t) { v[head] = t; head = (head + 1) % n; }
  float back(int age) const { return v[(head + n - 1 - age) % n]; }  // age 0 = newest
  void set_back(int age, float t) { v[(head + n - 1 - age) % n] = t; }
};
static float sec_buf[1800], min_buf[2880];
static Ring secs{sec_buf, 1800, 0};  // every second, 30 min
static Ring mins{min_buf, 2880, 0};  // mean of every minute, 48 h

struct Scale {
  const Ring* r;
  int count;  // newest samples shown across the graph
  const char* left;
  const char* mid;
};
static const Scale SCALES[] = {{&secs, 1800, "-30m", "-15m"}, {&mins, 720, "-12h", "-6h"}, {&mins, 2880, "-48h", "-24h"}};

static bool read_reg(uint8_t a, uint8_t reg, uint16_t* v) {
  Wire.beginTransmission(a);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(a, (uint8_t)2) != 2) return false;
  uint16_t msb = Wire.read();
  uint16_t lsb = Wire.read();
  *v = (msb << 8) | lsb;
  return true;
}

static bool configure(uint8_t a) {
  Wire.beginTransmission(a);
  Wire.write(0x01);
  Wire.write(CFG >> 8);
  Wire.write(CFG & 0xFF);
  return Wire.endTransmission() == 0;
}

static uint8_t find_sensor() {
  for (uint8_t a = 0x48; a <= 0x4B; ++a) {  // TMP118A..D
    uint16_t id;
    if (read_reg(a, 0x0B, &id) && (id >> 4) == 0x118) return a;  // Device_ID DID[11:0] = 118h
  }
  return 0;
}

// SHT30 in an ENV III unit, address 0x44. A single-shot measurement (high repeatability, no clock stretching,
// command 0x2400) takes up to 15.5 ms: start one each tick and read it on the next, so the loop never waits.
// Sensirion SHT3x-DIS datasheet, 4.3 and 4.11-4.13.
static bool sht_found;

static uint8_t sht_crc(const uint8_t* p) {  // CRC-8 over two bytes, polynomial 0x31, initial value 0xFF
  uint8_t c = 0xFF;
  for (int i = 0; i < 2; ++i) {
    c ^= p[i];
    for (int k = 0; k < 8; ++k) c = c & 0x80 ? (c << 1) ^ 0x31 : c << 1;
  }
  return c;
}

static float read_sht30(const char** err, float* rh) {
  float t = NAN;
  *err = nullptr;
  *rh = NAN;
  if (sht_found) {
    uint8_t b[6];
    int n = Wire.requestFrom((uint8_t)0x44, (uint8_t)6);
    for (int k = 0; k < n && k < 6; ++k) b[k] = Wire.read();
    if (n == 6 && sht_crc(b) == b[2] && sht_crc(b + 3) == b[5]) {
      t = -45 + 175 * ((b[0] << 8) | b[1]) / 65535.0f;
      *rh = 100 * ((b[3] << 8) | b[4]) / 65535.0f;
    } else {
      *err = "read error";
      Serial.println("SHT30 read error");
    }
  }
  Wire.beginTransmission(0x44);  // the next measurement; a unit plugged in later is found here
  Wire.write(0x24);
  Wire.write(0x00);
  sht_found = Wire.endTransmission() == 0;
  return t;
}

// USB power present. Without it the Core2 runs on its battery until it is empty and stops, and the bulb with it
// (12/19: 1.5 h). true where the board cannot tell.
static bool usb_power() {
  switch (M5.Power.getType()) {
    case m5::Power_Class::pmic_axp192: return M5.Power.Axp192.isVBUS() || M5.Power.Axp192.isACIN();
    case m5::Power_Class::pmic_axp2101: return M5.Power.Axp2101.isVBUS() || M5.Power.Axp2101.isACIN();
    default: return true;
  }
}

// The BM8563 keeps time on the Core2 battery. VL set or a year before 2026 means the time is not trustworthy.
static bool clock_ok(m5::rtc_datetime_t* dt) {
  return M5.Rtc.getDateTime(dt) && !M5.Rtc.getVoltLow() && dt->date.year >= 2026;
}

static void sd_begin(bool format = false);

// "LS"-style listing of /LOG: one "<prefix>name size" line per file.
static String log_list(const char* prefix) {
  String out;
  File dir = sd_ok ? SD.open("/LOG") : File();
  for (File f = dir ? dir.openNextFile() : File(); f; f = dir.openNextFile()) out += String(prefix) + f.name() + " " + f.size() + "\n";
  return out;
}

// Join the network saved by SSID / PASS. The library reconnects on its own after a drop.
static void wifi_begin() {
  Preferences p;
  p.begin("wifi", true);
  String ssid = p.getString("ssid"), pass = p.getString("pass");
  p.end();
  WiFi.mode(WIFI_STA);  // also starts the TCP/IP stack; web.begin() asserts (and reboots) without it
  if (ssid.isEmpty()) return;
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid.c_str(), pass.c_str());
}

// The newest minute row waiting for the server. Length 1: a newer row replaces one not yet sent (the SD keeps all).
static QueueHandle_t push_q;
static const int PUSH_LEN = 144;
static int push_code;  // HTTP status of the last push, or a negative HTTPClient error; 0 before the first

static void push_row(const char* row) {
  char body[PUSH_LEN];
  snprintf(body, sizeof body, "%.*s,%d", (int)strcspn(row, "\n"), row, on_usb);
  if (push_q) xQueueOverwrite(push_q, body);
}

// Its own task, so a slow or dead server never delays the bulb or trips the loop's watchdog.
static void push_task(void*) {
  static char body[PUSH_LEN];
  for (;;) {
    xQueueReceive(push_q, body, portMAX_DELAY);
    Preferences p;
    p.begin("push", true);
    String url = p.getString("url"), key = p.getString("key");
    p.end();
    if (url.isEmpty() || !WiFi.isConnected()) continue;
    WiFiClientSecure tls;
    tls.setCACert(ISRG_ROOTS);
    tls.setHandshakeTimeout(10);
    HTTPClient http;
    http.setConnectTimeout(5000);
    http.setTimeout(10000);
    if (!http.begin(tls, url)) { push_code = -100; continue; }
    http.addHeader("X-Key", key);
    http.addHeader("Content-Type", "text/csv");
    push_code = http.POST((uint8_t*)body, strlen(body));
    http.end();
    if (push_code != 200) Serial.printf("push failed: %d\n", push_code);
  }
}

// What one POST /api/heat or serial HEAT changes: the settings, and "mode" (auto, on, off) and "integ" (0 to 1),
// which are state rather than settings. Nothing is applied until every key has been read.
struct HeatEdit {
  HeatCfg c = hc;
  int mode = -1;      // -1: unchanged
  float integ = NAN;  // NAN: unchanged
};

// Set one key of e from text. Returns why it was refused, or nullptr.
static const char* heat_param(HeatEdit& e, const char* key, const char* val) {
  if (!strcmp(key, "mode")) {
    for (int m = MODE_OFF; m <= MODE_ON; ++m)
      if (!strcmp(val, MODE_NAMES[m])) { e.mode = m; return nullptr; }
    return "mode must be auto, on or off";
  }
  char* end;
  float v = strtof(val, &end);
  if (end == val || *end) return "not a number";
  if (!strcmp(key, "integ")) {
    if (!(v >= 0 && v <= 1)) return "integ must be 0 to 1";
    e.integ = v;
    return nullptr;
  }
  for (const HeatParam& p : HEAT_PARAMS) {
    if (strcmp(key, p.key)) continue;
    e.c.*p.field = v;
    return nullptr;
  }
  return "unknown key";
}

// Also checks what comes back from flash, so a blob from an older layout is not used.
static const char* heat_check(const HeatCfg& c) {
  for (const HeatParam& p : HEAT_PARAMS)
    if (!(c.*p.field >= p.lo && c.*p.field <= p.hi)) return "value out of range";
  return c.hi < c.lo + 1 ? "hi must be at least lo + 1" : nullptr;
}

static const char* heat_commit(const HeatEdit& e) {
  if (const char* err = heat_check(e.c)) return err;
  hc = e.c;
  Preferences p;
  p.begin("heat", false);
  p.putBytes("cfg", &hc, sizeof hc);
  if (e.mode >= 0) p.putUChar("mode", h_mode = (HeatMode)e.mode);
  if (!isnan(e.integ)) p.putFloat("integ", h_integ = h_integ_saved = e.integ);
  p.end();
  return nullptr;
}

static void heat_load() {
  Preferences p;
  p.begin("heat", true);
  HeatCfg c;
  if (p.isKey("cfg") && p.getBytesLength("cfg") == sizeof c && p.getBytes("cfg", &c, sizeof c) && !heat_check(c)) hc = c;
  h_integ = h_integ_saved = constrain(p.getFloat("integ", 0), 0.f, 1.f);
  uint8_t m = p.getUChar("mode", MODE_AUTO);
  h_mode = m <= MODE_ON ? (HeatMode)m : MODE_AUTO;
  p.end();
}

// Every 10 minutes, and only when it moved, so flash sees at most 144 writes a day.
static void heat_save_integ() {
  static int age;
  if (++age < 10 || fabsf(h_integ - h_integ_saved) < 0.01f) return;
  age = 0;
  h_integ_saved = h_integ;
  Preferences p;
  p.begin("heat", false);
  p.putFloat("integ", h_integ);
  p.end();
}

static String heat_json() {
  char s[300];
  snprintf(s, sizeof s, "{\"lo\": %.1f, \"hi\": %.1f, \"sp\": %.2f, \"limit\": %.1f, \"duty\": %.3f, \"off\": %s%s%s, \"pb\": %.2f, \"ti\": %.1f, \"period\": %.0f, \"integ\": %.3f, \"pinned_min\": %d, \"contact_s\": %d, \"mode\": \"%s\"}",
           hc.lo, hc.hi, hc.sp(), hc.limit(), h_duty, h_off ? "\"" : "", h_off ? h_off : "null", h_off ? "\"" : "", hc.pb, hc.ti, hc.period, h_integ, pinned_min, contact_s, MODE_NAMES[h_mode]);
  return s;
}

// A chick on the sensor reads up to body temperature, and the bulb would go off while the air cools (12/17: 16 min,
// down to 25 degC). The bulb raises the air at most about 0.4 degC/min; a chick raised the reading 1.25 degC in 20 s,
// 1.8 in 4 s, 2.7 in 20 s. A rise of CONTACT_JUMP within a minute to above the set point is not the air: hold the bulb
// at the integral, the duty that kept the set point, until the reading is back within 0.5 degC of the set point (or of
// where the rise began, if that was higher), for at most CONTACT_MAX_S. Below the set point a fast rise is the box
// closing again (12/17 17:00: 3 degC in a minute), and the controller needs the full bulb for it.
// ponytail: a slow approach (0.3 degC/min, 12/18 07:46) is missed; a second sensor would catch it.
static const float CONTACT_JUMP = 0.8f;
static const int CONTACT_MAX_S = 30 * 60;
static float contact_base;  // the set point, or the lowest reading in the minute before the rise if higher

static bool contact(float t) {
  static float w[60];
  static int i, n;
  if (isnan(t)) { n = i = 0; contact_s = 0; return false; }  // a gap starts a fresh window
  float lo = t;
  for (int k = 0; k < n; ++k) lo = std::min(lo, w[k]);
  w[i] = t; i = (i + 1) % 60;
  if (n < 60) n++;
  if (!contact_s && t - lo >= CONTACT_JUMP && t > hc.sp()) { contact_s = 1; contact_base = std::max(lo, hc.sp()); }
  else if (contact_s && (t <= contact_base + 0.5f || ++contact_s > CONTACT_MAX_S)) contact_s = 0;
  return contact_s > 0;
}

// Once per reading (1 Hz). The integral is kept while the bulb is held off, on or at the integral, so control
// resumes where it was.
static void heat_step(float t) {
  bool held = contact(t);  // the reading is not the air, so the limit does not apply to it either
  if (heat_pin < 0) h_off = "no SSR pin on this board";
  else if (h_mode == MODE_OFF) h_off = "mode off";
  else if (!held && !isnan(t) && t >= hc.limit()) h_off = "over limit";
  else if (isnan(t) && h_mode == MODE_AUTO) h_off = "no reading";  // mode on keeps the bulb on without a reading
  else h_off = nullptr;
  if (h_off) { h_duty = 0; return; }
  if (h_mode == MODE_ON) { h_duty = 1; return; }
  if (held) { h_duty = h_integ; return; }
  float e = (hc.sp() - t) / hc.pb, di = e / (hc.ti * 60);
  float u = e + h_integ;
  if ((u < 1 || di < 0) && (u > 0 || di > 0)) h_integ = constrain(h_integ + di, 0.f, 1.f);  // no wind-up while saturated
  h_duty = constrain(e + h_integ, 0.f, 1.f);
}

// Every loop pass, so the on time is not rounded to whole seconds. A new duty starts with the next cycle.
static void heat_output() {
  if (heat_pin < 0) return;
  uint32_t now = millis(), len = hc.period * 1000;
  if (now - h_cycle_start >= len) { h_cycle_start = now; h_cycle_duty = h_duty; }
  digitalWrite(heat_pin, !h_off && now - h_cycle_start < h_cycle_duty * len);
}

static void set_clock_from_serial() {
  static char buf[96];  // a WPA passphrase is up to 63 characters
  static int len;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 8 || c == 127) { if (len) len--; continue; }  // Backspace from a terminal: drop the last character
    if (c != '\n' && c != '\r') { if (len < (int)sizeof buf - 1) buf[len++] = c; continue; }
    buf[len] = 0;
    len = 0;
    if (strcmp(buf, "SHOT") == 0) {  // screen as raw RGB565 rows, read by the PC; see README
      static uint16_t row[320];
      Serial.printf("SHOT 320 240\n");
      for (int y = 0; y < 240; ++y) { M5.Display.readRect(0, y, 320, 1, row); Serial.write((uint8_t*)row, sizeof row); }
      continue;
    }
    if (strcmp(buf, "AXIS") == 0) {  // same as BtnA
      axis = (axis + 1) % 2;
      graph_drawn = 0;
      continue;
    }
    if (strncmp(buf, "VIEW", 4) == 0) {  // same as pressing BtnB until that screen: 0 digital, 1-3 graphs
      view = atoi(buf + 4) % 4;
      M5.Display.fillScreen(TFT_BLACK);
      graph_drawn = 0;
      continue;
    }
    if (strcmp(buf, "LS") == 0) {  // "LS name size" per log file, then "LS END"; read by getlog.py
      Serial.print(log_list("LS "));
      Serial.println("LS END");
      continue;
    }
    if (strncmp(buf, "SSID ", 5) == 0 || strncmp(buf, "PASS ", 5) == 0) {  // saved in flash, never in the source
      Preferences p;
      p.begin("wifi", false);
      p.putString(buf[0] == 'S' ? "ssid" : "pass", buf + 5);
      p.end();
      Serial.println(buf[0] == 'S' ? "ssid saved" : "pass saved");
      wifi_begin();
      continue;
    }
    if (strncmp(buf, "HOST ", 5) == 0) {  // "HOST mtemp-adult": its .local name from the next connection on
      const char* h = buf + 5;
      bool ok = strlen(h) >= 1 && strlen(h) <= 24 && strspn(h, "abcdefghijklmnopqrstuvwxyz0123456789-") == strlen(h);
      if (ok) {
        Preferences p;
        p.begin("wifi", false);
        p.putString("host", h);
        p.end();
      }
      Serial.println(ok ? "host saved, used from the next Wi-Fi connection" : "host must be 1 to 24 of a-z 0-9 -");
      continue;
    }
    if (strncmp(buf, "PURL ", 5) == 0 || strncmp(buf, "PKEY ", 5) == 0) {  // push server, saved in flash, never in the source
      Preferences p;
      p.begin("push", false);
      p.putString(buf[1] == 'U' ? "url" : "key", buf + 5);
      p.end();
      Serial.println(buf[1] == 'U' ? "push url saved" : "push key saved");
      continue;
    }
    if (strcmp(buf, "PUSH") == 0) {
      Preferences p;
      p.begin("push", true);
      String url = p.getString("url");
      bool key = !p.getString("key").isEmpty();
      p.end();
      Serial.printf("PUSH url=\"%s\" key %s, last %d\n", url.c_str(), key ? "set" : "missing", push_code);
      continue;
    }
    if (strcmp(buf, "WIFI") == 0) {
      Preferences p;
      p.begin("wifi", true);
      String ssid = p.getString("ssid");
      p.end();
      wl_status_t st = WiFi.status();
      const char* why = st == WL_CONNECTED ? "connected"
                        : st == WL_NO_SSID_AVAIL ? "SSID not found: a typo, or a 5 GHz-only network (the ESP32 needs 2.4 GHz)"
                        : ssid.isEmpty() ? "no SSID saved"
                        : "not connected: often a wrong password";
      Serial.printf("WIFI ssid=\"%s\" status=%d %s %s\n", ssid.c_str(), st, why, WiFi.localIP().toString().c_str());
      continue;
    }
    if (strcmp(buf, "SCAN") == 0) {  // the 2.4 GHz networks the Core2 can see
      int n = WiFi.scanNetworks();
      for (int i = 0; i < n; ++i) Serial.printf("SCAN \"%s\" %d dBm\n", WiFi.SSID(i).c_str(), WiFi.RSSI(i));
      Serial.println("SCAN END");
      continue;
    }
    if (strcmp(buf, "HEAT") == 0 || strncmp(buf, "HEAT ", 5) == 0) {  // "HEAT lo=28 hi=31" sets, "HEAT" shows
      HeatEdit e;
      const char* err = nullptr;
      for (char* kv = strtok(buf + 4, " "); kv && !err; kv = strtok(nullptr, " ")) {
        char* eq = strchr(kv, '=');
        if (!eq) { err = "use key=value"; break; }
        *eq = 0;
        err = heat_param(e, kv, eq + 1);
      }
      if (!err && buf[4]) err = heat_commit(e);
      Serial.printf("HEAT %s%s\n", err ? "refused: " : "", err ? err : heat_json().c_str());
      continue;
    }
    if (strncmp(buf, "GET ", 4) == 0) {  // "GET name size", then exactly size bytes of /LOG/name
      char path[40];
      snprintf(path, sizeof path, "/LOG/%s", buf + 4);
      File f = sd_ok ? SD.open(path) : File();
      if (!f) { Serial.printf("GET %s missing\n", buf + 4); continue; }
      Serial.printf("GET %s %u\n", buf + 4, (unsigned)f.size());
      static uint8_t chunk[512];
      for (int k; (k = f.read(chunk, sizeof chunk)) > 0;) Serial.write(chunk, k);
      f.close();
      continue;
    }
#if 0  // FORMAT-SD is off so that nothing on the device can erase the card (yuki 12/15). Change to #if 1 for a new exFAT card.
    if (strcmp(buf, "FORMAT-SD") == 0) {  // sent from the PC; see README
      Serial.println("formatting SD if it has no FAT volume...");
      SD.end();
      sd_begin(true);
      continue;
    }
#endif
    struct tm t = {};
    if (sscanf(buf, "T%d-%d-%d %d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min, &t.tm_sec) != 6) continue;
    t.tm_year -= 1900;
    t.tm_mon -= 1;
    Serial.println(M5.Rtc.setDateTime(&t) ? "clock set" : "clock set failed");
  }
}

// format = true lets the library format a card that has no FAT volume (e.g. exFAT). A FAT card is never erased.
static void sd_begin(bool format) {
  SPI.begin(18, 38, 23, 4);  // Core2 microSD: SCK 18, MISO 38, MOSI 23, CS 4 (shared with the LCD bus)
  for (uint32_t hz : {25000000u, 4000000u}) {  // some cards fail at 25 MHz
    sd_ok = SD.begin(GPIO_NUM_4, SPI, hz, "/sd", 5, format);
    Serial.printf("SD.begin %lu Hz: %s type=%d\n", hz, sd_ok ? "ok" : "failed", SD.cardType());
    if (sd_ok) break;
    SD.end();
  }
  sd_msg = sd_ok ? "SD ok" : "no SD / not FAT32";
  if (sd_ok) SD.mkdir("/LOG");
}

// Append one row per minute. Open, write and close every time, so a power cut loses at most one row.
static const char* NOTES = "/LOG/NOTES.CSV";

// One line of NOTES.CSV, "YYYY-MM-DD HH:MM,text", from the web arguments. when empty means now. Returns why not, or nullptr.
static const char* note_row(String text, const String& when, String* row) {
  m5::rtc_datetime_t dt;
  int y, mo, d, h, mi;
  char stamp[20];
  text.replace("\r", " "); text.replace("\n", " "); text.trim();
  if (when.isEmpty() && clock_ok(&dt)) {
    snprintf(stamp, sizeof stamp, "%04d-%02d-%02d %02d:%02d", dt.date.year, dt.date.month, dt.date.date, dt.time.hours, dt.time.minutes);
  } else if (sscanf(when.c_str(), "%4d-%2d-%2d %2d:%2d", &y, &mo, &d, &h, &mi) == 5 && y >= 2024 && mo >= 1 && mo <= 12 &&
             d >= 1 && d <= 31 && h >= 0 && h <= 23 && mi >= 0 && mi <= 59) {
    snprintf(stamp, sizeof stamp, "%04d-%02d-%02d %02d:%02d", y, mo, d, h, mi);
  } else return when.isEmpty() ? "clock not set" : "time must be YYYY-MM-DD HH:MM";
  if (text.isEmpty() || text.length() > 240) return "text must be 1 to 240 bytes";
  *row = String(stamp) + "," + text;
  return nullptr;
}

// mean, mn and mx are of the reading (the lower sensor); a, b and rh are the minute's mean of each sensor, NAN when absent.
static void log_minute(float mean, float mn, float mx, int n, float duty, float a, float b, float rh) {
  m5::rtc_datetime_t dt;
  char path[32], row[128], sa[12] = "", sb[12] = "", sr[12] = "";
  if (!isnan(a)) snprintf(sa, sizeof sa, "%.3f", a);
  if (!isnan(b)) snprintf(sb, sizeof sb, "%.3f", b);
  if (!isnan(rh)) snprintf(sr, sizeof sr, "%.1f", rh);
  bool timed = clock_ok(&dt);
  if (timed) {
    snprintf(path, sizeof path, "/LOG/%04d%02d%02d.CSV", dt.date.year, dt.date.month, dt.date.date);
    snprintf(row, sizeof row, "%04d-%02d-%02d %02d:%02d,%.3f,%.3f,%.3f,%d,%.0f,%s,%s,%s\n", dt.date.year, dt.date.month,
             dt.date.date, dt.time.hours, dt.time.minutes, mean, mn, mx, n, duty, sa, sb, sr);
  } else {
    snprintf(path, sizeof path, "/LOG/NOTIME.CSV");
    snprintf(row, sizeof row, "%lu,%.3f,%.3f,%.3f,%d,%.0f,%s,%s,%s\n", millis() / 1000, mean, mn, mx, n, duty, sa, sb, sr);
  }
  push_row(row);  // before the card: the server gets the row even when the SD fails
  if (!sd_ok) sd_begin();
  if (!sd_ok) return;
  bool fresh = !SD.exists(path);
  File f = SD.open(path, FILE_APPEND);
  if (!f) { sd_ok = false; sd_msg = "SD write error"; Serial.printf("log FAILED open %s\n", path); return; }
  if (fresh) f.print(timed ? "time,mean,min,max,n,duty_pct,tmp118,sht30,rh_pct\n" : "uptime_s,mean,min,max,n,duty_pct,tmp118,sht30,rh_pct\n");
  bool wrote = f.print(row) == strlen(row);
  f.close();
  sd_ok = wrote;
  sd_msg = wrote ? (timed ? "SD ok" : "SD ok (no clock)") : "SD write error";
  Serial.printf("log %s %s", wrote ? path : "FAILED", row);
}

static void close_minute() {
  float mean = acc_n ? acc_sum / acc_n : NAN;
  mins.push(mean);
  float duty = acc_ticks ? acc_duty / acc_ticks * 100 : 0;
  int dir = !acc_n || h_mode != MODE_AUTO ? 0 : duty >= 95 ? 1 : duty <= 5 ? -1 : 0;  // a minute with no reading is not the bulb's fault
  pinned_min = dir && (pinned_min > 0) == (dir > 0) ? pinned_min + dir : dir;
  heat_save_integ();
  if (acc_n) log_minute(mean, acc_min, acc_max, acc_n, duty, acc_a.get(), acc_b.get(), acc_rh.get());
  acc_sum = 0; acc_n = 0; acc_min = 1e9; acc_max = -1e9; acc_duty = 0; acc_ticks = 0;
  acc_a = acc_b = acc_rh = Mean{};
}

static void header(const char* text, int size = 1, uint16_t color = TFT_WHITE) {
  auto& d = M5.Display;
  m5::rtc_datetime_t dt;
  char clock[24] = "--:--";
  if (clock_ok(&dt)) snprintf(clock, sizeof clock, "%02d/%02d %02d:%02d", dt.date.month, dt.date.date, dt.time.hours, dt.time.minutes);
  d.setFont(&fonts::Font2);
  d.setTextSize(2);  // clock 32 px tall
  d.setTextPadding(180);
  d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  d.setTextDatum(top_left);
  d.drawString(clock, 4, 2);
  d.setTextSize(1);
  d.setTextPadding(120);
  d.setTextDatum(top_right);
  d.setTextColor(sd_ok ? TFT_DARKGREEN : TFT_ORANGE, TFT_BLACK);
  d.drawString(sd_msg, 316, 2);
  d.setTextColor(color, TFT_BLACK);
  d.setTextSize(size);  // 2 in the graph views: the reading 32 px tall, down to y 50
  d.drawString(text, 316, 18);
  d.setTextSize(1);
}

static void show_digital(const char* big, uint16_t color, const char* line) {
  auto& d = M5.Display;
  d.setTextColor(color, TFT_BLACK);
  d.setTextDatum(middle_center);
  d.setFont(&fonts::Font7);
  d.setTextSize(2);
  d.setTextPadding(320);
  d.drawString(big, 160, 110);
  d.setFont(&fonts::Font4);
  d.setTextSize(1);
  d.setTextSize(std::min(1.0f, 310.0f / d.textWidth(line)));  // fit 320 px
  d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  d.drawString(line, 160, 210);
}

// A line through the mean of the samples in each pixel column. No data breaks the line.
// The line ends at `now` (the latest reading), so it meets the value shown in the header.
static void show_graph(const Scale& sc, float now) {
  auto& d = M5.Display;
  const int x0 = 30, y0 = 52, w = 288, h = 162;
  const float lo = AXES[axis].lo, hi = AXES[axis].hi;
  auto ypix = [&](float t) { return y0 + h - (int)((std::min(std::max(t, lo), hi) - lo) / (hi - lo) * h); };

  d.fillRect(0, y0, 320, h + 26, TFT_BLACK);
  d.fillRect(x0, ypix(hc.hi), w, ypix(hc.lo) - ypix(hc.hi), d.color565(0, 40, 0));  // comfort band, faint green
  d.setFont(&fonts::Font0);
  d.setTextColor(TFT_DARKGREY, TFT_BLACK);
  d.setTextDatum(middle_right);
  d.setTextSize(2);
  for (int t = lo; t <= hi; t += AXES[axis].step) {
    d.drawFastHLine(x0, ypix(t), w, 0x2104);
    char s[8];
    snprintf(s, sizeof s, "%d", t);
    d.drawString(s, x0 - 3, ypix(t));
  }
  int px = -1, py = 0;
  for (int x = 0; x < w; ++x) {
    float sum = 0;
    int n = 0;
    for (int k = x * sc.count / w; k < (x + 1) * sc.count / w; ++k) {  // k = 0 is the oldest shown
      float t = sc.r->back(sc.count - 1 - k);
      if (!isnan(t)) { sum += t; n++; }
    }
    if (!n) { px = -1; continue; }
    int y = ypix(sum / n);
    if (px < 0) d.fillCircle(x0 + x, y, 1, TFT_YELLOW);  // a lone point would be invisible as one pixel
    else d.drawLine(px, py, x0 + x, y, TFT_YELLOW);
    px = x0 + x;
    py = y;
  }
  if (!isnan(now)) {
    int y = ypix(now);
    if (px < 0) d.fillCircle(x0 + w - 1, y, 1, TFT_YELLOW);
    else d.drawLine(px, py, x0 + w - 1, y, TFT_YELLOW);
  }
  d.setTextDatum(top_left);
  d.drawString(sc.left, x0, y0 + h + 6);
  d.setTextDatum(top_center);
  d.drawString(sc.mid, x0 + w / 2, y0 + h + 6);
  d.setTextDatum(top_right);
  d.drawString("now", x0 + w, y0 + h + 6);
  d.setTextSize(1);
}

// Refill the 48 h graph from the per-minute log, so a restart does not wipe it.
// The 30 min graph uses per-second readings, which are not logged; it fills again within 30 minutes.
static void restore_history() {
  m5::rtc_datetime_t dt;
  if (!sd_ok || !clock_ok(&dt)) return;
  struct tm now = {};
  now.tm_year = dt.date.year - 1900;
  now.tm_mon = dt.date.month - 1;
  now.tm_mday = dt.date.date;
  now.tm_hour = dt.time.hours;
  now.tm_min = dt.time.minutes;
  time_t t_now = mktime(&now);
  int restored = 0;
  for (int day = 2; day >= 0; --day) {  // 48 h can span three dates
    time_t t = t_now - day * 86400;
    struct tm d;
    localtime_r(&t, &d);
    char path[32];
    snprintf(path, sizeof path, "/LOG/%04d%02d%02d.CSV", d.tm_year + 1900, d.tm_mon + 1, d.tm_mday);
    File f = SD.open(path);
    if (!f) continue;
    while (f.available()) {
      String line = f.readStringUntil('\n');
      struct tm r = {};
      float mean;
      if (sscanf(line.c_str(), "%d-%d-%d %d:%d,%f", &r.tm_year, &r.tm_mon, &r.tm_mday, &r.tm_hour, &r.tm_min, &mean) != 6) continue;
      r.tm_year -= 1900;
      r.tm_mon -= 1;
      long age = (long)(t_now - mktime(&r)) / 60;  // minutes before now
      if (age < 0 || age >= mins.n) continue;
      mins.set_back(age, mean);
      restored++;
    }
    f.close();
  }
  Serial.printf("restored %d minutes from the log\n", restored);
}

void setup() {
  M5.begin();
  auto board = M5.getBoard();  // CoreS3: G7, kept free for the SSR in SPEC. On a Core2, G7 is a flash line: never drive it
  heat_pin = board == m5::board_t::board_M5StackCore2 ? 27
             : board == m5::board_t::board_M5StackCoreS3 || board == m5::board_t::board_M5StackCoreS3SE ? 7 : -1;
  if (heat_pin >= 0) { pinMode(heat_pin, OUTPUT); digitalWrite(heat_pin, LOW); }
  heat_load();
  if (M5.Power.getType() == m5::Power_Class::pmic_axp2101) M5.Power.Axp2101.setAdcState(true);  // includes the die temperature
  Serial.begin(115200);
  M5.Display.fillScreen(TFT_BLACK);
  Wire.begin(M5.Ex_I2C.getSDA(), M5.Ex_I2C.getSCL(), 100000);
  for (float& t : sec_buf) t = NAN;
  for (float& t : min_buf) t = NAN;
  acc_min = 1e9; acc_max = -1e9;
  sd_begin();
  restore_history();
  wifi_begin();
  push_q = xQueueCreate(1, PUSH_LEN);
  xTaskCreatePinnedToCore(push_task, "push", 16384, nullptr, 1, nullptr, 0);  // TLS needs a deep stack
  web.on("/", [] { web.send(200, "text/html; charset=utf-8", GRAPH_HTML); });
  web.on("/api", [] {
    m5::rtc_datetime_t dt;
    char time[24] = "null", temp[16] = "null", mn[16] = "null", mx[16] = "null", imu[16] = "null", pmic[16] = "null", body[640];
    char sa[16] = "null", sb[16] = "null", rh[16] = "null";
    if (clock_ok(&dt)) snprintf(time, sizeof time, "\"%04d-%02d-%02d %02d:%02d:%02d\"", dt.date.year, dt.date.month, dt.date.date, dt.time.hours, dt.time.minutes, dt.time.seconds);
    if (!isnan(last_t)) snprintf(temp, sizeof temp, "%.3f", last_t);
    if (!isnan(last_a)) snprintf(sa, sizeof sa, "%.3f", last_a);
    if (!isnan(last_b)) snprintf(sb, sizeof sb, "%.3f", last_b);
    if (!isnan(last_rh)) snprintf(rh, sizeof rh, "%.1f", last_rh);
    if (tmin <= tmax) { snprintf(mn, sizeof mn, "%.3f", tmin); snprintf(mx, sizeof mx, "%.3f", tmax); }  // no reading since the last clear yet: null
    float it;  // inside the case: the IMU chip and the PMIC die
    if (M5.Imu.getTemp(&it)) snprintf(imu, sizeof imu, "%.1f", it);
    if (M5.Power.getType() == m5::Power_Class::pmic_axp2101) snprintf(pmic, sizeof pmic, "%.0f", M5.Power.Axp2101.getInternalTemperature());
    snprintf(body, sizeof body, "{\"time\": %s, \"temp\": %s, \"min\": %s, \"max\": %s, \"error\": %s%s%s, \"sd\": \"%s\", \"glitches\": %d, "
             "\"tmp118\": %s, \"sht30\": %s, \"rh\": %s, \"mismatch_s\": %d, \"usb\": %s, \"heat\": %s, \"case\": {\"imu\": %s, \"pmic\": %s}}\n",
             time, temp, mn, mx, last_err ? "\"" : "", last_err ? last_err : "null", last_err ? "\"" : "", sd_msg, glitches,
             sa, sb, rh, mismatch_s, on_usb ? "true" : "false", heat_json().c_str(), imu, pmic);
    web.send(200, "application/json", body);
  });
  web.on("/api/note", HTTP_POST, [] {  // time defaults to the clock; a past time is allowed, for a note written later
    String row;
    const char* err = note_row(web.arg("text"), web.arg("time"), &row);
    if (!err && !sd_ok) sd_begin();
    File f = err || !sd_ok ? File() : SD.open(NOTES, FILE_APPEND);
    if (!err && !f) err = "SD write error";
    if (err) { web.send(400, "application/json", String("{\"error\": \"") + err + "\"}\n"); return; }
    f.print(row + "\n");
    f.close();
    Serial.println("note " + row);
    web.send(200, "application/json", "{\"note\": \"ok\"}\n");
  });
  // n is the line number in NOTES.CSV (0 = first) and was its whole text, so a page that read an older file cannot
  // change another note. delete=1 removes the line; otherwise text, and time if given, replace it.
  web.on("/api/note/edit", HTTP_POST, [] {
    String was = web.arg("was"), row, out;
    const char* err = web.arg("delete") == "1" ? nullptr
                      : note_row(web.arg("text"), web.arg("time").isEmpty() ? was.substring(0, 16) : web.arg("time"), &row);
    File f = err || !sd_ok ? File() : SD.open(NOTES);
    if (!err && !f) err = "no notes file";
    long n = web.arg("n").toInt(), i = 0;
    bool hit = false;
    while (!err && f.available()) {
      String line = f.readStringUntil('\n');
      if (i++ != n) { out += line + "\n"; continue; }
      if (line != was) err = "the notes changed: reload the page";
      hit = true;
      if (row.length()) out += row + "\n";
    }
    if (f) f.close();
    if (!err && !hit) err = "no such note";
    File t = err ? File() : SD.open("/LOG/NOTES.TMP", FILE_WRITE);  // write the new file, then swap it in
    if (!err && (!t || t.print(out) != out.length())) err = "SD write error";
    if (t) t.close();
    if (!err && !(SD.remove(NOTES) && SD.rename("/LOG/NOTES.TMP", NOTES))) err = "SD write error";
    if (err) { web.send(400, "application/json", String("{\"error\": \"") + err + "\"}\n"); return; }
    Serial.println("note edit " + was + " -> " + (row.length() ? row : "deleted"));
    web.send(200, "application/json", "{\"note\": \"ok\"}\n");
  });
  web.on("/api/clear", HTTP_POST, [] {  // min/max and the time since; the log and the graphs stay
    tmin = 1e9; tmax = -1e9; since = millis();
    web.send(200, "application/json", "{\"cleared\": \"min max\"}\n");
  });
  web.on("/api/heat", HTTP_POST, [] {  // e.g. POST /api/heat?lo=28&hi=31; every key is checked before any is saved
    HeatEdit e;
    const char* err = nullptr;
    for (int i = 0; i < web.args() && !err; ++i)
      if (web.argName(i) != "plain") err = heat_param(e, web.argName(i).c_str(), web.arg(i).c_str());
    if (!err) err = heat_commit(e);
    if (err) web.send(400, "application/json", String("{\"error\": \"") + err + "\"}\n");
    else web.send(200, "application/json", heat_json() + "\n");
  });
  web.on("/log/", [] { web.send(200, "text/plain", log_list("")); });
  web.on(UriBraces("/log/{}"), [] {  // a matched route, so the library logs no "handler not found" error
    File f = sd_ok ? SD.open("/LOG/" + web.pathArg(0)) : File();
    if (!f || f.isDirectory()) { web.send(404, "text/plain", "not found\n"); return; }
    web.streamFile(f, "text/csv");
    f.close();
  });
  web.begin();
  since = minute_start = millis();
  esp_task_wdt_init(30, true);  // a hung loop resets the board, and the reset turns the bulb off
  esp_task_wdt_add(NULL);
}

// One reading per tick. NAN while the sensor is missing, unreadable, or before its first conversion.
static float read_temp(const char** err) {
  uint16_t cfg, raw;
  *err = nullptr;
  if (!addr) {  // absent is not an error here: the SHT30 may be the only sensor
    addr = find_sensor();
    if (addr && !configure(addr)) addr = 0;
    return NAN;  // a first result is not ready yet; read on the next tick
  }
  if (!read_reg(addr, 0x01, &cfg) || !read_reg(addr, 0x00, &raw)) {
    addr = 0;
    *err = "read error";
    Serial.println("read error");
    return NAN;
  }
  // The sensor lost power and reset on its own: its result reads 0 degC until the first conversion.
  if ((cfg & CFG_MASK) != (CFG & CFG_MASK)) { configure(addr); return NAN; }
  return (int16_t)raw / 128.0f;
}

// Median of the last three readings, so one bad reading never reaches the log or the bulb.
// 12/15-17: a single reading 2.0 degC low, 11 times. Costs one second of lag. A NAN restarts the window.
struct Median3 {
  float w[3];
  int i, n;
  float operator()(float t) {
    if (isnan(t)) { n = 0; return t; }
    w[i] = t; i = (i + 1) % 3;
    if (n < 3 && ++n < 3) return t;  // ponytail: the first two readings after a gap pass unfiltered
    return std::max(std::min(w[0], w[1]), std::min(std::max(w[0], w[1]), w[2]));
  }
};
static Median3 med_a, med_b;

static void scan_bus() {  // no sensor at all: list what answers, to find a wire on the wrong pin
  Serial.print("no sensor. PortA:");
  for (uint8_t a = 8; a < 0x78; ++a) { Wire.beginTransmission(a); if (Wire.endTransmission() == 0) Serial.printf(" %02X", a); }
  Serial.print("  internal:");
  for (uint8_t a = 8; a < 0x78; ++a) if (M5.In_I2C.scanID(a)) Serial.printf(" %02X", a);
  Serial.println();
}

void loop() {
  static uint32_t next;
  esp_task_wdt_reset();
  M5.update();
  set_clock_from_serial();
  web.handleClient();
  heat_output();
  if (M5.BtnA.wasPressed()) { axis = (axis + 1) % 2; graph_drawn = 0; }
  if (M5.BtnB.wasPressed()) { view = (view + 1) % 4; M5.Display.fillScreen(TFT_BLACK); graph_drawn = 0; }  // redraws on the next tick
  if ((int32_t)(millis() - next) < 0) return;
  next = millis() + 1000;
  if (millis() - minute_start >= 60000) { minute_start += 60000; close_minute(); }
  static bool online;
  if (WiFi.isConnected() != online) {  // print the address once per (re)connection
    online = !online;
    Preferences p;
    p.begin("wifi", true);
    String host = p.getString("host", "mtemp");  // a second Core2 on the network needs its own name (HOST)
    p.end();
    if (online && MDNS.begin(host.c_str())) MDNS.addService("http", "tcp", 80);
    Serial.printf("WIFI %s %s %s.local\n", online ? "connected" : "lost", WiFi.localIP().toString().c_str(), host.c_str());
  }

  const char *ea, *eb;
  float rh, ra = read_temp(&ea), rb = read_sht30(&eb, &rh);
  float a = med_a(ra), b = med_b(rb);
  if (fabsf(ra - a) > 0.5f) glitches++;  // false when NAN
  if (fabsf(rb - b) > 0.5f) glitches++;
  float t = isnan(a) ? b : isnan(b) ? a : std::min(a, b);
  bool none = !addr && !sht_found;
  if (none) scan_bus();
  const char* err = !isnan(t) ? nullptr : none ? "no sensor on Port A" : ea ? ea : eb;
  mismatch_s = !isnan(a) && !isnan(b) && fabsf(a - b) >= MISMATCH_C ? mismatch_s + 1 : 0;
  on_usb = usb_power();
  last_t = t; last_a = a; last_b = b; last_rh = rh;
  last_err = err;
  heat_step(t);
  acc_duty += h_duty; acc_ticks++;
  acc_a.add(a); acc_b.add(b); acc_rh.add(rh);
  secs.push(t);
  if (!isnan(t)) {
    acc_sum += t; acc_n++;
    acc_min = std::min(acc_min, t); acc_max = std::max(acc_max, t);
    tmin = std::min(tmin, t); tmax = std::max(tmax, t);
    Serial.printf("%lu,%.3f\n", millis() / 1000, t);
  }
  bool pinned = abs(pinned_min) >= PINNED_ALERT_MIN;  // orange: the bulb has had no room left for 20 minutes
  bool mismatch = mismatch_s >= MISMATCH_S;
  bool warn = pinned || contact_s || mismatch;
  if (view) {
    char top[32] = "";
    if (err) snprintf(top, sizeof top, "%s", err);
    else if (!on_usb) snprintf(top, sizeof top, "no USB power: on battery");
    else if (!isnan(t)) snprintf(top, sizeof top, "%.2f C  %.0f%%", t, h_duty * 100);
    header(top, err || !on_usb ? 1 : 2, !on_usb ? TFT_RED : warn && !err ? TFT_ORANGE : TFT_WHITE);
    if (graph_drawn == 0 || millis() - graph_drawn > 10000) { graph_drawn = millis() | 1; show_graph(SCALES[view - 1], t); }
    return;
  }
  char heat[32];
  if (!on_usb) snprintf(heat, sizeof heat, "no USB power: on battery");
  else if (mismatch) snprintf(heat, sizeof heat, "sensors differ %.1f C", fabsf(a - b));
  else if (h_off) snprintf(heat, sizeof heat, "bulb off: %s", h_off);
  else if (contact_s) snprintf(heat, sizeof heat, "touched? bulb %.0f%% %dm", h_duty * 100, contact_s / 60);
  else if (pinned) snprintf(heat, sizeof heat, "bulb %d%% for %d min", pinned_min > 0 ? 100 : 0, abs(pinned_min));
  else if (h_mode == MODE_ON) snprintf(heat, sizeof heat, "bulb on (mode on)");
  else snprintf(heat, sizeof heat, "bulb %.0f%% sp %.1f", h_duty * 100, hc.sp());
  header(heat, 1, !on_usb ? TFT_RED : warn ? TFT_ORANGE : TFT_WHITE);
  if (err) { show_digital("----", TFT_RED, err); return; }
  if (isnan(t)) return;  // waiting for the first conversion
  char big[16], line[64];
  uint32_t m = (millis() - since) / 60000;
  snprintf(big, sizeof big, "%.2f", t);
  if (!isnan(a) && !isnan(b)) snprintf(line, sizeof line, "TMP %.2f  ENV %.2f  RH %.0f%%", a, b, rh);
  else if (!isnan(rh)) snprintf(line, sizeof line, "min %.2f  max %.2f  RH %.0f%%", tmin, tmax, rh);
  else snprintf(line, sizeof line, "min %.2f  max %.2f  %luh%02lum", tmin, tmax, m / 60, m % 60);
  show_digital(big, TFT_WHITE, line);
}
