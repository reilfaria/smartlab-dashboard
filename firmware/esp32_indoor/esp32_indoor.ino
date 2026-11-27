/*
  SmartLab Lab APEL UNTIRTA - ESP32 INDOOR (PM2.5 + SGP30 + AHT21)
  Wiring ZH03B : VCC->5V, GND->GND, TXD sensor->GPIO16, RXD sensor->GPIO17
  Wiring SGP30 : VCC->3V3, GND->GND, SDA->GPIO22, SCL->GPIO21          (I2C bus 0 / Wire)
  Wiring AHT21 : modul ENS160+AHT21, dipakai AHT21-nya saja (ENS160 rusak, dibiarkan)
                 VIN->3V3 (atau 5V kalau modul punya regulator), GND->GND,
                 SDA->GPIO18, SCL->GPIO19                               (I2C bus 1 / Wire1)
  Library      : tidak perlu library tambahan (Wire + Preferences bawaan Arduino-ESP32)

  Data yang dikirim ke Raspi (POST /indoor):
    temp_in, hum_in  -> dari AHT21
    eco2 (ppm), tvoc (ppb) -> dari SGP30
    aqi (1..5)       -> dihitung dari TVOC (level UBA: <=65, <=220, <=660, <=2200, >2200 ppb)
    ens_status       -> 0 normal, 1 pemanasan (15 detik pertama), 2 kalibrasi awal (12 jam pertama)
    pm25             -> dari ZH03B

  Catatan SGP30:
  - eCO2 SGP30 adalah ESTIMASI dari gas H2/VOC, bukan pengukuran CO2 langsung (NDIR).
  - SGP30 wajib diukur tepat tiap 1 detik supaya algoritma baseline-nya benar, makanya
    pembacaannya jalan di task terpisah, tidak ikut loop utama (yang lambat karena PM2.5 & HTTP).
  - 15 detik pertama nilainya selalu 400 ppm / 0 ppb (pemanasan).
  - Pemakaian pertama butuh +-12 jam sampai baseline stabil. Baseline disimpan ke flash
    tiap 1 jam, jadi setelah ESP32 restart tidak mulai dari nol lagi.
*/

#include <WiFi.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <Wire.h>
#include <Preferences.h>
#include <HardwareSerial.h>
#include <math.h>

// ---------- pin ----------
#define SGP_SDA_PIN 22   // SGP30 -> Wire
#define SGP_SCL_PIN 21
#define AHT_SDA_PIN 18   // AHT21 -> Wire1 (jalur I2C kedua)
#define AHT_SCL_PIN 19
#define PM_RX_PIN 16
#define PM_TX_PIN 17
HardwareSerial pmSerial(2);

// ---------- kalibrasi AHT21 ----------
const float TEMP_OFFSET_C  = 0.0;   // contoh: -2.0 kalau AHT21 terbaca 2 C lebih tinggi
const float HUM_OFFSET_PCT = 0.0;

// ---------- jaringan ----------
const char* WIFI_SSID      = "UNTIRTA";
const char* WIFI_PASSWORD  = "untirtajawara";
const char* RASPI_HOST     = "labapel";                          // hostname Raspi -> labapel.local
const char* RASPI_FALLBACK = "http://10.17.149.177:5000/indoor"; // cadangan kalau pencarian nama gagal
const char* API_KEY        = "labapel123";

const unsigned long SEND_INTERVAL_MS = 2000;

String raspiUrl = RASPI_FALLBACK;

// ================= AHT21 =================
const uint8_t AHT_ADDR = 0x38;
bool ahtOK = false;

bool ahtInit() {
  Wire1.beginTransmission(AHT_ADDR);
  if (Wire1.endTransmission() != 0) {
    Serial.println("AHT21 : tidak terdeteksi di 0x38");
    return false;
  }
  delay(40);
  if (Wire1.requestFrom((int)AHT_ADDR, 1) != 1) return false;
  uint8_t status = Wire1.read();
  if (!(status & 0x08)) {          // belum terkalibrasi -> kirim perintah init
    Wire1.beginTransmission(AHT_ADDR);
    Wire1.write(0xBE); Wire1.write(0x08); Wire1.write(0x00);
    Wire1.endTransmission();
    delay(20);
  }
  Serial.println("AHT21 : OK (0x38)");
  return true;
}

bool ahtRead(float& tempC, float& rh) {
  Wire1.beginTransmission(AHT_ADDR);
  Wire1.write(0xAC); Wire1.write(0x33); Wire1.write(0x00);
  if (Wire1.endTransmission() != 0) return false;
  delay(80);

  uint8_t b[7];
  uint8_t tries = 0;
  do {
    if (Wire1.requestFrom((int)AHT_ADDR, 7) != 7) return false;
    for (uint8_t i = 0; i < 7; i++) b[i] = Wire1.read();
    if (!(b[0] & 0x80)) break;     // bit 7 = busy
    delay(10);
  } while (++tries < 10);
  if (b[0] & 0x80) return false;

  uint32_t rawH = ((uint32_t)b[1] << 12) | ((uint32_t)b[2] << 4) | (b[3] >> 4);
  uint32_t rawT = ((uint32_t)(b[3] & 0x0F) << 16) | ((uint32_t)b[4] << 8) | b[5];
  rh    = rawH * 100.0f / 1048576.0f;
  tempC = rawT * 200.0f / 1048576.0f - 50.0f;
  return true;
}

// ================= SGP30 =================
const uint8_t SGP_ADDR = 0x58;
const unsigned long SGP_EARLY_PHASE_MS  = 12UL * 3600UL * 1000UL;  // 12 jam
const unsigned long SGP_SAVE_BASELINE_MS = 3600UL * 1000UL;        // simpan baseline tiap 1 jam
Preferences prefs;

volatile bool     sgpOK = false;
volatile uint16_t sgpEco2 = 0, sgpTvoc = 0;
volatile unsigned long sgpLastOkMs = 0;      // waktu terakhir pengukuran sukses
volatile uint16_t sgpAbsHumidity = 0;        // kompensasi kelembapan dari AHT21 (format 8.8 g/m3)
unsigned long sgpInitMs = 0;
bool sgpHadBaseline = false;

uint8_t sgpCrc(const uint8_t* data, uint8_t len) {
  uint8_t crc = 0xFF;
  for (uint8_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; b++) crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : (crc << 1);
  }
  return crc;
}

// kirim perintah 16-bit + (opsional) beberapa word data, masing-masing diikuti CRC
bool sgpCommand(uint16_t cmd, const uint16_t* words = nullptr, uint8_t nWords = 0) {
  Wire.beginTransmission(SGP_ADDR);
  Wire.write(cmd >> 8); Wire.write(cmd & 0xFF);
  for (uint8_t i = 0; i < nWords; i++) {
    uint8_t w[2] = { (uint8_t)(words[i] >> 8), (uint8_t)(words[i] & 0xFF) };
    Wire.write(w[0]); Wire.write(w[1]); Wire.write(sgpCrc(w, 2));
  }
  return Wire.endTransmission() == 0;
}

// baca beberapa word (tiap word 2 byte + CRC), hasil false kalau CRC salah
bool sgpReadWords(uint16_t* out, uint8_t nWords) {
  uint8_t len = nWords * 3;
  if (Wire.requestFrom((int)SGP_ADDR, (int)len) != len) return false;
  for (uint8_t i = 0; i < nWords; i++) {
    uint8_t w[2] = { (uint8_t)Wire.read(), (uint8_t)Wire.read() };
    if (Wire.read() != sgpCrc(w, 2)) return false;
    out[i] = ((uint16_t)w[0] << 8) | w[1];
  }
  return true;
}

bool sgpInit() {
  uint16_t serial[3];
  if (!sgpCommand(0x3682)) {                     // get_serial_id
    Serial.println("SGP30 : tidak terdeteksi di 0x58");
    return false;
  }
  delay(1);
  if (!sgpReadWords(serial, 3)) return false;
  if (!sgpCommand(0x2003)) return false;          // iaq_init
  delay(10);
  sgpInitMs = millis();

  // pulihkan baseline tersimpan supaya tidak kalibrasi ulang dari nol
  prefs.begin("sgp30", true);
  uint16_t bEco2 = prefs.getUShort("eco2", 0), bTvoc = prefs.getUShort("tvoc", 0);
  prefs.end();
  sgpHadBaseline = false;
  if (bEco2 && bTvoc) {
    uint16_t words[2] = { bTvoc, bEco2 };         // urutan sesuai datasheet: TVOC dulu, lalu eCO2
    if (sgpCommand(0x201E, words, 2)) {           // set_iaq_baseline
      sgpHadBaseline = true;
      Serial.printf("SGP30 : baseline dipulihkan (eCO2 0x%04X, TVOC 0x%04X)\n", bEco2, bTvoc);
    }
    delay(10);
  }
  Serial.printf("SGP30 : OK (serial %04X%04X%04X)\n", serial[0], serial[1], serial[2]);
  return true;
}

void sgpSaveBaseline() {
  uint16_t b[2];
  if (!sgpCommand(0x2015)) return;                // get_iaq_baseline
  delay(10);
  if (!sgpReadWords(b, 2)) return;                // b[0] = eCO2, b[1] = TVOC
  prefs.begin("sgp30", false);
  prefs.putUShort("eco2", b[0]);
  prefs.putUShort("tvoc", b[1]);
  prefs.end();
  Serial.printf("SGP30 : baseline disimpan (eCO2 0x%04X, TVOC 0x%04X)\n", b[0], b[1]);
}

// kelembapan absolut (g/m3) dari suhu & RH, format 8.8 fixed point untuk SGP30
uint16_t absHumidity(float tempC, float rh) {
  float ah = 216.7f * ((rh / 100.0f) * 6.112f * expf((17.62f * tempC) / (243.12f + tempC)) / (273.15f + tempC));
  if (ah <= 0 || ah > 255) return 0;
  return (uint16_t)(ah * 256.0f);
}

// task: ukur SGP30 tepat tiap 1 detik, terpisah dari loop utama
void sgpTask(void*) {
  TickType_t lastWake = xTaskGetTickCount();
  uint16_t appliedHum = 0;
  unsigned long lastSave = millis(), lastRetry = 0;
  for (;;) {
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(1000));

    if (!sgpOK) {                                  // coba deteksi ulang tiap 30 detik
      if (millis() - lastRetry > 30000UL) { lastRetry = millis(); sgpOK = sgpInit(); }
      continue;
    }

    if (sgpAbsHumidity && sgpAbsHumidity != appliedHum) {
      uint16_t h = sgpAbsHumidity;
      if (sgpCommand(0x2061, &h, 1)) appliedHum = h;   // set_absolute_humidity
      delay(10);
    }

    uint16_t v[2];
    bool ok = sgpCommand(0x2008);                  // measure_iaq
    if (ok) { delay(12); ok = sgpReadWords(v, 2); }
    if (ok) {
      sgpEco2 = v[0];
      sgpTvoc = v[1];
      sgpLastOkMs = millis();
    }

    // simpan baseline tiap jam, setelah lewat masa kalibrasi awal (atau kalau baseline lama dipakai)
    bool baselineReady = sgpHadBaseline || millis() - sgpInitMs > SGP_EARLY_PHASE_MS;
    if (ok && baselineReady && millis() - lastSave > SGP_SAVE_BASELINE_MS) {
      sgpSaveBaseline();
      lastSave = millis();
    }

    if (!ok && millis() - sgpLastOkMs > 10000UL) {
      Serial.println("SGP30 : gagal dibaca, coba deteksi ulang");
      sgpOK = false;
    }
  }
}

uint8_t aqiFromTvoc(uint16_t tvoc) {              // level UBA (Jerman), sama seperti AQI ENS160
  if (tvoc <= 65) return 1;
  if (tvoc <= 220) return 2;
  if (tvoc <= 660) return 3;
  if (tvoc <= 2200) return 4;
  return 5;
}

// ================= WiFi / Raspi =================
void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Menyambung ke WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(400);
    Serial.print(".");
  }
  Serial.println();
  Serial.print("Tersambung, IP ESP32 indoor: ");
  Serial.println(WiFi.localIP());
}

bool resolveRaspi() {
  IPAddress ip = MDNS.queryHost(RASPI_HOST, 3000);
  if ((uint32_t)ip == 0) {
    Serial.println("Nama Raspi belum ketemu lewat mDNS, pakai alamat terakhir: " + raspiUrl);
    return false;
  }
  raspiUrl = "http://" + ip.toString() + ":5000/indoor";
  Serial.println("Raspi ketemu di: " + raspiUrl);
  return true;
}

// ================= ZH03B PM2.5 =================
bool readPM25(int &pm25Out, unsigned long timeoutMs = 1500) {
  unsigned long deadline = millis() + timeoutMs;
  while (millis() < deadline) {
    if (pmSerial.available() < 1) continue;
    if (pmSerial.read() != 0x42) continue;

    unsigned long b1Deadline = millis() + 50;
    while (pmSerial.available() < 1 && millis() < b1Deadline) { }
    if (pmSerial.available() < 1 || pmSerial.read() != 0x4D) continue;

    uint8_t rest[30];
    int got = 0;
    unsigned long restDeadline = millis() + 200;
    while (got < 30 && millis() < restDeadline) {
      if (pmSerial.available()) rest[got++] = pmSerial.read();
    }
    if (got < 30) continue;

    uint16_t checksum = 0x42 + 0x4D;
    for (int i = 0; i < 28; i++) checksum += rest[i];
    uint16_t recvChecksum = (rest[28] << 8) | rest[29];
    if (checksum != recvChecksum) continue;

    pm25Out = (rest[4] << 8) | rest[5];
    return true;
  }
  return false;
}

// ================= Arduino =================
void setup() {
  Serial.begin(115200);
  delay(500);
  Wire.begin(SGP_SDA_PIN, SGP_SCL_PIN);
  Wire.setClock(100000);
  Wire1.begin(AHT_SDA_PIN, AHT_SCL_PIN);
  Wire1.setClock(100000);

  ahtOK = ahtInit();
  sgpOK = sgpInit();
  xTaskCreatePinnedToCore(sgpTask, "sgp30", 4096, nullptr, 2, nullptr, 1);

  pmSerial.begin(9600, SERIAL_8N1, PM_RX_PIN, PM_TX_PIN);
  connectWiFi();
  MDNS.begin("esp32-indoor");
  resolveRaspi();
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
    resolveRaspi();
  }

  float temp = NAN, hum = NAN;
  if (!ahtOK) ahtOK = ahtInit();                 // coba init ulang kalau modul sempat lepas
  bool ahtReadOk = ahtOK && ahtRead(temp, hum);
  if (ahtReadOk) {
    sgpAbsHumidity = absHumidity(temp, hum);      // kompensasi SGP30 pakai nilai mentah
    temp += TEMP_OFFSET_C;
    hum  = constrain(hum + HUM_OFFSET_PCT, 0.0f, 100.0f);
  }

  // data SGP30 dianggap valid kalau ada pengukuran sukses dalam 5 detik terakhir
  bool sgpReadOk = sgpOK && sgpLastOkMs && millis() - sgpLastOkMs < 5000UL;
  uint16_t eco2 = sgpEco2, tvoc = sgpTvoc;
  uint8_t aqi = aqiFromTvoc(tvoc);
  uint8_t status = 0;
  if (millis() - sgpInitMs < 15000UL) status = 1;                                   // pemanasan
  else if (!sgpHadBaseline && millis() - sgpInitMs < SGP_EARLY_PHASE_MS) status = 2; // kalibrasi awal

  int pm25 = -1;
  bool pmOk = readPM25(pm25);

  if (ahtReadOk || sgpReadOk || pmOk) {
    HTTPClient http;
    http.begin(raspiUrl);
    http.setTimeout(3000);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("X-API-KEY", API_KEY);

    String payload = "{";
    payload += "\"temp_in\":"    + (ahtReadOk ? String(temp, 1) : String("null")) + ",";
    payload += "\"hum_in\":"     + (ahtReadOk ? String(hum, 1)  : String("null")) + ",";
    payload += "\"eco2\":"       + (sgpReadOk ? String(eco2)    : String("null")) + ",";
    payload += "\"tvoc\":"       + (sgpReadOk ? String(tvoc)    : String("null")) + ",";
    payload += "\"aqi\":"        + (sgpReadOk ? String(aqi)     : String("null")) + ",";
    payload += "\"ens_status\":" + (sgpReadOk ? String(status)  : String("null")) + ",";
    payload += "\"pm25\":"       + (pmOk      ? String(pm25)    : String("null"));
    payload += "}";

    int httpCode = http.POST(payload);
    Serial.printf("Kirim -> suhu=%.1fC lembap=%.1f%% eCO2=%u TVOC=%u AQI=%u st=%u sgp=%s pm25=%d  HTTP=%d\n",
                  temp, hum, eco2, tvoc, aqi, status, sgpReadOk ? "ok" : "gagal", pm25, httpCode);
    http.end();

    if (httpCode <= 0) resolveRaspi();
  } else {
    Serial.println("AHT21, SGP30, dan PM2.5 semua gagal baca, skip kirim siklus ini");
  }

  delay(SEND_INTERVAL_MS);
}
