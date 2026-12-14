// TMP118 (TI) on Core2 Port A: SDA = G32, SCL = G33. Pull-ups to 3.3 V are on the sensor side.
// Temp_Result is register 0x00, 16-bit two's complement, 1/128 degC per LSB (datasheet SNIS237A 7.3.1).
#include <M5Unified.h>
#include <Wire.h>

static uint8_t addr;
static float tmin = 1e9, tmax = -1e9;
static uint32_t since;

static const uint16_t CFG = 0x0048;  // 1 Hz, 8x averaging (Configuration register 0x01, SNIS237A 8.1.2)
static const uint16_t CFG_MASK = 0x00CC;  // Conversion_Rate and AVG bits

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

static void show(const char* big, uint16_t color, const char* line) {
  auto& d = M5.Display;
  d.setTextColor(color, TFT_BLACK);
  d.setTextDatum(middle_center);
  d.setFont(&fonts::Font7);
  d.setTextSize(2);
  d.setTextPadding(320);
  d.drawString(big, 160, 105);
  d.setFont(&fonts::Font4);
  d.setTextSize(1);
  d.setTextSize(std::min(1.0f, 310.0f / d.textWidth(line)));  // fit 320 px
  d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  d.drawString(line, 160, 205);
}

void setup() {
  M5.begin();
  Serial.begin(115200);
  M5.Display.fillScreen(TFT_BLACK);
  Wire.begin(M5.Ex_I2C.getSDA(), M5.Ex_I2C.getSCL(), 100000);
  since = millis();
}

void loop() {
  static uint32_t next;
  M5.update();
  if (M5.BtnA.wasPressed()) { tmin = 1e9; tmax = -1e9; since = millis(); }
  if ((int32_t)(millis() - next) < 0) return;
  next = millis() + 1000;

  char big[16], line[64];
  float t;
  uint16_t cfg, raw;
  if (!addr) {
    addr = find_sensor();
    if (addr && configure(addr)) return;  // first result is not ready yet; read on the next tick
    addr = 0;
    show("----", TFT_RED, "no sensor on Port A");
    Serial.print("no sensor. PortA:");
    for (uint8_t a = 8; a < 0x78; ++a) { Wire.beginTransmission(a); if (Wire.endTransmission() == 0) Serial.printf(" %02X", a); }
    Serial.print("  internal:");
    for (uint8_t a = 8; a < 0x78; ++a) if (M5.In_I2C.scanID(a)) Serial.printf(" %02X", a);
    Serial.println();
    return;
  }
  if (!read_reg(addr, 0x01, &cfg) || !read_reg(addr, 0x00, &raw)) {
    addr = 0; show("----", TFT_RED, "read error"); Serial.println("read error"); return;
  }
  // The sensor lost power and reset on its own: its result reads 0 degC until the first conversion.
  if ((cfg & CFG_MASK) != (CFG & CFG_MASK)) { configure(addr); return; }
  t = (int16_t)raw / 128.0f;

  if (t < tmin) tmin = t;
  if (t > tmax) tmax = t;
  uint32_t m = (millis() - since) / 60000;
  snprintf(big, sizeof big, "%.2f", t);
  snprintf(line, sizeof line, "min %.2f  max %.2f  %luh%02lum", tmin, tmax, m / 60, m % 60);
  show(big, TFT_WHITE, line);
  Serial.printf("%lu,%.3f\n", millis() / 1000, t);
}
