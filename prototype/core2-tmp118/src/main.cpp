// TMP118 (TI) on Core2 Port A: SDA = G32, SCL = G33. Pull-ups to 3.3 V are on the sensor side.
// Temp_Result is register 0x00, 16-bit two's complement, 1/128 degC per LSB (datasheet SNIS237A 7.3.1).
// BtnA: clear min/max. BtnB: digital <-> 24 h graph. Serial "T2026-12-14 15:30:00" sets the RTC.
// Every minute one row goes to /LOG/YYYYMMDD.CSV (or /LOG/NOTIME.CSV while the clock is not set).
#include <M5Unified.h>
#include <SD.h>
#include <Wire.h>
#include <math.h>

static const uint16_t CFG = 0x0048;       // 1 Hz, 8x averaging (Configuration register 0x01, SNIS237A 8.1.2)
static const uint16_t CFG_MASK = 0x00CC;  // Conversion_Rate and AVG bits
static const float BAND_LO = 25, BAND_HI = 30;  // comfort band drawn on the graph

static uint8_t addr;
static float tmin = 1e9, tmax = -1e9;
static uint32_t since;
static bool graph;
static bool sd_ok;
static const char* sd_msg = "SD --";
static uint32_t graph_drawn;  // 0 = redraw the graph now

// One minute of samples, and the last 24 h of minutes for the graph (NAN = no data).
static float acc_sum, acc_min, acc_max;
static int acc_n;
static uint32_t minute_start;
static float hist_min[1440], hist_max[1440];
static int hist_head;  // index of the oldest minute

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

// The BM8563 keeps time on the Core2 battery. VL set or a year before 2026 means the time is not trustworthy.
static bool clock_ok(m5::rtc_datetime_t* dt) {
  return M5.Rtc.getDateTime(dt) && !M5.Rtc.getVoltLow() && dt->date.year >= 2026;
}

static void sd_begin(bool format = false);

static void set_clock_from_serial() {
  static char buf[32];
  static int len;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') { if (len < (int)sizeof buf - 1) buf[len++] = c; continue; }
    buf[len] = 0;
    len = 0;
    if (strcmp(buf, "FORMAT-SD") == 0) {  // sent from the PC; see README
      Serial.println("formatting SD if it has no FAT volume...");
      SD.end();
      sd_begin(true);
      continue;
    }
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
static void log_minute(float mean, float mn, float mx, int n) {
  if (!sd_ok) sd_begin();
  if (!sd_ok) return;
  m5::rtc_datetime_t dt;
  char path[32], row[80];
  bool timed = clock_ok(&dt);
  if (timed) {
    snprintf(path, sizeof path, "/LOG/%04d%02d%02d.CSV", dt.date.year, dt.date.month, dt.date.date);
    snprintf(row, sizeof row, "%04d-%02d-%02d %02d:%02d,%.3f,%.3f,%.3f,%d\n", dt.date.year, dt.date.month,
             dt.date.date, dt.time.hours, dt.time.minutes, mean, mn, mx, n);
  } else {
    snprintf(path, sizeof path, "/LOG/NOTIME.CSV");
    snprintf(row, sizeof row, "%lu,%.3f,%.3f,%.3f,%d\n", millis() / 1000, mean, mn, mx, n);
  }
  bool fresh = !SD.exists(path);
  File f = SD.open(path, FILE_APPEND);
  if (!f) { sd_ok = false; sd_msg = "SD write error"; Serial.printf("log FAILED open %s\n", path); return; }
  if (fresh) f.print(timed ? "time,mean,min,max,n\n" : "uptime_s,mean,min,max,n\n");
  bool wrote = f.print(row) == strlen(row);
  f.close();
  sd_ok = wrote;
  sd_msg = wrote ? (timed ? "SD ok" : "SD ok (no clock)") : "SD write error";
  Serial.printf("log %s %s", wrote ? path : "FAILED", row);
}

static void close_minute() {
  float mean = acc_n ? acc_sum / acc_n : NAN;
  hist_min[hist_head] = acc_n ? acc_min : NAN;
  hist_max[hist_head] = acc_n ? acc_max : NAN;
  hist_head = (hist_head + 1) % 1440;
  if (acc_n) log_minute(mean, acc_min, acc_max, acc_n);
  acc_sum = 0; acc_n = 0; acc_min = 1e9; acc_max = -1e9;
}

static void header(const char* text) {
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
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  d.drawString(text, 316, 18);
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

// Last 24 h, one column per 5 minutes, drawn as the min-max range of those minutes.
static void show_graph() {
  auto& d = M5.Display;
  const int x0 = 30, y0 = 38, w = 288, h = 176;
  float lo = 1e9, hi = -1e9;
  for (int i = 0; i < 1440; ++i)
    if (!isnan(hist_min[i])) { lo = std::min(lo, hist_min[i]); hi = std::max(hi, hist_max[i]); }
  if (lo > hi) { lo = BAND_LO; hi = BAND_HI; }
  lo = floorf(lo) - 1;
  hi = ceilf(hi) + 1;
  auto ypix = [&](float t) { return y0 + h - (int)((t - lo) / (hi - lo) * h); };

  d.fillRect(0, y0, 320, h + 26, TFT_BLACK);
  int b0 = ypix(std::min(std::max(BAND_HI, lo), hi)), b1 = ypix(std::min(std::max(BAND_LO, lo), hi));
  if (b1 > b0) d.fillRect(x0, b0, w, b1 - b0, 0x0200);  // comfort band, dark green
  d.setFont(&fonts::Font0);
  d.setTextColor(TFT_DARKGREY, TFT_BLACK);
  d.setTextDatum(middle_right);
  int step = (hi - lo) > 8 ? 2 : 1;
  for (int t = (int)lo; t <= (int)hi; t += step) {
    d.drawFastHLine(x0, ypix(t), w, 0x2104);
    char s[8];
    snprintf(s, sizeof s, "%d", t);
    d.drawString(s, x0 - 3, ypix(t));
  }
  for (int x = 0; x < w; ++x) {
    float mn = 1e9, mx = -1e9;
    for (int m = x * 1440 / w; m < (x + 1) * 1440 / w; ++m) {
      int i = (hist_head + m) % 1440;
      if (!isnan(hist_min[i])) { mn = std::min(mn, hist_min[i]); mx = std::max(mx, hist_max[i]); }
    }
    if (mn <= mx) d.drawFastVLine(x0 + x, ypix(mx), std::max(1, ypix(mn) - ypix(mx)), TFT_CYAN);
  }
  d.setTextDatum(top_left);
  d.drawString("-24h", x0, y0 + h + 6);
  d.setTextDatum(top_center);
  d.drawString("-12h", x0 + w / 2, y0 + h + 6);
  d.setTextDatum(top_right);
  d.drawString("now", x0 + w, y0 + h + 6);
}

void setup() {
  M5.begin();
  Serial.begin(115200);
  M5.Display.fillScreen(TFT_BLACK);
  Wire.begin(M5.Ex_I2C.getSDA(), M5.Ex_I2C.getSCL(), 100000);
  for (int i = 0; i < 1440; ++i) hist_min[i] = hist_max[i] = NAN;
  acc_min = 1e9; acc_max = -1e9;
  sd_begin();
  since = minute_start = millis();
}

void loop() {
  static uint32_t next;
  M5.update();
  set_clock_from_serial();
  if (M5.BtnA.wasPressed()) { tmin = 1e9; tmax = -1e9; since = millis(); }
  if (M5.BtnB.wasPressed()) { graph = !graph; M5.Display.fillScreen(TFT_BLACK); next = 0; graph_drawn = 0; }
  if ((int32_t)(millis() - next) < 0) return;
  next = millis() + 1000;
  if (millis() - minute_start >= 60000) { minute_start += 60000; close_minute(); }

  char big[16], line[64];
  uint16_t cfg, raw;
  if (!addr) {
    addr = find_sensor();
    if (addr && configure(addr)) return;  // first result is not ready yet; read on the next tick
    addr = 0;
    header("TMP118");
    if (!graph) show_digital("----", TFT_RED, "no sensor on Port A");
    Serial.print("no sensor. PortA:");
    for (uint8_t a = 8; a < 0x78; ++a) { Wire.beginTransmission(a); if (Wire.endTransmission() == 0) Serial.printf(" %02X", a); }
    Serial.print("  internal:");
    for (uint8_t a = 8; a < 0x78; ++a) if (M5.In_I2C.scanID(a)) Serial.printf(" %02X", a);
    Serial.println();
    return;
  }
  if (!read_reg(addr, 0x01, &cfg) || !read_reg(addr, 0x00, &raw)) {
    addr = 0;
    header("TMP118");
    if (!graph) show_digital("----", TFT_RED, "read error");
    Serial.println("read error");
    return;
  }
  // The sensor lost power and reset on its own: its result reads 0 degC until the first conversion.
  if ((cfg & CFG_MASK) != (CFG & CFG_MASK)) { configure(addr); return; }
  float t = (int16_t)raw / 128.0f;

  acc_sum += t; acc_n++;
  acc_min = std::min(acc_min, t); acc_max = std::max(acc_max, t);
  tmin = std::min(tmin, t); tmax = std::max(tmax, t);
  uint32_t m = (millis() - since) / 60000;
  snprintf(big, sizeof big, "%.2f", t);
  snprintf(line, sizeof line, "min %.2f  max %.2f  %luh%02lum", tmin, tmax, m / 60, m % 60);
  if (graph) {
    char top[16];
    snprintf(top, sizeof top, "%.2f C", t);
    header(top);
    if (graph_drawn == 0 || millis() - graph_drawn > 10000) { graph_drawn = millis() | 1; show_graph(); }
  } else {
    header("");
    show_digital(big, TFT_WHITE, line);
  }
  Serial.printf("%lu,%.3f\n", millis() / 1000, t);
}
