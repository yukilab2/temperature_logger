// TMP118 (TI) on Core2 Port A: SDA = G32, SCL = G33. Pull-ups to 3.3 V are on the sensor side.
// Temp_Result is register 0x00, 16-bit two's complement, 1/128 degC per LSB (datasheet SNIS237A 7.3.1).
#include <M5Unified.h>
#include <Wire.h>

static uint8_t addr;
static float tmin = 1e9, tmax = -1e9;
static uint32_t since;

static uint8_t find_sensor() {
  for (uint8_t a = 0x48; a <= 0x4B; ++a) {  // TMP118A..D
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) return a;
  }
  return 0;
}

static bool read_temp(float* t) {
  Wire.beginTransmission(addr);
  Wire.write(0x00);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(addr, (uint8_t)2) != 2) return false;
  int16_t raw = (int16_t)((Wire.read() << 8) | Wire.read());
  *t = raw / 128.0f;
  return true;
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
  if (!addr) addr = find_sensor();
  if (!addr) {
    show("----", TFT_RED, "no sensor on Port A");
    Serial.print("no sensor. PortA:");
    for (uint8_t a = 8; a < 0x78; ++a) { Wire.beginTransmission(a); if (Wire.endTransmission() == 0) Serial.printf(" %02X", a); }
    Serial.print("  internal:");
    for (uint8_t a = 8; a < 0x78; ++a) if (M5.In_I2C.scanID(a)) Serial.printf(" %02X", a);
    Serial.println();
    return;
  }
  if (!read_temp(&t)) { addr = 0; show("----", TFT_RED, "read error"); Serial.println("read error"); return; }

  if (t < tmin) tmin = t;
  if (t > tmax) tmax = t;
  uint32_t m = (millis() - since) / 60000;
  snprintf(big, sizeof big, "%.2f", t);
  snprintf(line, sizeof line, "min %.2f  max %.2f  %luh%02lum", tmin, tmax, m / 60, m % 60);
  show(big, TFT_WHITE, line);
  Serial.printf("%lu,%.3f\n", millis() / 1000, t);
}
