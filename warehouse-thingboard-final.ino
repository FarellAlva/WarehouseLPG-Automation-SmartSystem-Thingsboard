#include <SPI.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <MFRC522.h>
#include <DHT.h>
#include <ArduinoJson.h>

#define DHTTYPE DHT22

// ===== HARDWARE PINS =====
#define LIGHT_RELAY 26
#define FAN_RELAY 27
#define LED_A 16
#define LED_B 17
#define MQ2A 32 
#define MQ2B 34 
#define BUZZER 15
#define DHT_PIN 14
#define RFID_SS 5
#define RFID_RST 4

// ===== WIFI =====
const char *ssid = "Pradita University";
const char *password = "KampusPradita";

// ===== MQTT Broker (ThingsBoard) =====
const char *mqtt_broker = "192.168.112.127";
const int mqtt_port = 1883;
const char *topic_telemetry = "v1/devices/me/telemetry"; 
const char *topic_rpc_sub   = "v1/devices/me/rpc/request/+"; 
const char *thingsboard_token = "iMCMFOBeB7vLd31OBnzn";

// ===== OBJECT INSTANCES =====
DHT dht(DHT_PIN, DHTTYPE);
MFRC522 rfid(RFID_SS, RFID_RST);
WiFiClient espClient;
PubSubClient client(espClient);

// ===== RFID =====
byte allowedUid[4] = {0xA3, 0x4C, 0x0E, 0x14};

// ===== TIMING =====
unsigned long lastMeasurement = 0;
const unsigned long interval = 1000;

// ===== MQ2 Calibration & Thresholds =====
int mq2a_base = 0;
int mq2b_base = 0;
const int mq2_danger_threshold = 1000; 
float wildfire_temperature_threshold = 50.0; 

// ===== Runtime variables =====
float temperature = 0;
int mq2a_ppm = 0;
int mq2b_ppm = 0;

// ===== Control State (RPC Variables) =====
bool lightState = true; // Default ON

// ===== FAN MODE =====
enum FanMode { AUTO_MODE, MANUAL_OFF };
FanMode fanMode = AUTO_MODE;

// ===== Emergency Logic Variables =====
bool is_emergency = false;
bool pending_recovery = false;       
unsigned long recovery_start_time = 0; 
const unsigned long recovery_delay = 3000; 

// ===== Emergency Effects =====
unsigned long lastBlink = 0;
bool ledToggle = false;
unsigned long lastBuzz = 0;
int buzzInterval = 1000; 

// ===== Buzzer =====
unsigned long buzzerTimer = 0;
bool buzzerState = false;
int buzzerFrequency = 0;
int buzzerDuration = 0;

// =====================================================
// WIFI
// =====================================================
void connectWiFi() {
    WiFi.begin(ssid, password);
    Serial.print("Connecting to WiFi");
    while (WiFi.status() != WL_CONNECTED) {
        Serial.print(".");
        delay(500);
    }
    Serial.println("\nWiFi Connected!");
}

// =====================================================
// RPC HANDLER
// =====================================================
void handleRpc(char* topic, byte* payload, unsigned int length) {
    String strTopic = String(topic);
    String requestId = strTopic.substring(strTopic.lastIndexOf('/') + 1);

    String jsonString = "";
    for (unsigned int i = 0; i < length; i++) {
        jsonString += (char)payload[i];
    }
    
    Serial.println("\n[RPC] ==================================");
    Serial.print("[RPC] Request ID: "); Serial.println(requestId);
    Serial.print("[RPC] Payload: "); Serial.println(jsonString);

    StaticJsonDocument<200> doc;
    DeserializationError error = deserializeJson(doc, jsonString);

    if (error) {
        Serial.print("[RPC] JSON Parsing Failed: "); Serial.println(error.c_str());
        return;
    }
    
    const char* method = doc["method"];
    Serial.print("[RPC] Method Detected: "); Serial.println(method);

    String responsePayload = ""; 

    if (strcmp(method, "setLight") == 0) {
        bool params = doc["params"];
        lightState = params; 
        Serial.print("[RPC] ACTION: Light State updated to -> "); 
        Serial.println(lightState ? "ON" : "OFF");
        responsePayload = params ? "true" : "false"; 
    }
    else if (strcmp(method, "setFan") == 0) {
        bool params = doc["params"];
        if (params) {
            fanMode = AUTO_MODE;
            Serial.println("[RPC] ACTION: Fan Mode updated to -> AUTO (Default ON)");
        } else {
            fanMode = MANUAL_OFF;
            Serial.println("[RPC] ACTION: Fan Mode updated to -> MANUAL OFF");
        }
        responsePayload = params ? "true" : "false";
    }
    else if (strcmp(method, "getLight") == 0) {
        Serial.println("[RPC] ACTION: Sending current Light State...");
        responsePayload = lightState ? "true" : "false";
    }
    else if (strcmp(method, "getFan") == 0) {
        Serial.println("[RPC] ACTION: Sending current Fan Mode...");
        responsePayload = (fanMode == AUTO_MODE) ? "true" : "false";
    }

    if (responsePayload != "") {
        String responseTopic = "v1/devices/me/rpc/response/" + requestId;
        client.publish(responseTopic.c_str(), responsePayload.c_str());
        Serial.print("[RPC] Response Sent: "); Serial.println(responsePayload);
    }
    Serial.println("[RPC] ==================================\n");
}

// =====================================================
// MQTT CONNECT
// =====================================================
void connectMQTT() {
    client.setServer(mqtt_broker, mqtt_port);
    client.setCallback(handleRpc);

    while (!client.connected()) {
        Serial.print("Connecting to MQTT...");
        if (client.connect("ESP32_Warehouse", thingsboard_token, NULL)) {
            Serial.println("Connected!");
            client.subscribe(topic_rpc_sub);
        } else {
            Serial.print("Failed, rc="); Serial.println(client.state());
            delay(5000);
        }
    }
}

// =====================================================
// MQ2 Logic
// =====================================================
void calibrateMQ2() {
    long tA = 0, tB = 0;
    Serial.println("Calibrating MQ2...");
    for(int i=0; i<30; i++) {
        tA += analogRead(MQ2A);
        tB += analogRead(MQ2B);
        delay(30);
    }
    mq2a_base = tA / 30;
    mq2b_base = tB / 30;
}

int estimatePPM(int rawADC, int baseADC) {
    int deltaADC = max(0, rawADC - baseADC);
    float estimatedPPM = 200 + (deltaADC * 0.533);
    return (int)estimatedPPM;
}

// =====================================================
// Buzzer Functions (SUARA DIBEDAKAN DISINI)
// =====================================================

// 1. Fungsi Umum Non-Blocking (untuk Alarm Emergency)
void beep(int frequency, int duration) {
    buzzerFrequency = frequency;
    buzzerDuration = duration;
    buzzerState = true;
    buzzerTimer = millis();
    tone(BUZZER, buzzerFrequency);
}

// 2. SUARA SUKSES (AUTHORIZED)
// Nada Tinggi (2500Hz), Singkat (150ms) -> "Ting!"
void soundAuthorized() {
    tone(BUZZER, 2500); 
    delay(150); 
    noTone(BUZZER);
}

// 3. SUARA GAGAL (DENIED)
// Nada Rendah (500Hz), Dua kali cepat -> "Toet-Toet"
void soundDenied() {
    tone(BUZZER, 500); delay(150); noTone(BUZZER);
    delay(100);
    tone(BUZZER, 500); delay(150); noTone(BUZZER);
}

// 4. SUARA GAGAL KIRIM / ERROR
// Nada Rendah Panjang -> "Toooooet"
void soundError() {
    tone(BUZZER, 300); delay(800); noTone(BUZZER);
}

// 5. SUARA RESET SISTEM (Balik Normal)
// Dua kali nada sedang
void soundSystemReset() {
    tone(BUZZER, 2000); delay(100); noTone(BUZZER);
    delay(100);
    tone(BUZZER, 2000); delay(100); noTone(BUZZER);
}

void updateBuzzer() {
    if (buzzerState && millis() - buzzerTimer >= buzzerDuration) {
        noTone(BUZZER);
        buzzerState = false;
    }
}

// =====================================================
// RFID Logic 
// =====================================================
bool checkUidMatch(byte *uid) {
    for (int i = 0; i < 4; i++) {
        if (uid[i] != allowedUid[i]) return false;
    }
    return true;
}

void accessCheck() {
    if(rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial()) {
        String uidStr = "";
        for (byte i = 0; i < rfid.uid.size; i++) {
            if(rfid.uid.uidByte[i] < 0x10) uidStr += "0";
            uidStr += String(rfid.uid.uidByte[i], HEX);
            if(i < rfid.uid.size - 1) uidStr += "-";
        }
        uidStr.toUpperCase();

        bool granted = checkUidMatch(rfid.uid.uidByte);
        
        Serial.print("\n[RFID] Card Detected: "); Serial.println(uidStr);
        
        if (is_emergency) {
            Serial.println("[RFID] EMERGENCY OVERRIDE: Access Automatically GRANTED.");
            granted = true; 
        } else {
             Serial.print("[RFID] Status: "); Serial.println(granted ? "ACCESS GRANTED" : "ACCESS DENIED");
        }

        String accessStr = granted ? "true" : "false";
        String payload = "{\"rfid_uid\":\"" + uidStr + "\",\"access\":" + accessStr + "}";
        
        // === CEK APAKAH BERHASIL PUBLISH KE THINGSBOARD ===
        if (client.publish(topic_telemetry, payload.c_str())) {
            Serial.println("[MQTT] RFID Data Sent Successfully!");
            
            // JIKA TERKIRIM, BUNYI SESUAI STATUS KARTU
            if (granted) {
                soundAuthorized(); // Bunyi Ting!
            } else {
                soundDenied();     // Bunyi Toet-toet!
            }
            
        } else {
            Serial.println("[MQTT] ERROR: RFID Data Publish FAILED (Buffer Full or Connection Lost)");
            soundError(); // Bunyi Error Panjang
        }

        rfid.PICC_HaltA();
        rfid.PCD_StopCrypto1();
    }
}

// =====================================================
// Emergency Logic & RESET STATE
// =====================================================
void checkCondition() {
    bool current_danger = (mq2a_ppm >= mq2_danger_threshold || mq2b_ppm >= mq2_danger_threshold || temperature >= wildfire_temperature_threshold);

    if (current_danger) {
        pending_recovery = false; 
        if (!is_emergency) {
            is_emergency = true;
            Serial.println("\n[ALERT] !!! EMERGENCY TRIGGERED !!!");
            beep(2000, 500); 
        }
    } 
    else {
        if (is_emergency) {
            if (!pending_recovery) {
                pending_recovery = true;
                recovery_start_time = millis();
                Serial.println("\n[INFO] Sensors Safe. Entering Recovery Mode (Waiting 3s)...");
            } 
            else {
                if (millis() - recovery_start_time >= recovery_delay) {
                    
                    is_emergency = false;
                    pending_recovery = false;
                    
                    fanMode = AUTO_MODE; 
                    lightState = true;

                    Serial.println("\n[INFO] Recovery Complete. System Reset.");
                    soundSystemReset(); // Bunyi Reset
                }
            }
        }
    }
}

// =====================================================
// RELAY CONTROL
// =====================================================
void updateRelays() {
    // 1. LAMPU
    if (is_emergency) {
        digitalWrite(LIGHT_RELAY, HIGH); 
    } else {
        digitalWrite(LIGHT_RELAY, lightState ? HIGH : LOW); 
    }

    // 2. KIPAS
    if (fanMode == MANUAL_OFF) {
        digitalWrite(FAN_RELAY, LOW); 
    }
    else { // AUTO
        if (is_emergency) {
            digitalWrite(FAN_RELAY, LOW); 
        } else {
            digitalWrite(FAN_RELAY, HIGH); 
        }
    }
}

// =====================================================
// Emergency Effects
// =====================================================
void updateEmergencyEffects() {
    unsigned long now = millis();

    updateRelays(); 

    if (is_emergency) {
        if (now - lastBlink >= 500) {
            lastBlink = now;
            ledToggle = !ledToggle;
            digitalWrite(LED_A, ledToggle);
            digitalWrite(LED_B, !ledToggle);
        }
        if (now - lastBuzz >= buzzInterval) {
            lastBuzz = now;
            beep(2000, 300);
        }
    } else {
        digitalWrite(LED_A, LOW);
        digitalWrite(LED_B, LOW);
        if(!buzzerState) noTone(BUZZER); 
    }
}

// =====================================================
// MAIN LOOP
// =====================================================
void loop() {
    unsigned long now = millis();

    if (!client.connected()) connectMQTT();
    client.loop();

    if (now - lastMeasurement >= interval) {
        lastMeasurement = now;

        float temp_read = dht.readTemperature();
        if (!isnan(temp_read)) temperature = temp_read;

        int rawA = analogRead(MQ2A);
        int rawB = analogRead(MQ2B);
        mq2a_ppm = estimatePPM(rawA, mq2a_base);
        mq2b_ppm = estimatePPM(rawB, mq2b_base);

        Serial.print("[SENSOR] T:"); Serial.print(temperature);
        Serial.print(" MQ2A:"); Serial.print(mq2a_ppm);
        Serial.print(" MQ2B:"); Serial.println(mq2b_ppm);

        checkCondition();

        String payload = "{";
        payload += "\"temperature\":" + String(temperature) + ",";
        payload += "\"mq2a\":" + String(mq2a_ppm) + ","; 
        payload += "\"mq2b\":" + String(mq2b_ppm) + ","; 
        payload += "\"emergency\":" + String(is_emergency ? "true" : "false") + ",";
        payload += "\"fan_state\":" + String(digitalRead(FAN_RELAY) == HIGH ? "true" : "false") + ",";
        payload += "\"light_state\":" + String(digitalRead(LIGHT_RELAY) == HIGH ? "true" : "false") + ",";
        
        String strMode = (fanMode == AUTO_MODE) ? "AUTO" : "OFF";
        payload += "\"fan_mode\":\"" + strMode + "\""; 
        payload += "}";

        client.publish(topic_telemetry, payload.c_str());
    }

    accessCheck();
    updateBuzzer();
    updateEmergencyEffects();
}

// =====================================================
// SETUP
// =====================================================
void setup() {
    Serial.begin(115200);
    SPI.begin();
    dht.begin();
    rfid.PCD_Init();

    pinMode(LIGHT_RELAY, OUTPUT);
    pinMode(FAN_RELAY, OUTPUT);
    pinMode(LED_A, OUTPUT);
    pinMode(LED_B, OUTPUT);
    pinMode(BUZZER, OUTPUT);
    pinMode(MQ2A, INPUT);
    pinMode(MQ2B, INPUT);

    digitalWrite(LIGHT_RELAY, HIGH); 
    digitalWrite(FAN_RELAY, HIGH); 

    connectWiFi();
    
    // === SETTING PENTING: BUFFER MQTT DIPERBESAR ===
    client.setServer(mqtt_broker, mqtt_port);
    client.setCallback(handleRpc);
    client.setBufferSize(1024); // Agar data RFID tidak kepotong
    // ===============================================

    connectMQTT();
    calibrateMQ2();
    
    Serial.println("\n[SYSTEM] ESP32 Ready.");
    soundSystemReset(); // Bunyi tanda siap
}