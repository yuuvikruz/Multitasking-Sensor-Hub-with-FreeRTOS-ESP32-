#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <LittleFS.h>
#include <PubSubClient.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>

#define LED_PIN       2
#define BTN_PIN       4
#define LOG_FILE      "/log.csv"
#define BACKUP_FILE   "/log.bak"
#define MAX_LOG_SIZE  2048 

const char* WIFI_SSID   = "Wokwi-GUEST";
const char* WIFI_PASS   = "";
const char* MQTT_BROKER = "broker.hivemq.com";
const int   MQTT_PORT   = 1883;
const char* MQTT_TOPIC  = "altrion/yuuvikruz/sensorhub";

Adafruit_MPU6050 mpu;
WiFiClient espClient;
PubSubClient mqtt(espClient);

struct SensorData {
  float ax, ay, az;
  float temp;
  unsigned long ts;
};

QueueHandle_t logQueue;
QueueHandle_t mqttQueue;       
SemaphoreHandle_t serialMutex;
SemaphoreHandle_t fsMutex;
SemaphoreHandle_t btnSem;

volatile uint32_t pressCount = 0;

void IRAM_ATTR btnISR() {
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(btnSem, &woken);
  if (woken) portYIELD_FROM_ISR();
}

void safePrint(const char *tag, const char *msg) {
  xSemaphoreTake(serialMutex, portMAX_DELAY);
  Serial.printf("[%s] %s\n", tag, msg);
  xSemaphoreGive(serialMutex);
}

// 1. Sensor Producer Task (Core 1)
void TaskSensorRead(void *pv) {
  sensors_event_t a, g, t;
  SensorData d;
  TickType_t lastWake = xTaskGetTickCount();
  for (;;) {
    mpu.getEvent(&a, &g, &t);
    d = {a.acceleration.x, a.acceleration.y, a.acceleration.z, t.temperature, millis()};
    xQueueSend(logQueue, &d, 0);

    // Push to MQTT buffer; if full while offline, drop oldest to keep freshest data
    if (xQueueSend(mqttQueue, &d, 0) != pdTRUE) {
      SensorData dropped;
      xQueueReceive(mqttQueue, &dropped, 0);
      xQueueSend(mqttQueue, &d, 0);
    }
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(1000));
  }
}

// 2. LittleFS Logger Task with Rotation (Core 1)
void TaskLogger(void *pv) {
  SensorData d;
  char buf[96];
  for (;;) {
    if (xQueueReceive(logQueue, &d, portMAX_DELAY) == pdTRUE) {
      xSemaphoreTake(fsMutex, portMAX_DELAY);

      // Rotate log file if it exceeds MAX_LOG_SIZE
      if (LittleFS.exists(LOG_FILE)) {
        File check = LittleFS.open(LOG_FILE, "r");
        size_t sz = check ? check.size() : 0;
        if (check) check.close();

        if (sz >= MAX_LOG_SIZE) {
          if (LittleFS.exists(BACKUP_FILE)) LittleFS.remove(BACKUP_FILE);
          LittleFS.rename(LOG_FILE, BACKUP_FILE);
          snprintf(buf, sizeof(buf), "Log rotated (%u bytes -> %s)", (unsigned)sz, BACKUP_FILE);
          safePrint("LITTLEFS", buf);
        }
      }

      File f = LittleFS.open(LOG_FILE, "a");
      if (f) {
        f.printf("%lu,%.2f,%.2f,%.2f,%.1f\n", d.ts, d.ax, d.ay, d.az, d.temp);
        size_t curSize = f.size();
        f.close();
        snprintf(buf, sizeof(buf), "Logged t=%lums | size=%u/%d B", d.ts, (unsigned)curSize, MAX_LOG_SIZE);
        safePrint("LITTLEFS", buf);
      } else {
        safePrint("LITTLEFS", "Failed to open /log.csv for writing");
      }
      xSemaphoreGive(fsMutex);
    }
  }
}

// 3. MQTT Publisher + Auto-Reconnect + Offline Buffer Drain Task (Core 0)
void TaskMQTT(void *pv) {
  SensorData d;
  char payload[128];
  char msg[96];

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  mqtt.setServer(MQTT_BROKER, MQTT_PORT);

  for (;;) {
    // Auto-reconnect Wi-Fi
    if (WiFi.status() != WL_CONNECTED) {
      snprintf(msg, sizeof(msg), "Wi-Fi offline (buffered=%u). Reconnecting...",
               (unsigned)uxQueueMessagesWaiting(mqttQueue));
      safePrint("NET", msg);
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }

    // Auto-reconnect MQTT
    if (!mqtt.connected()) {
      String clientId = "esp32-hub-" + String((uint32_t)ESP.getEfuseMac(), HEX);
      if (mqtt.connect(clientId.c_str())) {
        safePrint("MQTT", "Connected to broker.hivemq.com");
      } else {
        snprintf(msg, sizeof(msg), "MQTT reconnect failed (rc=%d), buffered=%u",
                 mqtt.state(), (unsigned)uxQueueMessagesWaiting(mqttQueue));
        safePrint("MQTT", msg);
        vTaskDelay(pdMS_TO_TICKS(2000));
        continue;
      }
    }

    mqtt.loop();

    // Peek first so data stays buffered if publish fails
    if (xQueuePeek(mqttQueue, &d, pdMS_TO_TICKS(200)) == pdTRUE) {
      snprintf(payload, sizeof(payload),
               "{\"ts\":%lu,\"ax\":%.2f,\"ay\":%.2f,\"az\":%.2f,\"temp\":%.1f}",
               d.ts, d.ax, d.ay, d.az, d.temp);

      if (mqtt.publish(MQTT_TOPIC, payload)) {
        xQueueReceive(mqttQueue, &d, 0); // Remove only after confirmed publish
        safePrint("MQTT", payload);
      } else {
        safePrint("MQTT", "Publish failed, keeping in buffer");
        vTaskDelay(pdMS_TO_TICKS(500));
      }
    }
  }
}

// 4. LED Heartbeat Task (Core 1)
void TaskHeartbeat(void *pv) {
  pinMode(LED_PIN, OUTPUT);
  for (;;) {
    digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

// 5. Button ISR Handler Task (Core 1) - prints current LittleFS file sizes on press
void TaskButton(void *pv) {
  unsigned long lastPress = 0;
  char buf[96];
  for (;;) {
    if (xSemaphoreTake(btnSem, portMAX_DELAY) == pdTRUE) {
      unsigned long now = millis();
      if (now - lastPress > 200) {
        lastPress = now;
        pressCount++;

        xSemaphoreTake(fsMutex, portMAX_DELAY);
        size_t logSz = 0, bakSz = 0;
        if (LittleFS.exists(LOG_FILE)) {
          File f1 = LittleFS.open(LOG_FILE, "r");
          if (f1) { logSz = f1.size(); f1.close(); }
        }
        if (LittleFS.exists(BACKUP_FILE)) {
          File f2 = LittleFS.open(BACKUP_FILE, "r");
          if (f2) { bakSz = f2.size(); f2.close(); }
        }
        xSemaphoreGive(fsMutex);

        snprintf(buf, sizeof(buf), "Press #%lu | log.csv=%u B | log.bak=%u B | queued=%u",
                 (unsigned long)pressCount, (unsigned)logSz, (unsigned)bakSz,
                 (unsigned)uxQueueMessagesWaiting(mqttQueue));
        safePrint("BUTTON", buf);
      }
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Wire.begin(21, 22);
  pinMode(BTN_PIN, INPUT_PULLUP);

  if (!mpu.begin()) Serial.println("MPU6050 not found!");
  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS mount failed!");
  } else {
    Serial.println("LittleFS mounted successfully!");
  }

  logQueue    = xQueueCreate(10, sizeof(SensorData));
  mqttQueue   = xQueueCreate(20, sizeof(SensorData)); // Offline ring-style buffer
  serialMutex = xSemaphoreCreateMutex();
  fsMutex     = xSemaphoreCreateMutex();
  btnSem      = xSemaphoreCreateBinary();

  attachInterrupt(digitalPinToInterrupt(BTN_PIN), btnISR, FALLING);

  xTaskCreatePinnedToCore(TaskSensorRead, "Sensor",    4096, NULL, 3, NULL, 1);
  xTaskCreatePinnedToCore(TaskButton,     "Button",    3072, NULL, 3, NULL, 1);
  xTaskCreatePinnedToCore(TaskLogger,     "Logger",    4096, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(TaskHeartbeat,  "Heartbeat", 2048, NULL, 1, NULL, 1);
  xTaskCreatePinnedToCore(TaskMQTT,       "MQTT",      8192, NULL, 2, NULL, 0); // Core 0 for Wi-Fi
}

void loop() {
}
