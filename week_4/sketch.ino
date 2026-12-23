#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <LittleFS.h>
#include <PubSubClient.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>
#include <esp_task_wdt.h>
#include <esp_system.h>

#define LED_PIN       2
#define BTN_PIN       4
#define LOG_FILE      "/log.csv"
#define BACKUP_FILE   "/log.bak"
#define MAX_LOG_SIZE  2048
#define WDT_TIMEOUT_S 5     // Reboot if a monitored task hangs > 5 seconds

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

// FreeRTOS Handles
QueueHandle_t logQueue;
QueueHandle_t mqttQueue;
SemaphoreHandle_t serialMutex;
SemaphoreHandle_t fsMutex;
SemaphoreHandle_t btnSem;

TaskHandle_t hSensor    = NULL;
TaskHandle_t hLogger    = NULL;
TaskHandle_t hMQTT      = NULL;
TaskHandle_t hHeartbeat = NULL;
TaskHandle_t hButton    = NULL;
TaskHandle_t hMonitor   = NULL;

// Soak-Test Telemetry Counters
volatile uint32_t totalReadings  = 0;
volatile uint32_t droppedLog     = 0;
volatile uint32_t droppedMqtt    = 0;
volatile uint32_t wifiReconnects = 0;
volatile uint32_t mqttReconnects = 0;
volatile uint32_t pressCount     = 0;
volatile bool     simulateHang   = false;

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

const char* resetReasonStr(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:  return "POWERON";
    case ESP_RST_SW:       return "SW_RESET";
    case ESP_RST_PANIC:    return "PANIC";
    case ESP_RST_INT_WDT:  return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT (Watchdog Recovery)";
    case ESP_RST_WDT:      return "OTHER_WDT";
    default:               return "OTHER";
  }
}

// 1. Sensor Producer Task (Core 1, Watchdog-Monitored)
void TaskSensorRead(void *pv) {
  esp_task_wdt_add(NULL);
  sensors_event_t a, g, t;
  SensorData d;
  TickType_t lastWake = xTaskGetTickCount();

  for (;;) {
    // Simulated hang trigger (send 'h' in Serial Monitor)
    if (simulateHang) {
      safePrint("WDT", "Simulating infinite hang in TaskSensorRead... (expect reboot in 5s)");
      while (true) {
        // Intentionally stop feeding watchdog
      }
    }

    mpu.getEvent(&a, &g, &t);
    d = {a.acceleration.x, a.acceleration.y, a.acceleration.z, t.temperature, millis()};
    totalReadings++;

    if (xQueueSend(logQueue, &d, 0) != pdTRUE) {
      droppedLog++;
    }

    if (xQueueSend(mqttQueue, &d, 0) != pdTRUE) {
      SensorData dropped;
      xQueueReceive(mqttQueue, &dropped, 0);
      xQueueSend(mqttQueue, &d, 0);
      droppedMqtt++;
    }

    esp_task_wdt_reset();
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(1000));
  }
}

// 2. LittleFS Logger Task with Rotation (Core 1, Watchdog-Monitored)
void TaskLogger(void *pv) {
  esp_task_wdt_add(NULL);
  SensorData d;
  char buf[96];

  for (;;) {
    if (xQueueReceive(logQueue, &d, pdMS_TO_TICKS(1500)) == pdTRUE) {
      xSemaphoreTake(fsMutex, portMAX_DELAY);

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
        f.close();
      }
      xSemaphoreGive(fsMutex);
    }
    esp_task_wdt_reset();
  }
}

// 3. MQTT Publisher + Auto-Reconnect Task (Core 0)
void TaskMQTT(void *pv) {
  SensorData d;
  char payload[128];
  char msg[96];

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  mqtt.setServer(MQTT_BROKER, MQTT_PORT);

  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      wifiReconnects++;
      snprintf(msg, sizeof(msg), "Wi-Fi offline (buffered=%u, reconnects=%lu)",
               (unsigned)uxQueueMessagesWaiting(mqttQueue), (unsigned long)wifiReconnects);
      safePrint("NET", msg);
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }

    if (!mqtt.connected()) {
      String clientId = "esp32-hub-" + String((uint32_t)ESP.getEfuseMac(), HEX);
      if (mqtt.connect(clientId.c_str())) {
        mqttReconnects++;
        safePrint("MQTT", "Connected to broker.hivemq.com");
      } else {
        vTaskDelay(pdMS_TO_TICKS(2000));
        continue;
      }
    }

    mqtt.loop();

    if (xQueuePeek(mqttQueue, &d, pdMS_TO_TICKS(200)) == pdTRUE) {
      snprintf(payload, sizeof(payload),
               "{\"ts\":%lu,\"ax\":%.2f,\"ay\":%.2f,\"az\":%.2f,\"temp\":%.1f}",
               d.ts, d.ax, d.ay, d.az, d.temp);

      if (mqtt.publish(MQTT_TOPIC, payload)) {
        xQueueReceive(mqttQueue, &d, 0);
      } else {
        vTaskDelay(pdMS_TO_TICKS(500));
      }
    }
  }
}

// 4. LED Heartbeat Task (Core 1, Watchdog-Monitored)
void TaskHeartbeat(void *pv) {
  esp_task_wdt_add(NULL);
  pinMode(LED_PIN, OUTPUT);
  for (;;) {
    digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    esp_task_wdt_reset();
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

// 5. Button ISR Handler Task (Core 1)
void TaskButton(void *pv) {
  unsigned long lastPress = 0;
  char buf[96];
  for (;;) {
    if (xSemaphoreTake(btnSem, portMAX_DELAY) == pdTRUE) {
      unsigned long now = millis();
      if (now - lastPress > 200) {
        lastPress = now;
        pressCount++;
        snprintf(buf, sizeof(buf), "Press #%lu | readings=%lu | dropped(log=%lu, mqtt=%lu)",
                 (unsigned long)pressCount, (unsigned long)totalReadings,
                 (unsigned long)droppedLog, (unsigned long)droppedMqtt);
        safePrint("BUTTON", buf);
      }
    }
  }
}

// 6. Health & Stack High-Water Mark Monitor Task (Core 1)
void TaskMonitor(void *pv) {
  for (;;) {
    // Check Serial input for 'h' to trigger simulated watchdog hang
    while (Serial.available()) {
      char c = Serial.read();
      if (c == 'h' || c == 'H') {
        simulateHang = true;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(10000)); // Report every 10 seconds

    xSemaphoreTake(serialMutex, portMAX_DELAY);
    Serial.println("\n================ SYSTEM HEALTH ================");
    Serial.printf("Uptime: %lu s | Readings: %lu | Dropped(Log:%lu, MQTT:%lu)\n",
                  millis() / 1000, (unsigned long)totalReadings,
                  (unsigned long)droppedLog, (unsigned long)droppedMqtt);
    Serial.printf("Reconnects -> Wi-Fi: %lu | MQTT: %lu | Queued MQTT: %u\n",
                  (unsigned long)wifiReconnects, (unsigned long)mqttReconnects,
                  (unsigned)uxQueueMessagesWaiting(mqttQueue));
    Serial.printf("Heap -> Free: %u B | Min Free: %u B\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
    Serial.println("Stack High-Water Marks (min free bytes remaining):");
    Serial.printf("  Sensor:    %u B (alloc 3072)\n", (unsigned)uxTaskGetStackHighWaterMark(hSensor));
    Serial.printf("  Logger:    %u B (alloc 3584)\n", (unsigned)uxTaskGetStackHighWaterMark(hLogger));
    Serial.printf("  MQTT:      %u B (alloc 6144)\n", (unsigned)uxTaskGetStackHighWaterMark(hMQTT));
    Serial.printf("  Heartbeat: %u B (alloc 1536)\n", (unsigned)uxTaskGetStackHighWaterMark(hHeartbeat));
    Serial.printf("  Button:    %u B (alloc 2048)\n", (unsigned)uxTaskGetStackHighWaterMark(hButton));
    Serial.printf("  Monitor:   %u B (alloc 3072)\n", (unsigned)uxTaskGetStackHighWaterMark(hMonitor));
    Serial.println("===============================================\n");
    xSemaphoreGive(serialMutex);
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.printf("\n[BOOT] Reset reason: %s\n", resetReasonStr(esp_reset_reason()));
  Serial.println("[BOOT] Send 'h' in Serial Monitor to simulate a task hang & test WDT recovery.");

  Wire.begin(21, 22);
  pinMode(BTN_PIN, INPUT_PULLUP);

  if (!mpu.begin()) Serial.println("[BOOT] MPU6050 not found!");
  if (!LittleFS.begin(true)) {
    Serial.println("[BOOT] LittleFS mount failed!");
  } else {
    Serial.println("[BOOT] LittleFS mounted successfully!");
  }

  // Initialize Task Watchdog Timer (supports both Arduino-ESP32 2.x and 3.x)
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
  esp_task_wdt_config_t wdt_cfg = {
    .timeout_ms = WDT_TIMEOUT_S * 1000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  esp_task_wdt_reconfigure(&wdt_cfg);
#else
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
#endif

  logQueue    = xQueueCreate(10, sizeof(SensorData));
  mqttQueue   = xQueueCreate(20, sizeof(SensorData));
  serialMutex = xSemaphoreCreateMutex();
  fsMutex     = xSemaphoreCreateMutex();
  btnSem      = xSemaphoreCreateBinary();

  attachInterrupt(digitalPinToInterrupt(BTN_PIN), btnISR, FALLING);

  // Right-sized stacks based on high-water mark profiling
  xTaskCreatePinnedToCore(TaskSensorRead, "Sensor",    3072, NULL, 3, &hSensor,    1);
  xTaskCreatePinnedToCore(TaskButton,     "Button",    2048, NULL, 3, &hButton,    1);
  xTaskCreatePinnedToCore(TaskLogger,     "Logger",    3584, NULL, 2, &hLogger,    1);
  xTaskCreatePinnedToCore(TaskHeartbeat,  "Heartbeat", 1536, NULL, 1, &hHeartbeat, 1);
  xTaskCreatePinnedToCore(TaskMonitor,    "Monitor",   3072, NULL, 1, &hMonitor,   1);
  xTaskCreatePinnedToCore(TaskMQTT,       "MQTT",      6144, NULL, 2, &hMQTT,      0);
}

void loop() {
}
