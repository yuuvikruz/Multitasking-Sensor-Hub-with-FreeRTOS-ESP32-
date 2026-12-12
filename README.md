# Multitasking Sensor Hub with FreeRTOS (ESP32)

An ESP32 firmware architecture demonstrating concurrent FreeRTOS tasks, inter-task communication (queues, mutexes, ISRs), LittleFS flash logging, MQTT publishing, and task watchdog/stack monitoring.

## Pinout (Wokwi & Hardware)
| Component | Pin | ESP32 GPIO | Notes |
| :--- | :--- | :--- | :--- |
| **MPU6050** | SDA / SCL | GPIO 21 / GPIO 22 | Default I2C (`3V3`, `GND`) |
| **LED** | Anode | GPIO 2 | Via 220 Ω resistor to `GND` |
| **Pushbutton** | Signal | GPIO 4 | `INPUT_PULLUP`, `FALLING` to `GND` |

---

## Week 1: Tasks and Scheduling

### Task Architecture Diagram
```mermaid
flowchart TD
    S[FreeRTOS Scheduler] --> T1["Sensor Task\nPriority: 3 | Period: 200ms\nvTaskDelayUntil()"]
    S --> T2["LED Heartbeat Task\nPriority: 2 | Period: 500ms\nvTaskDelay()"]
    S --> T3["Serial Reporter Task\nPriority: 1 | Period: 1000ms\nvTaskDelay()"]
