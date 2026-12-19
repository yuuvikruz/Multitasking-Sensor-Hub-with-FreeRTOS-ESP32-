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
```

- **What I built:** Split ESP32 firmware out of `loop()` into 3 concurrent FreeRTOS tasks pinned to Core 1 with distinct priorities (`3`, `2`, `1`), using non-blocking `vTaskDelayUntil()` / `vTaskDelay()` and `millis()` period logging.
- **How to run it:**
  - **Wokwi Simulation:** [Open in Wokwi](https://wokwi.com/projects/483204651994781697)
  - **Hardware:** Flash `week_1/Esp32_RTOS_MULTITASKING.ino` via Arduino IDE (ESP32 board package) and open Serial Monitor at `115200` baud.
- **Results:** Verified accurate periodic execution across all three tasks using `millis()` timestamp deltas without task starvation.
- **What was hard and how I fixed it:** Moving away from blocking `delay()` in `loop()` to independent FreeRTOS tasks. Using `vTaskDelayUntil()` for the highest-priority sensor task prevented cumulative timing drift compared to relative delays.

---

## Week 2: Queues, Mutexes, and Interrupts

- **What I built:** Integrated live **MPU6050** I2C acceleration and temperature readings into `TaskSensorRead` and added three FreeRTOS synchronization primitives across four concurrent tasks (`TaskSensorRead`, `TaskButton`, `TaskSerialReport`, `TaskHeartbeat`):
  - **FreeRTOS Queue (`sensorQueue`):** Decouples `TaskSensorRead` (producer) from `TaskSerialReport` (consumer). Sensor data (`ax, ay, az, temp, ts`) is packed into a `SensorData` struct and sent via `xQueueSend()`, while the reporter blocks on `xQueueReceive()` with zero CPU polling.
  - **Mutex (`serialMutex`):** Protects the shared `Serial` UART peripheral inside `safePrint()`. Only one task can hold the mutex at a time, preventing concurrent tasks from interleaving output mid-line.
  - **ISR + Binary Semaphore (`btnSem`):** Attaches a `FALLING`-edge interrupt on GPIO 4 (`INPUT_PULLUP`). The minimal `IRAM_ATTR btnISR()` calls `xSemaphoreGiveFromISR()` and yields if needed, waking `TaskButton` to handle 200 ms software debouncing and press counting safely outside interrupt context.
- **How to run it:**
  - **Wokwi Simulation:** [Open in Wokwi](https://wokwi.com/projects/483204651994781697)
  - **Files:** `week2/sketch.ino`, `week2/diagram.json`, `week2/libraries.txt`
  - Toggle `#define USE_MUTEX` between `0` and `1` to compare unprotected vs. mutex-protected Serial output.
- **Results:**
  - **Without Mutex (`USE_MUTEX 0`) — Garbled, interleaved output:**
    ```text
    [BUTTON] LED toggled
    ] t=32846ms | Ax=4.90 Ay=3.43 Az=5.39 | T=15.6C
    [REPORT] Button pressed! Count = 8
    [BUTTON[HEARTBEAT] t=33346ms | Ax=4.90 Ay=3.43 Az=5.39 | T=15.6C
    ] Button pressed! Count = 9
    [REPORT] LED toggled
    ] t=33846ms | Ax=4.90 Ay=3.43 Az=5.39 | T=15.6C
    ```
    ![Week 2 Without Mutex](week2/week2_no_mutex.png)
  - **With Mutex (`USE_MUTEX 1`) — Clean, atomic lines:**
    ```text
    [BUTTON] Button pressed! Count = 7
    [BUTTON] Button pressed! Count = 8
    [HEARTBEAT] LED toggled
    [REPORT] t=11346ms | Ax=4.90 Ay=3.43 Az=5.39 | T=15.6C
    [BUTTON] Button pressed! Count = 9
    [HEARTBEAT] LED toggled
    [REPORT] t=11846ms | Ax=4.90 Ay=3.43 Az=5.39 | T=15.6C
    ```
    ![Week 2 With Mutex](week2/week2_with_mutex.png)
- **What was hard and how I fixed it:** Demonstrating a real race condition on `Serial` required exposing the window between partial prints while multiple tasks were active. Adding a `#define USE_MUTEX` toggle and a mid-print delay when disabled clearly reproduced the garbled output, and re-enabling `serialMutex` completely eliminated the corruption.

---

## Tools
ESP32, Arduino-ESP32 (FreeRTOS), Wokwi Simulator, MPU6050, LittleFS, MQTT
