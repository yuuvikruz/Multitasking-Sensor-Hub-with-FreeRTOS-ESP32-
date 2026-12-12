#include <Arduino.h>

#define LED_PIN 2

void sensorTask(void *pv) {
  TickType_t lastWake = xTaskGetTickCount();
  unsigned long prev = millis();
  while (1) {
    unsigned long now = millis();
    Serial.printf("[t=%lums] Sensor Task | delta=%lums\n", now, now - prev);
    prev = now;
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(200));
  }
}

void ledTask(void *pv) {
  pinMode(LED_PIN, OUTPUT);
  unsigned long prev = millis();
  while (1) {
    digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    unsigned long now = millis();
    Serial.printf("[t=%lums] LED Task    | delta=%lums\n", now, now - prev);
    prev = now;
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

void serialTask(void *pv) {
  unsigned long prev = millis();
  while (1) {
    unsigned long now = millis();
    Serial.printf("[t=%lums] Serial Task | delta=%lums\n", now, now - prev);
    prev = now;
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

void setup() {
  Serial.begin(115200);
  xTaskCreatePinnedToCore(sensorTask, "Sensor", 2048, NULL, 3, NULL, 1);
  xTaskCreatePinnedToCore(ledTask, "LED", 2048, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(serialTask, "Serial", 2048, NULL, 1, NULL, 1);
}

void loop() {
}