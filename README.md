# Multitasking Sensor Hub with FreeRTOS (ESP32)

An ESP32 firmware architecture demonstrating concurrent FreeRTOS tasks, inter-task communication (queues, mutexes, ISRs), LittleFS flash logging with rotation, resilient MQTT publishing, task watchdog recovery, and stack/heap profiling.

## Pinout (Wokwi & Hardware)
| Component | Pin | ESP32 GPIO | Notes |
| :--- | :--- | :--- | :--- |
| **MPU6050** | SDA / SCL | GPIO 21 / GPIO 22 | Default I2C (`3V3`, `GND`) |
| **LED** | Anode | GPIO 2 | Via 220 Ω resistor to `GND` |
| **Pushbutton** | Signal | GPIO 4 | `INPUT_PULLUP`, `FALLING` to `GND` |

---

## Week 1: Tasks and Scheduling

### Task Architecture
```mermaid
flowchart TD
    S[FreeRTOS Scheduler · Core 1] --> T1["Sensor Task\nPriority: 3 | Period: 200ms\nvTaskDelayUntil()"]
    S --> T2["LED Heartbeat Task\nPriority: 2 | Period: 500ms\nvTaskDelay()"]
    S --> T3["Serial Reporter Task\nPriority: 1 | Period: 1000ms\nvTaskDelay()"]
```

- **What I built:** Split ESP32 firmware out of `loop()` into 3 concurrent FreeRTOS tasks pinned to Core 1 with distinct priorities (`3`, `2`, `1`), using non-blocking `vTaskDelayUntil()` / `vTaskDelay()` and `millis()` period logging.
- **How to run it:** [Open in Wokwi](https://wokwi.com/projects/483204651994781697) · Files: `week_1/Esp32_RTOS_MULTITASKING.ino`, `week_1/diagram.json` (`115200` baud).
- **Results:** Verified accurate periodic execution across all three tasks using `millis()` timestamp deltas without task starvation.
  ![Week 1 Wokwi Simulation](week_1/screenshot_wowki.png)
- **What was hard & how I fixed it:** Moving away from blocking `delay()` in `loop()`. Using `vTaskDelayUntil()` for the highest-priority sensor task prevented cumulative timing drift.

---

## Week 2: Queues, Mutexes, and Interrupts

### Synchronization Architecture
```mermaid
flowchart LR
    MPU[MPU6050 I2C] --> T1["TaskSensorRead\nPriority: 3 | 500ms"]
    T1 -->|xQueueSend| Q[(sensorQueue)]
    Q -->|xQueueReceive| T2["TaskSerialReport\nPriority: 2"]
    BTN[GPIO 4 Button] -->|FALLING ISR| SEM((btnSem))
    SEM -->|xSemaphoreTake| T3["TaskButton\nPriority: 3 | 200ms Debounce"]
    T4["TaskHeartbeat\nPriority: 2 | 500ms"] --> MTX{serialMutex}
    T2 --> MTX
    T3 --> MTX
    MTX --> UART[Serial Monitor]
```

- **What I built:** Integrated live **MPU6050** acceleration and temperature readings and added three synchronization primitives across 4 tasks:
  - **Queue (`sensorQueue`):** Decouples `TaskSensorRead` from `TaskSerialReport` by passing `SensorData` structs with zero CPU polling.
  - **Mutex (`serialMutex`):** Guards `Serial` inside `safePrint()` so concurrent tasks cannot interleave output mid-line.
  - **ISR + Binary Semaphore (`btnSem`):** Minimal `IRAM_ATTR btnISR()` signals `TaskButton` via `xSemaphoreGiveFromISR()` for 200 ms debounced press counting.
- **How to run it:** [Open in Wokwi](https://wokwi.com/projects/483204651994781697) · Files: `week_2/esp32_multitasking_rtos.ino`, `week_2/diagram_2.json`. Toggle `#define USE_MUTEX` (`0` vs `1`) to compare unprotected vs. mutex-protected output.
- **Results:**
  - **Without Mutex (`USE_MUTEX 0`) — Garbled, interleaved output:**
    ```text
    [BUTTON] LED toggled
    ] t=32846ms | Ax=4.90 Ay=3.43 Az=5.39 | T=15.6C
    [REPORT] Button pressed! Count = 8
    [BUTTON[HEARTBEAT] t=33346ms | Ax=4.90 Ay=3.43 Az=5.39 | T=15.6C
    ] Button pressed! Count = 9
    ```
    ![Week 2 Without Mutex](week_2/screenshot_without_mutex.png)
  - **With Mutex (`USE_MUTEX 1`) — Clean, atomic lines:**
    ```text
    [BUTTON] Button pressed! Count = 7
    [HEARTBEAT] LED toggled
    [REPORT] t=11346ms | Ax=4.90 Ay=3.43 Az=5.39 | T=15.6C
    ```
    ![Week 2 With Mutex](week_2/screenshot_with_mutex.png)
- **What was hard & how I fixed it:** Reproducing a visible UART race condition required widening the mid-print window when `USE_MUTEX` is `0`; re-enabling `serialMutex` completely eliminated the corruption.

---

## Week 3: Storage and Connectivity (LittleFS + MQTT)

### Dual-Core Pipeline
```mermaid
flowchart LR
    subgraph Core1 [Core 1 · Real-Time & Storage]
        S["TaskSensorRead\nPriority: 3 | 1000ms"] -->|xQueueSend| LQ[(logQueue)]
        LQ --> L["TaskLogger\nPriority: 2"]
        L -->|fsMutex| FS[("LittleFS\n/log.csv → /log.bak")]
        B["TaskButton\nPriority: 3"] -->|fsMutex| FS
        H["TaskHeartbeat\nPriority: 1 | 500ms"]
    end
    subgraph Core0 [Core 0 · Networking]
        S -->|Ring Buffer · 20 items| MQ[(mqttQueue)]
        MQ -->|Peek → Publish → Pop| M["TaskMQTT\nPriority: 2 | Auto-Reconnect"]
        M --> BRK[broker.hivemq.com]
    end
```

- **What I built:** Expanded the firmware to 5 concurrent tasks across both cores:
  - **LittleFS Logger (`TaskLogger`, Core 1):** Appends timestamped CSV rows (`ts,ax,ay,az,temp`) to `/log.csv` under `fsMutex` and rotates `/log.csv` → `/log.bak` at `2048 B`.
  - **MQTT Publisher & Auto-Reconnect (`TaskMQTT`, Core 0):** Connects to `Wokwi-GUEST` Wi-Fi and `broker.hivemq.com:1883` via `PubSubClient`, publishing JSON to `altrion/yuuvikruz/sensorhub` with automatic Wi-Fi/MQTT recovery.
  - **Offline Buffering (`mqttQueue`):** Buffers up to 20 readings while offline (dropping oldest if full) and peeks before dequeuing so payloads are only removed after a confirmed publish.
  - **Button Diagnostics (`TaskButton`):** Prints live `/log.csv` size, `/log.bak` size, and queued MQTT count on press.
- **How to run it:** [Open in Wokwi](https://wokwi.com/projects/483204651994781697) · Files: `week_3/sketch.ino`, `week_3/diagram_3.json`. Subscribe to `altrion/yuuvikruz/sensorhub` on `broker.hivemq.com` (Port `8884`, SSL).
- **Results:**
  ```text
  [NET] Wi-Fi offline (buffered=3). Reconnecting...
  [MQTT] Connected to broker.hivemq.com
  [LITTLEFS] Logged t=81426ms | size=2046/2048 B
  [LITTLEFS] Log rotated (2072 bytes -> /log.bak)
  [BUTTON] Press #7 | log.csv=873 B | log.bak=2072 B | queued=0
  ```
  ![Week 3 LittleFS Log Rotation](week_3/rotation_log.png)
  ![Week 3 Post-Rotation Status](week_3/status_log.png)
  ![Week 3 HiveMQ Live Data](week_3/mqtt_log.png)
- **What was hard & how I fixed it:** `LittleFS.begin(true)` initially failed in Wokwi with `partition "spiffs" could not be found`. Adding a custom `partitions.csv` with a `spiffs` data partition fixed the mount error and enabled persistent logging and rotation.

---

## Week 4: Reliability, Watchdogs, and Soak Testing

### System Architecture & Task Table
| Task | Core | Priority | Period / Trigger | Allocated Stack | Min Free Stack (HWM) | WDT Monitored | Role |
| :--- | :---: | :---: | :--- | :---: | :---: | :---: | :--- |
| **`TaskSensorRead`** | 1 | 3 | `1000 ms` (`vTaskDelayUntil`) | `3072 B` | `1488 B` | Yes | Samples MPU6050 over I2C; feeds `logQueue` & `mqttQueue` |
| **`TaskButton`** | 1 | 3 | GPIO 4 `FALLING` ISR (`btnSem`) | `2048 B` | `1416 B` | No | 200 ms debounced press counter & diagnostics |
| **`TaskLogger`** | 1 | 2 | Event-driven (`logQueue`) | `3584 B` | `820 B` | Yes | Appends CSV to LittleFS; rotates `/log.csv` → `/log.bak` at `2048 B` |
| **`TaskMQTT`** | 0 | 2 | Event-driven (`mqttQueue`) | `6144 B` | `3384 B` | No | Wi-Fi/MQTT auto-reconnect + peek-before-dequeue publishing |
| **`TaskHeartbeat`** | 1 | 1 | `500 ms` (`vTaskDelay`) | `1536 B` | `744 B` | Yes | Toggles status LED on GPIO 2 |
| **`TaskMonitor`** | 1 | 1 | `10 s` (`vTaskDelay`) | `3072 B` | `1312 B` | No | Prints uptime, drops, reconnects, heap, & stack HWMs; listens for `'h'` hang trigger |

- **What I built:**
  - **Task Watchdog (`esp_task_wdt`):** Configured a 5-second Task Watchdog Timer monitoring `TaskSensorRead`, `TaskLogger`, and `TaskHeartbeat`. Sending `'h'` over Serial intentionally locks `TaskSensorRead` in an infinite loop, triggering a `TASK_WDT` panic/reboot and logging `[BOOT] Reset reason: TASK_WDT (Watchdog Recovery)` on restart.
  - **Stack & Heap Profiling:** Added `TaskMonitor` to report `uxTaskGetStackHighWaterMark()`, `ESP.getFreeHeap()`, and `ESP.getMinFreeHeap()` every 10 seconds, then right-sized all 6 task stacks with safe headroom.
  - **Soak-Test Instrumentation:** Added live counters for total readings, dropped LittleFS/MQTT items, and Wi-Fi/MQTT reconnects.
- **How to run it:** [Open in Wokwi](https://wokwi.com/projects/483204651994781697) · Files in `week_4/` (`sketch.ino`, `diaghram,_4.json`, `partitions.csv`, `soak_test_log.txt`). Type `h` in the Serial Monitor to test watchdog hang recovery.
- **Soak-Test Results (1-Hour Target & 4.6-Hour Extended Run):**

| Metric | 1-Hour Mark (`3608 s`) | Extended Run (`16867 s` / 4.6 hr) |
| :--- | :--- | :--- |
| **Total Readings** | `3,606` | `16,865` |
| **Dropped (LittleFS Log)** | `0` | `0` |
| **Dropped (MQTT Buffer)** | `0` | `8,621` *(after Wokwi Wi-Fi gateway dropped at ~2.3 hr)* |
| **Wi-Fi / MQTT Reconnects** | `2` / `4` | `2,943` / `5` |
| **Free Heap / Min Free Heap** | `202,956 B` / `190,936 B` | `204,868 B` / `190,936 B` |
| **Memory Leaks / False WDT Resets** | `0` | `0` |

- **Evidence & Demo:**
  - **Demo Video:** [Watch Project Demo (`Final_Video.mp4` on Google Drive)](https://drive.google.com/drive/folders/1V23irgbtQVOH61cwMGOO73r9KZ3u0ETA?usp=drive_link) *(also archived in `Final_Video.zip`)*
  - **Soak-Test Log:** [View 1-Hour Soak-Test Health Log (`soak_test_log.txt`)](week_4/soak_test_log.txt)
  - **Watchdog Trigger & Hang Simulation:**
    ![Week 4 Watchdog Trigger](week_4/Screenshot%202026-12-23%20215346.png)
  - **Boot, LittleFS Mount & Offline Buffering:**
    ![Week 4 Boot and Offline Buffering](week_4/Screenshot%202026-12-23%20220022.png)
  - **Live HiveMQ Telemetry:**
    ![Week 4 HiveMQ Live Data](week_4/Screenshot%202026-12-23%20220137.png)
- **What was hard & how I fixed it:** Keeping the system resilient across both real-time hangs and long-term network outages. Separating network I/O onto Core 0 ensured that even when Wokwi's virtual Wi-Fi went offline after 2.3 hours, Core 1 continued sampling, rotating LittleFS logs with zero drops, and feeding the watchdog without stalling.

---

## Tools
ESP32 · Arduino-ESP32 (FreeRTOS) · Wokwi Simulator · MPU6050 · LittleFS · PubSubClient (MQTT) · HiveMQ
