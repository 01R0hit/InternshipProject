/*
 * =============================================================================
 * Project: ReMoNet IoT Sensor Node
 * Description: 
 * Reads a BH1750 light sensor and controls a local LED relay via hysteresis.
 * Connects to Wi-Fi and an MQTT broker to publish telemetry and heartbeats.
 * Implements a reliable 5-attempt retry queue for unacknowledged messages
 * and uses Non-Volatile Storage (Preferences) to save registration state.
 * =============================================================================
 */

#include <Wire.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <stdlib.h>
#include <Preferences.h>

// ---------------------------------------------------------
// Macro Declarations (Hardware & Configurations)
// ---------------------------------------------------------
#define I2C_SDA_PIN 21
#define I2C_SCL_PIN 22
#define SERIAL_BAUD_RATE 115200
#define TELEMETRY_INTERVAL_MS 5000
#define HEARTBEAT_INTERVAL_MS 60000
#define LED_PIN 2
#define REG_RETRY_INTERVAL_MS 20000

#define BH1750_I2C_ADDRESS 0x23
#define BH1750_CMD_POWER_ON 0x01
#define BH1750_CMD_RESET 0x07
#define BH1750_CMD_CONT_H_RES 0x10
#define MQTT_MAX_ATTEMPTS 5
#define MQTT_QUEUE_SIZE 5
#define RETRY_CHECK_INTERVAL_MS 7000   

// ---------------------------------------------------------
// Cloud & Network Configurations
// ---------------------------------------------------------
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
const char* MQTT_BROKER = "YOUR_MQTT_BROKER"; 
const int MQTT_PORT = 1883;
const char* REG_TOKEN = "YOUR_REGISTRATION_TOKEN";

WiFiClient espClient;
PubSubClient mqttClient(espClient);

// ---------------------------------------------------------
// Global State Variables & Structs
// ---------------------------------------------------------

/* Structure to hold pending MQTT messages in the retry queue */
struct RetryMessage {
  String mid;
  String payload;
  String topic;
  int attemptCount;
};

RetryMessage retryQueue[MQTT_QUEUE_SIZE];
int currentQueueSize = 0;

unsigned long lastRetryCheckTime = 0;

String macAddress = "";
String dongleId = ""; // Populated during registration
bool isRegistered = false;

// Hysteresis Control Variables (Updated via Cloud ACKs)
uint16_t setpointLux = 500.0;
uint16_t hystLowerLux = 475.0;
String currentRelayState = "off";
float energySavedKwh = 0.0; // Mock accumulator

// Timers and Sequence Tracking
unsigned long lastTelemetryTime = 0;
unsigned long lastHeartbeatTime = 0;
unsigned long msgSequence = 1;
unsigned long lastSensorReadTime = 0;
uint16_t currentLux = 800.0;
unsigned long lastRegRequestTime = 0;
int BootID = 0;
Preferences preferences;

// ---------------------------------------------------------
// Function Prototypes
// ---------------------------------------------------------
void InitBh1750(void);
uint16_t ReadBh1750Lux(void);
void SetupWiFiAndTime();
void ReconnectMQTT();
void PerformRegistration();
void OnMqttMessage(char* topic, byte* payload, unsigned int length);
void PublishTelemetry(uint16_t currentLux);
void PublishHeartbeat();
void CheckRetryQueue();
String GetISO8601Time();

// ---------------------------------------------------------
// Setup Function
// ---------------------------------------------------------
/*
 * Function: setup()
 * Description: Called only once at boot. Initializes serial communication,
 * loads flash memory, initializes I2C sensors, connects to WiFi, 
 * and configures the MQTT client.
 */
void setup() {
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW); // Default relay state to OFF
  
  Serial.begin(SERIAL_BAUD_RATE);
  while (!Serial); 

  // Initialize Non-Volatile Storage to check for previous registration
  preferences.begin("remo", false);
  isRegistered = preferences.getBool("isRegistered", false);

  if (isRegistered) {
    dongleId = preferences.getString("dongleId", "");
    Serial.println("Loaded registration from flash! Dongle ID: " + dongleId);
  } else {
    Serial.println("No registration found in flash. Will request a new one.");
  }

  // Initialize the BH1750 Light Sensor over I2C
  Serial.println("Initializing BH1750 Light Sensor...");
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  InitBh1750();

  // Establish Network Connections
  SetupWiFiAndTime();
  macAddress = WiFi.macAddress();
  
  // Configure MQTT Connection
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setCallback(OnMqttMessage);
  
  // Generate a random Boot ID for unique message identification
  BootID = esp_random() & 0xFFFFF;
}

// ---------------------------------------------------------
// Main Non-Blocking Loop
// ---------------------------------------------------------
/*
 * Function: loop()
 * Description: Core program loop executed repeatedly. Handles MQTT reconnections,
 * processes time-based tasks (retries, sensor reads, telemetry),
 * and maintains the hysteresis logic.
 */
void loop() {
  // Ensure MQTT connection is alive
  if (!mqttClient.connected()) {
    ReconnectMQTT();
  }
  mqttClient.loop(); 

  unsigned long currentMillis = millis();

  // ---> Registration Retry Logic (Every 20 seconds) <---
  // If connected but unregistered, periodically re-send the registration request
  if (mqttClient.connected() && !isRegistered) {
    if (currentMillis - lastRegRequestTime >= REG_RETRY_INTERVAL_MS) { 
      Serial.println("No ACK received. Retrying registration...");
      PerformRegistration();
      lastRegRequestTime = currentMillis; 
    }
  }

  // ---> Process Retry Queue (Every 7 seconds) <---
  // Iterate through the queue to resend unacknowledged telemetry
  if (mqttClient.connected() && isRegistered && (currentMillis - lastRetryCheckTime >= RETRY_CHECK_INTERVAL_MS)) {
    CheckRetryQueue();
    lastRetryCheckTime = currentMillis;
  }

  // ---> 1. Process Hardware Sensor & Logic (Every 2 seconds) <---
  if (currentMillis - lastSensorReadTime >= 2000) {
    currentLux = ReadBh1750Lux();
    
    // Evaluate light level against thresholds to toggle the relay
    if (currentLux >= setpointLux) {
      digitalWrite(LED_PIN, LOW);
      currentRelayState = "off";
    } 
    else if (currentLux <= hystLowerLux) {
      digitalWrite(LED_PIN, HIGH);
      currentRelayState = "on";
    }
    
    lastSensorReadTime = currentMillis;
  }

  // ---> 2. Publish Telemetry at fixed intervals (Every 5 seconds) <---
  if (isRegistered && (currentMillis - lastTelemetryTime >= TELEMETRY_INTERVAL_MS)) {
    PublishTelemetry(currentLux);
    lastTelemetryTime = currentMillis;
  }

  // ---> 3. Publish Heartbeat at fixed intervals (Every 60 seconds) <---
  if (isRegistered && (currentMillis - lastHeartbeatTime >= HEARTBEAT_INTERVAL_MS)) {
    PublishHeartbeat();
    lastHeartbeatTime = currentMillis;
  }
}

// ---------------------------------------------------------
// Cloud Integration Functions
// ---------------------------------------------------------

/*
 * Function: SetupWiFiAndTime()
 * Description: Connects to the local network and synchronizes the 
 * internal RTC using an NTP server for accurate timestamps.
 */
void SetupWiFiAndTime() {
  Serial.print("Connecting to Wi-Fi");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nConnected! IP: " + WiFi.localIP().toString());
  
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  Serial.println("Syncing time...");
  struct tm timeinfo;
  
  while (!getLocalTime(&timeinfo, 10000)) {
    Serial.println("Waiting for NTP time sync...");
  }
}

/*
 * Function: ReconnectMQTT()
 * Description: Blocking function to re-establish the connection to the 
 * MQTT broker and handle initial topic subscriptions.
 */
void ReconnectMQTT() {
  while (!mqttClient.connected()) {
    Serial.println("Attempting MQTT connection...");
    String clientId = "ESP32Client-" + macAddress;
    
    if (mqttClient.connect(clientId.c_str())) {
      Serial.println("MQTT Connected");
      
      // Determine subscription logic based on registration state
      if (!isRegistered) {
        mqttClient.subscribe("remo_regOK");
        PerformRegistration();
      } else {
        String ackTopic = "device_remo/" + dongleId + "/ack";
        mqttClient.subscribe(ackTopic.c_str());
      }
    } else {
      Serial.print("Failed, rc=");
      Serial.print(mqttClient.state());
      Serial.println(" try again in 5 seconds");
      delay(5000);
    }
  }
}

/*
 * Function: PerformRegistration()
 * Description: Formats and publishes the initial device registration request.
 */
void PerformRegistration() {
  StaticJsonDocument<200> doc;
  doc["mac"] = macAddress;
  doc["token"] = REG_TOKEN;
  
  char buffer[200];
  serializeJson(doc, buffer);
  mqttClient.publish("remo_reg", buffer);
  lastRegRequestTime = millis(); 
  Serial.println("Registration request sent.");
}

/*
 * Function: OnMqttMessage()
 * Description: Callback function triggered when an MQTT message arrives.
 * Parses JSON payloads to handle successful registration, 
 * new setpoint commands, and telemetry acknowledgments.
 */
void OnMqttMessage(char* topic, byte* payload, unsigned int length) {
  String rxTopic = String(topic);
  
  StaticJsonDocument<512> doc;
  DeserializationError err = deserializeJson(doc, payload, length); 
  
  if (err) {
    Serial.print("JSON Parse failed: ");
    Serial.println(err.c_str());
    return;
  }

  // --- Handle Registration Response ---
  if (rxTopic == "remo_regOK" && !isRegistered) {
    if (doc["mac"].as<String>() == macAddress) {
      dongleId = doc["dongle_id"].as<String>();
      isRegistered = true;
      Serial.println("Registration Successful! Dongle ID: " + dongleId);
      
      // Save credentials to flash for future reboots
      preferences.putBool("isRegistered", true);
      preferences.putString("dongleId", dongleId);
      
      // Switch subscriptions from registration topic to device-specific ACK topic
      mqttClient.unsubscribe("remo_regOK");
      String ackTopic = "device_remo/" + dongleId + "/ack";
      mqttClient.subscribe(ackTopic.c_str());
      Serial.println("Subscribed to: " + ackTopic);
    }
  }
  
  // --- Handle Cloud Commands / ACKs ---
  if (isRegistered && rxTopic.endsWith("/ack")) {
    
    // Command: Update Hysteresis logic parameters
    if (doc.containsKey("cmd") && doc["cmd"] == "setpoint") {
      setpointLux = doc["setpoint_lux"];
      hystLowerLux = doc["hyst_lower_lux"];
      Serial.println("Received new Setpoint: " + String(setpointLux));
    }
    // Command: Acknowledge a specific telemetry message
    else if (doc.containsKey("ok") && doc["ok"] == true) {
      String ackMid = doc["mid"].as<String>();
      Serial.println("Message ACK received for MID: " + ackMid);
      
      // Process the queue: Remove the acknowledged message by shifting elements left
      for (int i = 0; i < currentQueueSize; i++) {
        if (retryQueue[i].mid == ackMid) {
          for (int j = i; j < currentQueueSize - 1; j++) {
            retryQueue[j] = retryQueue[j + 1];
          }
          currentQueueSize--;
          Serial.println("Removed from queue. New size: " + String(currentQueueSize));
          break; // Exit loop once the target is found and removed
        }
      }
    }
  }
}

/*
 * Function: PublishTelemetry()
 * Description: Constructs the JSON telemetry frame, publishes it immediately, 
 * and pushes it to the back of the retry queue. Drops the oldest
 * message if the queue is full.
 */
void PublishTelemetry(uint16_t currentLux) {
  char midBuffer[32];
  
  // Format the Message ID using the Session BootID and an incrementing sequence
  sprintf(midBuffer, "%X-%08lu" , BootID, msgSequence++);
  String uniqueMid = String(midBuffer);
  
  // Build the JSON Payload
  StaticJsonDocument<256> doc;
  doc["mid"] = uniqueMid;
  doc["ts"] = GetISO8601Time();
  doc["seq"] = msgSequence - 1; 
  
  JsonObject data = doc.createNestedObject("data");
  data["lux"] = currentLux;
  data["relay_state"] = currentRelayState;
  data["energy_saved_kwh"] = energySavedKwh;
  data["setpoint_lux"] = setpointLux;
  data["hyst_lower_lux"] = hystLowerLux;
  
  char payloadBuffer[256];
  serializeJson(doc, payloadBuffer);
  String topic = "device_remo/" + dongleId + "/telemetry";
  
  // 1. Publish immediately to the broker
  mqttClient.publish(topic.c_str(), payloadBuffer);
  Serial.print("Published Telemetry MID: ");
  Serial.println(uniqueMid);

  // 2. Safely manage the retry queue boundaries
  if (currentQueueSize >= MQTT_QUEUE_SIZE) {
    Serial.println("Queue Full. Discarding oldest unacknowledged message to make room.");
    // Shift left to overwrite and drop the oldest element at index 0
    for (int i = 0; i < MQTT_QUEUE_SIZE - 1; i++) {
      retryQueue[i] = retryQueue[i + 1];
    }
    currentQueueSize--; 
  }

  // 3. Append the new message to the queue for tracking
  retryQueue[currentQueueSize].mid = uniqueMid;
  retryQueue[currentQueueSize].payload = String(payloadBuffer);
  retryQueue[currentQueueSize].topic = topic;
  retryQueue[currentQueueSize].attemptCount = 1;
  currentQueueSize++;
  
  Serial.println("Message added to retry queue. Size: " + String(currentQueueSize));
}

/*
 * Function: CheckRetryQueue()
 * Description: Iterates through pending messages, increments their attempt counters,
 * and republishes them. Discards messages that exceed maximum attempts.
 */
void CheckRetryQueue() {
  if (currentQueueSize == 0) return; // Exit early if queue is empty

  for (int i = 0; i < currentQueueSize; i++) {
    retryQueue[i].attemptCount++; 

    // If under threshold, attempt to re-publish
    if (retryQueue[i].attemptCount <= MQTT_MAX_ATTEMPTS) {
      mqttClient.publish(retryQueue[i].topic.c_str(), retryQueue[i].payload.c_str());
      Serial.print("Retrying message MID: " + retryQueue[i].mid + ". ");
      Serial.println("Attempt: " + String(retryQueue[i].attemptCount));
    } 
    // If over threshold, consider the message dead and discard it
    else {
      Serial.println("Message MID: " + retryQueue[i].mid + " discarded. Max attempts reached.");
      
      // Shift array left to delete the dead element
      for (int j = i; j < currentQueueSize - 1; j++) {
        retryQueue[j] = retryQueue[j + 1];
      }
      currentQueueSize--;
      
      // Decrement iterator to correctly evaluate the element that just slid into the current index
      i--; 
      Serial.println("Queue size updated: " + String(currentQueueSize));
    }
  }
}

/*
 * Function: PublishHeartbeat()
 * Description: Sends a lightweight status message to verify device connection state.
 */
void PublishHeartbeat() {
  String topic = "device_remo/" + dongleId + "/status";
  mqttClient.publish(topic.c_str(), "{\"status\":\"online\"}");
  Serial.println("Heartbeat sent.");
}

/*
 * Function: GetISO8601Time()
 * Description: Fetches the local time and formats it as an ISO-8601 timestamp string.
 */
String GetISO8601Time() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) {
    return "1970-01-01T00:00:00Z"; // Fallback timestamp if NTP fails
  }
  char timeStringBuff[30];
  strftime(timeStringBuff, sizeof(timeStringBuff), "%Y-%m-%dT%H:%M:%SZ", &timeinfo);
  return String(timeStringBuff);
}

// ---------------------------------------------------------
// Original BH1750 Driver Functions
// ---------------------------------------------------------

/*
 * Function: InitBh1750()
 * Description: Sends I2C commands to power on and configure the sensor
 * into Continuous High-Resolution Mode.
 */
void InitBh1750(void) {
  Wire.beginTransmission(BH1750_I2C_ADDRESS);
  Wire.write(BH1750_CMD_POWER_ON);
  Wire.endTransmission();
  
  Wire.beginTransmission(BH1750_I2C_ADDRESS);
  Wire.write(BH1750_CMD_RESET);
  Wire.endTransmission();

  Wire.beginTransmission(BH1750_I2C_ADDRESS);
  Wire.write(BH1750_CMD_CONT_H_RES);
  Wire.endTransmission();

  // Give the sensor adequate time to complete its first measurement cycle
  delay(180); 
}

/*
 * Function: ReadBh1750Lux()
 * Description: Requests 2 bytes of data from the sensor over I2C, 
 * combines them, and calculates the final Lux value.
 */
uint16_t ReadBh1750Lux(void) {
  uint8_t ui8HighByte = 0;
  uint8_t ui8LowByte = 0;
  uint16_t ui16RawResult = 0;

  Wire.requestFrom(BH1750_I2C_ADDRESS, 2);
  if (Wire.available() >= 2) {
    ui8HighByte = Wire.read();
    ui8LowByte = Wire.read();
  }
  
  // Combine high and low bytes and apply the manufacturer's scaling factor
  ui16RawResult = (uint16_t)(ui8HighByte << 8) | ui8LowByte;
  return ui16RawResult / 1.2;
}