#include <WiFi.h>
#include <PubSubClient.h>
#include <DHT.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <esp_idf_version.h>
#include "secrets.h"

// Hardware Pins
constexpr int DHT_PIN       = 4;
constexpr int LED_GREEN_PIN = 18;
constexpr int LED_RED_PIN   = 19;
constexpr int BUZZER_PIN    = 21;

// Timing & Reliability Constants
constexpr uint32_t WDT_TIMEOUT_S     = 15;
constexpr uint32_t NORMAL_INTERVAL   = 3000;
constexpr uint32_t ECO_INTERVAL      = 10000;
constexpr uint32_t FLUSH_INTERVAL    = 250;
constexpr uint32_t BEEP_INTERVAL     = 500;
constexpr size_t   RING_BUFFER_SIZE  = 20;

DHT dht(DHT_PIN, DHT22);
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);
Preferences prefs;

// MQTT Topics
String topicTelemetry;
String topicStatus;
String topicState;
String topicCmd;

// Device Config & Runtime State (persisted in NVS)
float tempThreshold = 8.0f;   // Default cold-chain upper limit (°C)
bool  ecoMode       = false;
bool  buzzerMuted   = false;
bool  alarmActive   = false;

// Non-blocking Timers & Backoff
unsigned long lastSampleMs   = 0;
unsigned long lastFlushMs    = 0;
unsigned long lastBeepMs     = 0;
unsigned long lastNetRetryMs = 0;
unsigned long netBackoffMs   = 2000;
bool          beepState      = false;

// 20-Slot Ring Buffer for Outage Resilience
struct Reading {
  float temp;
  float humidity;
  bool  sensorOk;
  bool  alarm;
  unsigned long uptimeS;
};

Reading ringBuf[RING_BUFFER_SIZE];
size_t  bufHead  = 0;
size_t  bufTail  = 0;
size_t  bufCount = 0;

void enqueueReading(const Reading& r) {
  ringBuf[bufHead] = r;
  bufHead = (bufHead + 1) % RING_BUFFER_SIZE;
  if (bufCount < RING_BUFFER_SIZE) {
    bufCount++;
  } else {
    bufTail = (bufTail + 1) % RING_BUFFER_SIZE; // Overwrite oldest slot
  }
}

bool dequeueReading(Reading& r) {
  if (bufCount == 0) return false;
  r = ringBuf[bufTail];
  bufTail = (bufTail + 1) % RING_BUFFER_SIZE;
  bufCount--;
  return true;
}

void initWatchdog() {
#if ESP_IDF_VERSION_MAJOR >= 5
  esp_task_wdt_config_t wdt_config = {
    .timeout_ms = WDT_TIMEOUT_S * 1000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  if (esp_task_wdt_reconfigure(&wdt_config) != ESP_OK) {
    esp_task_wdt_init(&wdt_config);
  }
  esp_task_wdt_add(NULL);
#else
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
  esp_task_wdt_add(NULL);
#endif
}

void updateActuators() {
  digitalWrite(LED_RED_PIN, alarmActive ? HIGH : LOW);
  digitalWrite(LED_GREEN_PIN, alarmActive ? LOW : HIGH);

  if (alarmActive && !buzzerMuted) {
    unsigned long now = millis();
    if (now - lastBeepMs >= BEEP_INTERVAL) {
      lastBeepMs = now;
      beepState = !beepState;
      if (beepState) {
        tone(BUZZER_PIN, 2000);
      } else {
        noTone(BUZZER_PIN);
      }
    }
  } else {
    beepState = false;
    noTone(BUZZER_PIN);
  }
}

void publishState() {
  if (!mqtt.connected()) return;
  JsonDocument doc;
  doc["threshold"] = tempThreshold;
  doc["eco"]       = ecoMode;
  doc["muted"]     = buzzerMuted;
  doc["alarm"]     = alarmActive;

  char payload[256];
  serializeJson(doc, payload, sizeof(payload));
  mqtt.publish(topicState.c_str(), payload, true); // Retained state
}

bool publishTelemetry(const Reading& r, bool isBuffered) {
  if (!mqtt.connected()) return false;
  JsonDocument doc;
  doc["temp"]      = r.sensorOk ? roundf(r.temp * 10.0f) / 10.0f : 0.0f;
  doc["humidity"]  = r.sensorOk ? roundf(r.humidity * 10.0f) / 10.0f : 0.0f;
  doc["threshold"] = tempThreshold;
  doc["alarm"]     = r.alarm;
  doc["muted"]     = buzzerMuted;
  doc["eco"]       = ecoMode;
  doc["sensor_ok"] = r.sensorOk;
  doc["rssi"]      = WiFi.RSSI();
  doc["uptime_s"]  = r.uptimeS;
  doc["buffered"]  = isBuffered;
  doc["queue_len"] = bufCount;

  char payload[384];
  serializeJson(doc, payload, sizeof(payload));
  bool ok = mqtt.publish(topicTelemetry.c_str(), payload);
  if (ok) {
    Serial.printf("[PUB %s] %s\n", isBuffered ? "BUF" : "LIVE", payload);
  }
  return ok;
}

void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload, length);
  if (err) {
    Serial.printf("[CMD] Invalid JSON: %s\n", err.c_str());
    return;
  }

  bool changed = false;

  if (!doc["threshold"].isNull()) {
    float newThresh = doc["threshold"].as<float>();
    if (newThresh >= -40.0f && newThresh <= 80.0f) {
      tempThreshold = newThresh;
      prefs.putFloat("threshold", tempThreshold);
      changed = true;
      Serial.printf("[CMD] Threshold updated to %.1f C (saved to NVS)\n", tempThreshold);
    }
  }

  if (!doc["eco"].isNull()) {
    ecoMode = doc["eco"].as<bool>();
    prefs.putBool("eco", ecoMode);
    changed = true;
    Serial.printf("[CMD] Eco mode: %s (saved to NVS)\n", ecoMode ? "ON" : "OFF");
  }

  if (!doc["mute"].isNull()) {
    buzzerMuted = doc["mute"].as<bool>();
    changed = true;
    Serial.printf("[CMD] Buzzer mute: %s\n", buzzerMuted ? "MUTED" : "ACTIVE");
  }

  if (changed) {
    updateActuators();
    publishState();
  }
}

void maintainConnectivity() {
  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastNetRetryMs >= netBackoffMs) {
      lastNetRetryMs = now;
      Serial.println("[WIFI] Reconnecting...");
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      netBackoffMs = min(netBackoffMs * 2, 30000UL);
    }
    return;
  }

  if (!mqtt.connected()) {
    if (now - lastNetRetryMs >= netBackoffMs) {
      lastNetRetryMs = now;
      String clientId = String("esp32-") + DEVICE_ID + "-" + String((uint32_t)ESP.getEfuseMac(), HEX);
      const char* user = (strlen(MQTT_USER) > 0) ? MQTT_USER : nullptr;
      const char* pass = (strlen(MQTT_PASS) > 0) ? MQTT_PASS : nullptr;

      Serial.printf("[MQTT] Connecting to %s:%d as %s...\n", MQTT_HOST, MQTT_PORT, clientId.c_str());
      bool connected = mqtt.connect(
        clientId.c_str(),
        user,
        pass,
        topicStatus.c_str(),
        1,          // LWT QoS 1
        true,       // LWT Retained
        "offline"
      );

      if (connected) {
        Serial.println("[MQTT] Connected!");
        netBackoffMs = 2000; // Reset backoff
        mqtt.publish(topicStatus.c_str(), "online", true);
        mqtt.subscribe(topicCmd.c_str(), 1); // QoS 1 command subscription
        publishState();
      } else {
        Serial.printf("[MQTT] Failed rc=%d, retry in %lu ms\n", mqtt.state(), netBackoffMs);
        netBackoffMs = min(netBackoffMs * 2, 30000UL);
      }
    }
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(LED_GREEN_PIN, OUTPUT);
  pinMode(LED_RED_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(LED_GREEN_PIN, HIGH);
  digitalWrite(LED_RED_PIN, LOW);

  dht.begin();

  // Load persisted config from NVS flash
  prefs.begin("coldchain", false);
  tempThreshold = prefs.getFloat("threshold", 8.0f);
  ecoMode       = prefs.getBool("eco", false);
  Serial.printf("[NVS] Loaded threshold=%.1f C, eco=%s\n", tempThreshold, ecoMode ? "ON" : "OFF");

  // Build MQTT topics
  String base    = String("coldchain/") + DEVICE_ID;
  topicTelemetry = base + "/telemetry";
  topicStatus    = base + "/status";
  topicState     = base + "/state";
  topicCmd       = base + "/cmd";

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(512);
  mqtt.setCallback(onMqttMessage);

  initWatchdog();
  Serial.println("[SYS] Boot complete (15s WDT armed)");
}

void loop() {
  esp_task_wdt_reset();

  maintainConnectivity();
  if (mqtt.connected()) {
    mqtt.loop();
  }

  unsigned long now = millis();
  uint32_t interval = ecoMode ? ECO_INTERVAL : NORMAL_INTERVAL;

  // 1. Periodic non-blocking sensor sampling
  if (now - lastSampleMs >= interval) {
    lastSampleMs = now;

    float t = dht.readTemperature();
    float h = dht.readHumidity();
    bool ok = !isnan(t) && !isnan(h);

    bool newAlarm = (!ok) || (t > tempThreshold);
    if (!newAlarm && alarmActive) {
      buzzerMuted = false; // Auto-arm buzzer once temp returns to safe range
    }
    alarmActive = newAlarm;

    Reading r = { ok ? t : 0.0f, ok ? h : 0.0f, ok, alarmActive, now / 1000 };

    if (mqtt.connected() && bufCount == 0) {
      if (!publishTelemetry(r, false)) {
        enqueueReading(r);
      }
    } else {
      enqueueReading(r);
      Serial.printf("[BUF] Offline - queued reading (queue_len=%u)\n", (unsigned)bufCount);
    }
  }

  // 2. Non-blocking ring buffer flush after reconnect
  if (mqtt.connected() && bufCount > 0 && (now - lastFlushMs >= FLUSH_INTERVAL)) {
    lastFlushMs = now;
    Reading queued;
    if (dequeueReading(queued)) {
      if (!publishTelemetry(queued, true)) {
        enqueueReading(queued); // Put back if publish failed
      }
    }
  }

  // 3. Drive local LEDs and buzzer
  updateActuators();
}
