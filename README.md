# Smart Cold-Chain & Environment Monitor (IoT Capstone)

An end-to-end IoT telemetry and alerting system built on an **ESP32 (Wokwi simulation)**, **MQTT**, and a **real-time web dashboard**. It monitors temperature and humidity, triggers local + remote over-temperature alarms, survives Wi-Fi/broker outages without dropping alerts, and supports bidirectional control.

## System Diagram

```mermaid
flowchart LR
    subgraph Device["Edge Device (ESP32 + Wokwi)"]
        DHT["DHT22 Sensor\n(GPIO 4)"] --> MCU["ESP32 Firmware\n• Non-blocking loop\n• 15s Hardware WDT\n• 20-slot Ring Buffer\n• NVS Flash Config"]
        MCU --> ACT["Local Actuators\n• Green LED (GPIO 18)\n• Red LED (GPIO 19)\n• Buzzer (GPIO 21)"]
        SEC["secrets.h\n(Gitignored)"] -.-> MCU
    end

    subgraph Transport["Transport Layer (MQTT)"]
        BROKER["MQTT Broker\nTCP :1883 / WSS :8084\n• LWT (offline detection)\n• Retained Device State"]
    end

    subgraph Dashboard["Human Interface (dashboard/index.html)"]
        UI["Web Dashboard\n• Live Chart.js Graphs\n• Online/Offline Badge\n• Threshold Slider & Eco Mode\n• Buzzer Mute Override"]
    end

    MCU -- "Publish JSON\ncoldchain/{id}/telemetry\ncoldchain/{id}/status (LWT)" --> BROKER
    BROKER -- "WebSocket Push" --> UI
    UI -- "Publish Commands\ncoldchain/{id}/cmd" --> BROKER
    BROKER -- "Subscribe (QoS 1)" --> MCU
```

## Demo & Evidence

### Wokwi ESP32 Simulation Circuit
![Wokwi Circuit](docs/wokwi-circuit.png)

### Live MQTT Web Dashboard
![Live Dashboard](docs/dashboard-live.png)
