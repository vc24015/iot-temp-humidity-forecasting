#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <DHT.h>
#include <esp_task_wdt.h>
#include <time.h>

// ============================================================
// USER CONFIGURATION (EDIT THESE 3 LINES)
// ============================================================
const char* WIFI_SSID = "";
const char* WIFI_PASS = "";
const char* GAS_URL   = "https://script.google.com/macros/s/AKfycbwUO2YMErUmMl6W8ByrZaSnovcwPCixdp4E8X-x9lx3J5Ws_fsUHrBZLMT4joohc5YGXw/exec"; // Must end in /exec

// ============================================================
// HARDWARE & SENSOR SETTINGS
// ============================================================
#define DHTPIN   4
#define DHTTYPE  DHT11    // Change to DHT22 if using a DHT22 sensor
#define LED_PIN  2        // Built-in status LED on most ESP32 boards

// Matches DHT11 validation limits in Code.gs (DHT22: -40..80 and 0..100)
const float TEMP_MIN = 0.0;
const float TEMP_MAX = 50.0;
const float HUM_MIN  = 20.0;
const float HUM_MAX  = 90.0;

// ============================================================
// NTP TIME SETTINGS (Malaysia Time = UTC+8, no DST)
// ============================================================
const long   GMT_OFFSET_SEC      = 8 * 3600;
const int    DAYLIGHT_OFFSET_SEC = 0;
const char*  NTP_SERVER_1        = "pool.ntp.org";
const char*  NTP_SERVER_2        = "time.nist.gov";
const time_t VALID_EPOCH_MIN     = 1700000000; // Sanity check (after Nov 2023)

// ============================================================
// TIMING, BATCHING & RELIABILITY SETTINGS
// ============================================================
// 600000 ms (10 min) matches the 10-minute step in your Forecast sheet.
// TIP: For a quick test, temporarily change to 15000UL (15 sec).
const unsigned long SAMPLE_INTERVAL_MS = 600000UL;
const int BATCH_SIZE = 1;           // Set to 3 to test/demo batch uploads
const int MAX_BUFFER = 50;          // Holds ~8 hrs of offline readings at 10 min
const uint32_t WDT_TIMEOUT_SEC = 60;

DHT dht(DHTPIN, DHTTYPE);

struct SensorRecord {
  time_t timestamp;
  float temperature;
  float humidity;
};

SensorRecord buffer[MAX_BUFFER];
int bufferCount = 0;
bool hasReadOnce = false;
unsigned long lastReadTime = 0;

// ============================================================
// SETUP
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(500);

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  dht.begin();
  WiFi.mode(WIFI_STA);
  initWatchdog();

  Serial.println("\n=== BVI 3114 IoT DHT Sensor Node Starting ===");
  connectWiFi();
}

// ============================================================
// MAIN LOOP
// ============================================================
void loop() {
  esp_task_wdt_reset();

  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
  } else if (time(nullptr) < VALID_EPOCH_MIN) {
    syncNTPTime();
  }

  unsigned long now = millis();
  if (!hasReadOnce || (now - lastReadTime >= SAMPLE_INTERVAL_MS)) {
    hasReadOnce = true;
    lastReadTime = now;
    readAndBufferSensor();
  }

  if (bufferCount >= BATCH_SIZE && WiFi.status() == WL_CONNECTED) {
    sendBatchToGoogleSheets();
  }

  delay(100); // Keeps FreeRTOS background tasks responsive
}

// ============================================================
// WATCHDOG INIT (Compatible with ESP32 Core 2.x and 3.x)
// ============================================================
void initWatchdog() {
  #if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
    esp_task_wdt_config_t wdtConfig = {
      .timeout_ms = WDT_TIMEOUT_SEC * 1000,
      .idle_core_mask = 0, // Avoid false resets from idle tasks
      .trigger_panic = true
    };
    if (esp_task_wdt_reconfigure(&wdtConfig) != ESP_OK) {
      esp_task_wdt_init(&wdtConfig);
    }
    esp_task_wdt_add(NULL);
  #else
    esp_task_wdt_init(WDT_TIMEOUT_SEC, true);
    esp_task_wdt_add(NULL);
  #endif
}

// ============================================================
// NTP CLOCK SYNC (Internal RTC keeps counting while offline)
// ============================================================
void syncNTPTime() {
  Serial.print("[NTP] Syncing clock");
  configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, NTP_SERVER_1, NTP_SERVER_2);

  struct tm timeinfo;
  for (int i = 0; i < 10; i++) {
    if (getLocalTime(&timeinfo, 500)) {
      Serial.println("\n[NTP] Synced: " + formatTimestamp(time(nullptr)));
      return;
    }
    Serial.print(".");
    esp_task_wdt_reset();
  }
  Serial.println("\n[NTP] Sync timed out. Will retry when online.");
}

// Formats epoch as ISO 8601 (UTC+8) for unambiguous parsing in Apps Script
String formatTimestamp(time_t epoch) {
  if (epoch < VALID_EPOCH_MIN) return "";
  struct tm timeinfo;
  localtime_r(&epoch, &timeinfo);
  char buf[30];
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S+08:00", &timeinfo);
  return String(buf);
}

// ============================================================
// WI-FI CONNECTION & AUTO-RECONNECT
// ============================================================
void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  Serial.print("[WiFi] Connecting to ");
  Serial.println(WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    Serial.print(".");
    esp_task_wdt_reset();
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[WiFi] Connected! IP: " + WiFi.localIP().toString());
    digitalWrite(LED_PIN, HIGH);
    if (time(nullptr) < VALID_EPOCH_MIN) {
      syncNTPTime();
    }
  } else {
    Serial.println("\n[WiFi] Failed. Buffering readings offline.");
    digitalWrite(LED_PIN, LOW);
  }
}

// ============================================================
// SENSOR READING, RETRY & VALIDATION
// ============================================================
void readAndBufferSensor() {
  float t = NAN;
  float h = NAN;

  // Retry up to 3 times if DHT returns NaN or out-of-range noise
  for (int attempt = 1; attempt <= 3; attempt++) {
    h = dht.readHumidity();
    t = dht.readTemperature();

    bool valid = !isnan(h) && !isnan(t) &&
                 t >= TEMP_MIN && t <= TEMP_MAX &&
                 h >= HUM_MIN  && h <= HUM_MAX;

    if (valid) break;

    Serial.printf("[SENSOR] Attempt %d invalid (T=%.2f, H=%.2f)\n", attempt, t, h);
    if (attempt < 3) {
      delay(2500); // DHT11 needs >=2s between reads
      esp_task_wdt_reset();
    }
  }

  if (isnan(h) || isnan(t) ||
      t < TEMP_MIN || t > TEMP_MAX ||
      h < HUM_MIN  || h > HUM_MAX) {
    Serial.println("[ERROR] DHT read failed after 3 attempts. Skipping.");
    blinkLED(3, 100);
    return;
  }

  time_t recordedAt = time(nullptr);
  String ts = formatTimestamp(recordedAt);
  Serial.printf("[SENSOR] Time: %s | Temp: %.2f C | Humidity: %.2f %%\n",
                ts.length() > 0 ? ts.c_str() : "UNSYNCED", t, h);

  if (bufferCount < MAX_BUFFER) {
    buffer[bufferCount++] = { recordedAt, t, h };
  } else {
    // Shift oldest reading out so the newest readings are preserved
    Serial.println("[WARN] Offline buffer full. Overwriting oldest record.");
    for (int i = 1; i < MAX_BUFFER; i++) {
      buffer[i - 1] = buffer[i];
    }
    buffer[MAX_BUFFER - 1] = { recordedAt, t, h };
  }

  Serial.printf("[BUFFER] Stored records: %d/%d\n", bufferCount, MAX_BUFFER);
}

// ============================================================
// BUILD JSON PAYLOAD
// Example: {"records":[{"timestamp":"2026-12-26T00:12:00+08:00","temperature":26.50,"humidity":77.00}]}
// ============================================================
String buildJsonPayload() {
  String json = "{\"records\":[";
  for (int i = 0; i < bufferCount; i++) {
    if (i > 0) json += ",";
    json += "{";
    String ts = formatTimestamp(buffer[i].timestamp);
    if (ts.length() > 0) {
      json += "\"timestamp\":\"";
      json += ts;
      json += "\",";
    }
    json += "\"temperature\":";
    json += String(buffer[i].temperature, 2);
    json += ",\"humidity\":";
    json += String(buffer[i].humidity, 2);
    json += "}";
  }
  json += "]}";
  return json;
}

// ============================================================
// HTTPS POST TO GOOGLE APPS SCRIPT (WITH 302 REDIRECT HANDLING)
// ============================================================
void sendBatchToGoogleSheets() {
  String payload = buildJsonPayload();
  Serial.println("[HTTP] Sending: " + payload);

  WiFiClientSecure client;
  client.setInsecure(); // Skip CA bundle pinning for Google Apps Script

  HTTPClient http;
  http.setTimeout(15000);
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);

  const char* headerKeys[] = { "Location" };
  http.collectHeaders(headerKeys, 1);

  if (!http.begin(client, GAS_URL)) {
    Serial.println("[HTTP] Failed to initialize connection.");
    blinkLED(5, 100);
    return;
  }

  http.addHeader("Content-Type", "application/json");
  esp_task_wdt_reset();

  int httpCode = http.POST(payload);
  String redirectUrl = http.header("Location");
  String responseBody = (httpCode == 200) ? http.getString() : "";
  http.end();

  esp_task_wdt_reset();

  // Follow Apps Script's 302 redirect with a fresh TLS client and GET
  if ((httpCode == 302 || httpCode == 303) && redirectUrl.length() > 0) {
    WiFiClientSecure redirectClient;
    redirectClient.setInsecure();

    HTTPClient redirectHttp;
    redirectHttp.setTimeout(15000);

    if (redirectHttp.begin(redirectClient, redirectUrl)) {
      int getCode = redirectHttp.GET();
      if (getCode == 200) {
        responseBody = redirectHttp.getString();
        httpCode = 200;
      } else {
        Serial.printf("[HTTP] Redirect GET returned code %d (POST already accepted)\n", getCode);
        bufferCount = 0; // Apps Script already processed doPost() on the 302
        blinkLED(1, 200);
        redirectHttp.end();
        return;
      }
      redirectHttp.end();
    }
  }

  if (httpCode == 200) {
    Serial.println("[HTTP] Response: " + responseBody);
    // Verify Apps Script actually saved the row (avoids clearing buffer on HTML sign-in or "Error:" pages)
    if (responseBody.indexOf("Data saved successfully") != -1) {
      bufferCount = 0;
      blinkLED(1, 200);
    } else {
      Serial.println("[WARN] Server did not confirm save. Check Web App access ('Anyone') or Script response.");
      blinkLED(5, 100);
    }
  } else {
    Serial.printf("[HTTP] Upload failed (code %d). Keeping %d record(s) in buffer.\n", httpCode, bufferCount);
    blinkLED(5, 100);
  }
}

// ============================================================
// LED STATUS INDICATOR
// Solid ON = Wi-Fi OK | 1 blink = Saved | 3 blinks = Sensor error | 5 blinks = Upload error
// ============================================================
void blinkLED(int times, int delayMs) {
  for (int i = 0; i < times; i++) {
    digitalWrite(LED_PIN, LOW);
    delay(delayMs);
    digitalWrite(LED_PIN, HIGH);
    delay(delayMs);
  }
}