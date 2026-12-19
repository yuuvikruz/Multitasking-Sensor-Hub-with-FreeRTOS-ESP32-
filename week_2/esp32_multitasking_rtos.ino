#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>

#define LED_PIN 2
#define BTN_PIN 4
#define USE_MUTEX 1

Adafruit_MPU6050 mpu;

struct SensorData {
  float ax, ay, az;
  float temp;
  unsigned long ts;
};

QueueHandle_t sensorQueue;
SemaphoreHandle_t serialMutex;
SemaphoreHandle_t btnSem;

volatile uint32_t pressCount = 0;

// Tiny ISR: never print or delay here, just give the semaphore
void IRAM_ATTR btnISR() {
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(btnSem, &woken);
  if (woken) portYIELD_FROM_ISR();
}

// Helper to print a full line; delays mid-line when USE_MUTEX is 0 to expose race conditions
void safePrint(const char *tag, const char *msg) {
#if USE_MUTEX
  xSemaphoreTake(serialMutex, portMAX_DELAY);
#endif
  Serial.print("[");
  Serial.print(tag);
#if !USE_MUTEX
  vTaskDelay(pdMS_TO_TICKS(300)); // Forces another task to cut in mid-line when mutex is off
#endif
  Serial.print("] ");
  Serial.println(msg);
#if USE_MUTEX
  xSemaphoreGive(serialMutex);
#endif
}

void TaskSensorRead(void *pv) {
  sensors_event_t a, g, t;
  SensorData d;
  TickType_t lastWake = xTaskGetTickCount();
  for (;;) {
    mpu.getEvent(&a, &g, &t);
    d = {a.acceleration.x, a.acceleration.y, a.acceleration.z, t.temperature, millis()};
    xQueueSend(sensorQueue, &d, 0);
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(500));
  }
}

void TaskSerialReport(void *pv) {
  SensorData d;
  char buf[96];
  for (;;) {
    if (xQueueReceive(sensorQueue, &d, portMAX_DELAY) == pdTRUE) {
      snprintf(buf, sizeof(buf), "t=%lums | Ax=%.2f Ay=%.2f Az=%.2f | T=%.1fC",
               d.ts, d.ax, d.ay, d.az, d.temp);
      safePrint("REPORT", buf);
    }
  }
}

void TaskHeartbeat(void *pv) {
  pinMode(LED_PIN, OUTPUT);
  for (;;) {
    digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    safePrint("HEARTBEAT", "LED toggled");
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

void TaskButton(void *pv) {
  unsigned long lastPress = 0;
  char buf[48];
  for (;;) {
    if (xSemaphoreTake(btnSem, portMAX_DELAY) == pdTRUE) {
      unsigned long now = millis();
      if (now - lastPress > 200) { // Software debounce
        lastPress = now;
        pressCount++;
        snprintf(buf, sizeof(buf), "Button pressed! Count = %lu", (unsigned long)pressCount);
        safePrint("BUTTON", buf);
      }
    }
  }
}

void setup() {
  Serial.begin(115200);
  Wire.begin(21, 22);
  pinMode(BTN_PIN, INPUT_PULLUP);

  if (!mpu.begin()) {
    Serial.println("MPU6050 not found!");
  }

  sensorQueue = xQueueCreate(10, sizeof(SensorData));
  serialMutex = xSemaphoreCreateMutex();
  btnSem      = xSemaphoreCreateBinary();

  attachInterrupt(digitalPinToInterrupt(BTN_PIN), btnISR, FALLING);

  xTaskCreatePinnedToCore(TaskSensorRead,   "Sensor",    4096, NULL, 3, NULL, 1);
  xTaskCreatePinnedToCore(TaskButton,       "Button",    2048, NULL, 3, NULL, 1);
  xTaskCreatePinnedToCore(TaskSerialReport, "Reporter",  4096, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(TaskHeartbeat,    "Heartbeat", 2048, NULL, 2, NULL, 1);
}

void loop() {
}
