#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <NimBLEDevice.h>

// ---------- Config ----------
static const char* SOFTAP_SSID = "Mijia-AP";
static const char* SOFTAP_PASS = "mijia123"; // 8+ chars

// ---------- Data Model ----------
struct SensorReading {
  bool valid;
  int16_t temperature_c_x100;  // e.g., 2356 -> 23.56 C
  uint16_t humidity_x100;      // e.g., 4588 -> 45.88 %
  uint16_t battery_mv;         // optional
  uint8_t battery_percent;     // optional
  int rssi;
  uint32_t last_update_ms;
  NimBLEAddress address;
};

static SensorReading g_latest = {
  false, 0, 0, 0, 0, 0, 0, NimBLEAddress("00:00:00:00:00:00")
};

// ---------- HTTP ----------
WebServer server(80);

static String htmlPage() {
  String html;
  html.reserve(1024);
  html += F("<!doctype html><html><head><meta charset='utf-8'>");
  html += F("<meta name='viewport' content='width=device-width,initial-scale=1'>");
  html += F("<title>Mijia Weather</title>");
  html += F("<style>body{font-family:sans-serif;margin:16px} .card{padding:12px;border:1px solid #ccc;border-radius:8px;max-width:360px} .muted{color:#666}</style>");
  html += F("</head><body><h2>Mijia Weather</h2><div class='card'>");
  if (g_latest.valid) {
    html += F("<div><b>MAC:</b> ");
    html += g_latest.address.toString().c_str();
    html += F("</div><div><b>Temperature:</b> ");
    html += String(g_latest.temperature_c_x100 / 100.0f, 2);
    html += F(" °C</div><div><b>Humidity:</b> ");
    html += String(g_latest.humidity_x100 / 100.0f, 2);
    html += F(" %</div>");
    if (g_latest.battery_mv || g_latest.battery_percent) {
      html += F("<div><b>Battery:</b> ");
      if (g_latest.battery_percent) {
        html += String(g_latest.battery_percent);
        html += F("% ");
      }
      if (g_latest.battery_mv) {
        html += String(g_latest.battery_mv);
        html += F(" mV");
      }
      html += F("</div>");
    }
    html += F("<div class='muted'>RSSI: ");
    html += String(g_latest.rssi);
    html += F(" dBm</div>");
    html += F("<div class='muted'>Updated: ");
    html += String((millis() - g_latest.last_update_ms) / 1000);
    html += F("s ago</div>");
  } else {
    html += F("<div>No Mijia data yet. Scanning...</div>");
  }
  html += F("</div><p class='muted'>This page refreshes every 5s.</p>");
  html += F("<script>setTimeout(()=>location.reload(),5000)</script>");
  html += F("</body></html>");
  return html;
}

static void handleRoot() { server.send(200, "text/html", htmlPage()); }
static void handleJson() {
  String json = F("{");
  if (g_latest.valid) {
    json += F("\"mac\":\"");
    json += g_latest.address.toString().c_str();
    json += F("\",\"temperature_c\":");
    json += String(g_latest.temperature_c_x100 / 100.0f, 2);
    json += F(",\"humidity_pct\":");
    json += String(g_latest.humidity_x100 / 100.0f, 2);
    json += F(",\"battery_mv\":");
    json += String(g_latest.battery_mv);
    json += F(",\"battery_pct\":");
    json += String(g_latest.battery_percent);
    json += F(",\"rssi\":");
    json += String(g_latest.rssi);
    json += F(",\"age_ms\":");
    json += String(millis() - g_latest.last_update_ms);
  }
  json += F("}");
  server.send(200, "application/json", json);
}

// ---------- BLE Parsing ----------

// Helper to extract little-endian values safely
static bool read_le_int16(const uint8_t* data, size_t len, size_t offset, int16_t& out) {
  if (offset + 2 > len) return false;
  out = (int16_t)((data[offset + 1] << 8) | data[offset]);
  return true;
}

static bool read_le_uint16(const uint8_t* data, size_t len, size_t offset, uint16_t& out) {
  if (offset + 2 > len) return false;
  out = (uint16_t)((data[offset + 1] << 8) | data[offset]);
  return true;
}

// Parse ATC (custom) format in manufacturer data from Mijia flashed with ATC firmware
// Structure (common variant): 0x1A 0x18 0x... [temp(2)][hum(2)][bat_mv(2)][bat_pct(1)] ...
static bool parseATC(NimBLEAdvertisedDevice* dev, SensorReading& outReading) {
  if (!dev->haveManufacturerData()) return false;
  std::string m = dev->getManufacturerData();
  const uint8_t* p = (const uint8_t*)m.data();
  size_t n = m.size();
  // Quick heuristic: ATC often starts with 0x1A 0x18 or contains "ATC"
  if (n < 7) return false;
  // Portable substring search for "ATC"
  bool hasATC = false;
  if (n >= 3) {
    for (size_t i = 0; i + 3 <= n; ++i) {
      if (p[i] == 'A' && p[i + 1] == 'T' && p[i + 2] == 'C') { hasATC = true; break; }
    }
  }
  bool looksATC = (p[0] == 0x1A && p[1] == 0x18) || hasATC;
  if (!looksATC) return false;

  // Try common offsets used by ATC advertising variations
  // We'll scan for plausible temp/hum fields
  int16_t tempX100 = 0;
  uint16_t humX100 = 0;
  uint16_t batMv = 0;
  uint8_t batPct = 0;
  bool gotTemp = false, gotHum = false;

  for (size_t i = 0; i + 2 <= n; ++i) {
    // Heuristic: look for temperature range -4000..6000 (i.e., -40..60 C)
    int16_t tmp;
    if (read_le_int16(p, n, i, tmp)) {
      if (tmp > -4000 && tmp < 6000) {
        // Check next humidity
        uint16_t hum;
        if (read_le_uint16(p, n, i + 2, hum)) {
          if (hum <= 10000) { // 0..100.00%
            tempX100 = tmp;
            humX100 = hum;
            gotTemp = gotHum = true;
            // Optional battery after
            if (i + 6 <= n) read_le_uint16(p, n, i + 4, batMv);
            if (i + 7 <= n) batPct = p[i + 6];
            break;
          }
        }
      }
    }
  }

  if (!(gotTemp && gotHum)) return false;

  outReading.valid = true;
  outReading.temperature_c_x100 = tempX100;
  outReading.humidity_x100 = humX100;
  outReading.battery_mv = batMv;
  outReading.battery_percent = batPct;
  outReading.address = dev->getAddress();
  outReading.rssi = dev->getRSSI();
  outReading.last_update_ms = millis();
  return true;
}

// Parse unencrypted Xiaomi Mi Beacon (service data 0xFE95) temperature/humidity
static bool parseMiBeacon(NimBLEAdvertisedDevice* dev, SensorReading& outReading) {
  if (!dev->haveServiceData()) return false;
  const uint16_t FE95 = 0xFE95;
  int sdCount = dev->getServiceDataCount();
  if (sdCount <= 0) return false;
  std::string s;
  bool found = false;
  for (int i = 0; i < sdCount; ++i) {
    NimBLEUUID u = dev->getServiceDataUUID(i);
    if (u.equals(NimBLEUUID((uint16_t)FE95))) {
      s = dev->getServiceData(i);
      found = true;
      break;
    }
  }
  if (!found) return false;
  const uint8_t* d = (const uint8_t*)s.data();
  size_t l = s.size();
  if (l < 5) return false;

  // Mi Beacon frame format varies. For unencrypted, data objects follow TLV inside.
  // We'll search for temperature (0x04), humidity (0x06), or combined temp+hum (0x0D)
  int16_t tempX10 = INT16_MIN; // degrees * 10
  uint16_t humX10 = UINT16_MAX;

  // Start scanning after header (skip first 5-11 bytes heuristically)
  size_t start = 5;
  if (l > 11) start = 11; // many frames have 11 bytes header
  for (size_t i = start; i + 3 <= l; ) {
    uint8_t objType = d[i++];
    uint8_t objLen  = d[i++];
    if (i + objLen > l) break;
    const uint8_t* v = &d[i];
    // Types per reverse-engineered docs
    if (objType == 0x04 && objLen == 2) {
      int16_t t = (int16_t)((v[0]) | (v[1] << 8));
      tempX10 = t; // 0.1 C
    } else if (objType == 0x06 && objLen == 2) {
      uint16_t h = (uint16_t)((v[0]) | (v[1] << 8));
      humX10 = h; // 0.1 %
    } else if (objType == 0x0D && objLen == 4) {
      int16_t t = (int16_t)((v[0]) | (v[1] << 8));
      uint16_t h = (uint16_t)((v[2]) | (v[3] << 8));
      tempX10 = t;
      humX10 = h;
    }
    i += objLen;
  }

  if (tempX10 == INT16_MIN && humX10 == UINT16_MAX) return false;

  if (tempX10 != INT16_MIN) {
    outReading.temperature_c_x100 = (int16_t)(tempX10 * 10); // to x100
  }
  if (humX10 != UINT16_MAX) {
    outReading.humidity_x100 = (uint16_t)(humX10 * 10); // to x100
  }
  outReading.valid = true;
  outReading.address = dev->getAddress();
  outReading.rssi = dev->getRSSI();
  outReading.last_update_ms = millis();
  return true;
}

class MijiaScanCallbacks : public NimBLEAdvertisedDeviceCallbacks {
  void onResult(NimBLEAdvertisedDevice* advertisedDevice) override {
    SensorReading r;
    memset(&r, 0, sizeof(r));
    r.valid = false;
    // Try ATC first, then Mi Beacon
    if (parseATC(advertisedDevice, r) || parseMiBeacon(advertisedDevice, r)) {
      g_latest = r;
    }
  }
};

// ---------- Setup ----------
static void startAP() {
  WiFi.mode(WIFI_AP);
  WiFi.softAP(SOFTAP_SSID, SOFTAP_PASS);
  IPAddress ip = WiFi.softAPIP();
  Serial.print("AP IP: ");
  Serial.println(ip);

  server.on("/", handleRoot);
  server.on("/json", handleJson);
  server.begin();
}

static void startBLE() {
  NimBLEDevice::init("ESP32-Mijia");
  NimBLEDevice::setPower(ESP_PWR_LVL_P7); // moderate power
  NimBLEScan* pScan = NimBLEDevice::getScan();
  pScan->setAdvertisedDeviceCallbacks(new MijiaScanCallbacks(), true);
  pScan->setActiveScan(true);
  pScan->setInterval(97);
  pScan->setWindow(37);
  pScan->setDuplicateFilter(true);
  pScan->start(0, nullptr, false); // continuous
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("Booting...");
  startAP();
  startBLE();
}

void loop() {
  server.handleClient();
  delay(2);
}

