// Xiaomi S400 scale -> BTHome v2 bridge (example firmware).
// Listens on the scale's internal UART between the Chipsea CSU18M91 (measuring MCU) and the
// Xiaomi BLE module, and broadcasts weight and the raw impedance frame as unencrypted BTHome v2.
// The ESP only listens; the Xiaomi module stays in place and keeps working.
//
// UART 115200 8N1, 3.3 V, idle high. Frame: hdr len cmd data... chk
//   len = total bytes, chk = 0xFF - (sum of all bytes before it)
//   Chipsea -> module frames start with 0x0A, module -> Chipsea frames with 0xA0.
//   0A 08 02 w3 w2 w1 w0 chk   live weight, uint32 big-endian, 0.1 kg
//   0A 08 01 h1 h0 l1 l0 chk   impedance, two uint16 big-endian, 0.1 ohm (sent as BTHome raw)
//   0A 05 08 01 E7             session end
//   0A/04/10 commands          handshake (ignored)
// PIN_MCU = Chipsea TX, PIN_BLE = module TX (only logged, useful for debugging).
#include <Arduino.h>
#include <BLEDevice.h>
#include <esp_sleep.h>

static const uint32_t IDLE_MS = 20000;          // no frame for this long -> deep sleep
static const uint32_t ADV_AFTER_END_MS = 5000;  // keep advertising after the session end

RTC_DATA_ATTR uint8_t pid = 0;

#ifdef XIAO_C6
HardwareSerial UartA(0), UartB(1);
#else
HardwareSerial &UartA = Serial1, &UartB = Serial2;
#endif
struct Rx { HardwareSerial *s; const char *name; uint8_t buf[64]; uint8_t n; uint32_t last; };
Rx ch[2] = {{&UartA, "MCU", {}, 0, 0}, {&UartB, "BLE", {}, 0, 0}};

uint32_t lastActivity = 0, endAt = 0;
uint32_t lastWeight = 0, stableWeight = 0;      // 0.1 kg
uint32_t hist[3] = {0, 0, 0}; uint8_t histN = 0;
uint8_t other[16]; uint8_t otherLen = 0;
bool dirty = false, bleUp = false;
BLEAdvertising *adv = nullptr;

static void advertise() {
  if (!bleUp) {
    BLEDevice::init("s400-bthome");
    adv = BLEDevice::getAdvertising();
    BLEAdvertisementData sr; sr.setName("s400-bthome");
    adv->setScanResponseData(sr);
    adv->setMinInterval(0x50); adv->setMaxInterval(0xA0);   // 50-100 ms
    bleUp = true;
  }
  uint32_t w = stableWeight ? stableWeight : lastWeight;
  uint8_t p[31]; int i = 0;
  p[i++] = 0x02; p[i++] = 0x01; p[i++] = 0x06;                   // flags
  int lenPos = i++; p[i++] = 0x16; p[i++] = 0xD2; p[i++] = 0xFC;  // service data, UUID 0xFCD2
  p[i++] = 0x40;                                                  // BTHome v2, unencrypted
  p[i++] = 0x00; p[i++] = ++pid;                                  // packet id
  uint16_t cg = w * 10;                                           // 0.01 kg
  p[i++] = 0x06; p[i++] = cg & 0xFF; p[i++] = cg >> 8;            // mass (kg)
  if (otherLen && i + 2 + otherLen <= 31) {                       // raw: last non-weight frame
    p[i++] = 0x54; p[i++] = otherLen; memcpy(p + i, other, otherLen); i += otherLen;
  }
  p[lenPos] = i - lenPos - 1;
  BLEAdvertisementData d; d.addData((char *)p, i);
  adv->stop(); adv->setAdvertisementData(d); adv->start();
  Serial.printf("%9lu adv pid=%u weight=%.1f stable=%.1f raw=%u\n", (unsigned long)millis(), pid,
                lastWeight / 10.0, stableWeight / 10.0, otherLen);
}

static void weight(uint32_t v) {
  if (!v) { histN = 0; return; }
  lastWeight = v;
  hist[0] = hist[1]; hist[1] = hist[2]; hist[2] = v; if (histN < 3) histN++;
  if (histN == 3) {   // three readings in a row within 0.2 kg -> stable
    uint32_t lo = min(hist[0], min(hist[1], hist[2])), hi = max(hist[0], max(hist[1], hist[2]));
    if (hi - lo <= 2) stableWeight = (hist[0] + hist[1] + hist[2] + 1) / 3;
  }
  dirty = true;
}

static void handle(Rx &r) {
  uint8_t sum = 0; for (int i = 0; i < r.n - 1; i++) sum += r.buf[i];
  bool ok = r.n >= 4 && r.buf[1] == r.n && (uint8_t)(0xFF - sum) == r.buf[r.n - 1];
  Serial.printf("%9lu %s %s", (unsigned long)millis(), r.name, ok ? "ok " : "?? ");
  for (int i = 0; i < r.n; i++) Serial.printf(" %02X", r.buf[i]);
  Serial.println();
  if (ok && r.buf[0] == 0x0A) {
    lastActivity = millis();
    uint8_t cmd = r.buf[2];
    if (cmd == 0x02 && r.n == 8) {
      weight((uint32_t)r.buf[3] << 24 | (uint32_t)r.buf[4] << 16 | r.buf[5] << 8 | r.buf[6]);
    } else if (cmd == 0x08) {
      endAt = millis(); dirty = true;
    } else if (cmd != 0x04 && cmd != 0x0A && cmd != 0x10) {   // impedance and anything unknown
      otherLen = min((int)r.n, 16); memcpy(other, r.buf, otherLen); dirty = true;
    }
  }
  r.n = 0;
}

static void goToSleep(const char *why) {
  Serial.printf("%9lu sleep (%s)\n", (unsigned long)millis(), why);
  Serial.flush();
  if (bleUp) adv->stop();
#ifdef XIAO_C6
  esp_sleep_enable_ext1_wakeup(1ULL << PIN_MCU, ESP_EXT1_WAKEUP_ANY_LOW);  // start bit pulls the line low
#else
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_MCU, 0);
#endif
  esp_deep_sleep_start();
}

void setup() {
  setCpuFrequencyMhz(80);
#ifdef XIAO_C6
  pinMode(3, OUTPUT); digitalWrite(3, LOW);    // RF switch on
  pinMode(14, OUTPUT); digitalWrite(14, LOW);  // built-in antenna
#endif
  UartA.begin(115200, SERIAL_8N1, PIN_MCU, -1);
  UartB.begin(115200, SERIAL_8N1, PIN_BLE, -1);
  Serial.begin(115200);
  lastActivity = millis();
}

void loop() {
  for (auto &r : ch) {
    while (r.s->available()) {
      uint8_t b = r.s->read();
      if (r.n == 0 && b != 0x0A && b != 0xA0) continue;     // line noise, break bytes at power-up
      if (r.n < sizeof(r.buf)) r.buf[r.n++] = b;
      r.last = millis();
      if (r.n >= 2 && r.n == r.buf[1]) handle(r);
    }
    if (r.n && millis() - r.last > 20) handle(r);
  }
  if (dirty) { dirty = false; advertise(); }
#ifndef S400_PROBE   // the "probe" build stays awake for finding the pads
  uint32_t now = millis();
  if (now - lastActivity > IDLE_MS) goToSleep("idle");
  if (endAt && now - endAt > ADV_AFTER_END_MS && now - lastActivity > ADV_AFTER_END_MS) goToSleep("session end");
#endif
  delay(2);
}
