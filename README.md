# ReMoNet IoT Sensor Node

[PS-03](PS-03/PS-03.ino) is an Arduino sketch for an ESP32 and a BH1750 light sensor. It controls an active-high LED or relay output based on ambient light and reports the sensor reading and output state to a ReMoNet backend over MQTT.

## Hardware

| Signal | ESP32 connection |
| --- | --- |
| BH1750 SDA | GPIO 21 |
| BH1750 SCL | GPIO 22 |
| BH1750 power and ground | 3.3 V and GND |
| LED or compatible relay module input | GPIO 2 |

The sketch expects the BH1750 at I²C address `0x23`. Use a series resistor with an LED or a compatible driver or module with a relay.

## Setup

1. Install the ESP32 board package in the Arduino IDE and select your board and serial port.
2. Install **PubSubClient** and **ArduinoJson** through the Library Manager. The sketch uses the BH1750 directly through `Wire`.
3. Open `PS-03/PS-03.ino` and set `WIFI_SSID`, `WIFI_PASSWORD`, `MQTT_BROKER`, and `REG_TOKEN` in your local copy. It defaults to plain MQTT on port `1883` and expects a reachable broker and a compatible ReMoNet backend.
4. Upload the sketch and open the Serial Monitor at **115200 baud** to follow connection, registration, and message delivery.

## Device behavior

The node samples light every two seconds. By default, it turns the output on at or below **475 lux** and off at or above **500 lux**. Between those thresholds it holds the previous state. The backend can update both thresholds through the device's acknowledgment topic.

On first boot, the node publishes a registration request on `remo_reg` and listens on `remo_regOK`. It saves its assigned device ID in ESP32 flash for subsequent boots.

| MQTT topic | Purpose |
| --- | --- |
| `device_remo/<id>/telemetry` | JSON telemetry every five seconds after registration |
| `device_remo/<id>/status` | Online heartbeat every 60 seconds after registration |
| `device_remo/<id>/ack` | Telemetry acknowledgments by message ID and threshold updates |

The sketch tracks up to five unacknowledged telemetry messages in RAM and attempts each message up to five times, including its initial send. When the queue fills, it drops the oldest pending message. The `energy_saved_kwh` field is a placeholder metric.
