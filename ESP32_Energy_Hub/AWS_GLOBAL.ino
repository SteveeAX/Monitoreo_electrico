#include "secrets.h"
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <PZEM004Tv30.h>
#include <time.h>

// ==================== Tópicos MQTT ====================
#define TOPIC_SENSORS_DATA "home/energy/pzem"
#define TOPIC_PLUGS_CMD    "home/plugs/cmd"
#define TOPIC_PLUGS_EVENT  "home/plugs/event"
#define TOPIC_PLUGS_SYNC   "home/plugs/sync"

// ==================== Configuración KASA ====================
const char* kasaIPs[] = {"10.3.141.10", "10.3.141.11", "10.3.141.12", "10.3.141.13"};
int kasaStates[] = {-1, -1, -1, -1}; // -1 = OFFLINE/Desconocido, 0 = OFF, 1 = ON
const int kasaCount = 4;

// Flag para que la app pida sincronización del estado actual de enchufes
volatile bool syncKasaRequested = false;

// ==================== Objetos AWS y PZEM ====================
WiFiClientSecure net = WiFiClientSecure();
PubSubClient client(net);

HardwareSerial PzemSerial0(0);
PZEM004Tv30 pzem1(Serial1, 15, 16);
PZEM004Tv30 pzem2(Serial2, 17, 18);
PZEM004Tv30 pzem3(PzemSerial0, 4, 5);

// ==================== Estructuras FreeRTOS (Buzones) ====================
struct MqttMsg {
  char topic[64];
  char payload[512]; 
};

struct KasaCmd {
  char ip[16];
  int state;
};

QueueHandle_t queueMqttTx;  
QueueHandle_t queueKasaCmd; 

unsigned long ultimoEnvioSensores = 0;
const long intervaloSensores = 5000;

// ====================================================================
// ==================== NÚCLEO 0: CONTROL DE ENCHUFES =================
// ====================================================================

void kasaSend(const char* ip, int state) {
  WiFiClient localClient;
  localClient.setTimeout(3000);
  if (!localClient.connect(ip, 9999)) return;
  
  String cmd = "{\"system\":{\"set_relay_state\":{\"state\":" + String(state) + "}}}";
  uint16_t len = cmd.length();
  
  uint8_t buffer[4 + len];
  buffer[0] = 0; 
  buffer[1] = 0;
  buffer[2] = (len >> 8) & 0xFF;
  buffer[3] = len & 0xFF;
  
  uint8_t key = 171;
  for (uint16_t i = 0; i < len; i++) {
    key = buffer[4 + i] = key ^ cmd.charAt(i);
  }
  
  localClient.write(buffer, 4 + len);
  localClient.stop();
}

String kasaGetInfo(const char* ip) {
  WiFiClient localClient;
  localClient.setTimeout(2000); 
  if (!localClient.connect(ip, 9999)) return "";

  const char* cmd = "{\"system\":{\"get_sysinfo\":{}}}";
  uint16_t len = strlen(cmd);
  
  uint8_t buffer[4 + len];
  buffer[0] = 0; 
  buffer[1] = 0;
  buffer[2] = (len >> 8) & 0xFF;
  buffer[3] = len & 0xFF;
  
  uint8_t key = 171;
  for (uint16_t i = 0; i < len; i++) {
    key = buffer[4 + i] = key ^ cmd[i];
  }
  
  localClient.write(buffer, 4 + len);
  delay(100);

  if (!localClient.available()) { localClient.stop(); return ""; }

  uint8_t header[4];
  localClient.readBytes(header, 4);
  uint16_t rlen = (header[2] << 8) | header[3];
  
  String result = "";
  key = 171;
  for (uint16_t i = 0; i < rlen && localClient.available(); i++) {
    uint8_t b = localClient.read();
    result += (char)(key ^ b);
    key = b;
  }
  localClient.stop();
  return result;
}

void taskKasaCode(void * parameter) {
  KasaCmd incomingCmd;
  unsigned long lastPoll = 0;

  for(;;) {
    if (xQueueReceive(queueKasaCmd, &incomingCmd, 50 / portTICK_PERIOD_MS) == pdPASS) {
      if (strcmp(incomingCmd.ip, "SCAN") == 0) {
        Serial.println("\n[CORE 0] ====== REPORTE DE RED KASA ======");
        for (int i = 0; i < kasaCount; i++) {
          String info = kasaGetInfo(kasaIPs[i]);
          if (info.length() > 0) {
            int realState = (info.indexOf("\"relay_state\":1") > 0) ? 1 : 0;
            Serial.printf(" -> Enchufe [%s] : ONLINE  (Estado: %s)\n", kasaIPs[i], realState ? "ON" : "OFF");
            kasaStates[i] = realState;
          } else {
            Serial.printf(" -> Enchufe [%s] : OFFLINE (No responde)\n", kasaIPs[i]);
            kasaStates[i] = -1;
          }
        }
        Serial.println("============================================\n");
        lastPoll = millis(); 
      } 
      else {
        Serial.printf("[CORE 0] Ejecutando orden en %s -> %s\n", incomingCmd.ip, incomingCmd.state ? "ON" : "OFF");
        kasaSend(incomingCmd.ip, incomingCmd.state);
        lastPoll = 0; 
      }
    }

    if (syncKasaRequested) {
      syncKasaRequested = false;
      for (int i = 0; i < kasaCount; i++) kasaStates[i] = -1;
      lastPoll = 0; // Fuerza poll inmediato
    }

    if (millis() - lastPoll > 10000) {
      lastPoll = millis();

      for (int i = 0; i < kasaCount; i++) {
        String info = kasaGetInfo(kasaIPs[i]);
        
        if (info.length() > 0) {
          int realState = (info.indexOf("\"relay_state\":1") > 0) ? 1 : 0;
          
          if (realState != kasaStates[i]) {
            kasaStates[i] = realState;
            Serial.printf("[CORE 0] Cambio detectado: %s ahora es %s\n", kasaIPs[i], realState ? "ON" : "OFF");
            
            MqttMsg outMsg;
            strlcpy(outMsg.topic, TOPIC_PLUGS_EVENT, sizeof(outMsg.topic));
            StaticJsonDocument<256> eventDoc;
            eventDoc["device_id"] = THINGNAME;
            eventDoc["ip"] = kasaIPs[i];
            eventDoc["action"] = realState ? "ON" : "OFF";
            eventDoc["timestamp"] = time(nullptr);
            
            serializeJson(eventDoc, outMsg.payload, sizeof(outMsg.payload));
            xQueueSend(queueMqttTx, &outMsg, portMAX_DELAY); 
          }
        } else {
          if (kasaStates[i] != -1) { 
            kasaStates[i] = -1; 
            Serial.printf("[CORE 0] ALERTA: Enchufe %s se ha DESCONECTADO\n", kasaIPs[i]);
            
            MqttMsg outMsg;
            strlcpy(outMsg.topic, TOPIC_PLUGS_EVENT, sizeof(outMsg.topic));
            StaticJsonDocument<256> eventDoc;
            eventDoc["device_id"] = THINGNAME;
            eventDoc["ip"] = kasaIPs[i];
            eventDoc["action"] = "OFFLINE";
            eventDoc["timestamp"] = time(nullptr);
            
            serializeJson(eventDoc, outMsg.payload, sizeof(outMsg.payload));
            xQueueSend(queueMqttTx, &outMsg, portMAX_DELAY); 
          }
        }
      }
    }
  }
}

// ====================================================================
// ==================== NÚCLEO 1: SENSORES PZEM Y AWS =================
// ====================================================================

void messageHandler(char* topic, byte* payload, unsigned int length) {
  char msg[length + 1];
  memcpy(msg, payload, length);
  msg[length] = '\0';

  if (strcmp(topic, TOPIC_PLUGS_CMD) == 0) {
    StaticJsonDocument<256> doc;
    if (!deserializeJson(doc, msg)) {
      KasaCmd newCmd;
      strlcpy(newCmd.ip, doc["ip"] | "", sizeof(newCmd.ip));
      newCmd.state = doc["state"] | 0;
      xQueueSend(queueKasaCmd, &newCmd, portMAX_DELAY);
    }
  }

  if (strcmp(topic, TOPIC_PLUGS_SYNC) == 0) {
    syncKasaRequested = true;
  }
}

void syncTime() {
  configTime(-5 * 3600, 0, "pool.ntp.org", "time.nist.gov");
  while (time(nullptr) < 1000000000) delay(500); 
}

void connectAWS() {
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.print("\n--- Conectando WiFi ");
    while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
    Serial.println(" OK!");
  }

  syncTime();
  net.setCACert(AWS_CERT_CA);
  net.setCertificate(AWS_CERT_CRT);
  net.setPrivateKey(AWS_CERT_PRIVATE);

  client.setServer(AWS_IOT_ENDPOINT, 8883);
  client.setBufferSize(1024); 
  client.setCallback(messageHandler);

  Serial.print("--- Conectando a AWS IoT Core ");
  while (!client.connect(THINGNAME)) { delay(1000); Serial.print("."); }
  Serial.println(" ¡ÉXITO!");
  
  client.subscribe(TOPIC_PLUGS_CMD);
  client.subscribe(TOPIC_PLUGS_SYNC);
}

// ==================== LECTURA DE SENSORES FÍSICOS ====================
void leerSensor(PZEM004Tv30 &sensor, JsonObject root, const char* sensorName) {
  JsonObject s = root.createNestedObject(sensorName);
  float v = sensor.voltage();
  
  if (!isnan(v)) {
    float c = sensor.current();
    float p = sensor.power();
    
    s["status"] = "online"; 
    s["voltage"] = v; 
    s["current"] = c;
    s["power"] = p; 
    s["energy"] = sensor.energy(); 
    s["frequency"] = sensor.frequency(); 
    s["pf"] = sensor.pf();
    
    // Cálculo de la Potencia Reactiva (VAR)
    float apparentPower = v * c; 
    float reactivePower = 0.0;
    
    if (apparentPower > p) {
      reactivePower = sqrt((apparentPower * apparentPower) - (p * p));
    }
    
    s["reactive_power"] = reactivePower;
    
  } else {
    s["status"] = "offline";
  }
}


// ==================== SETUP ====================
void setup() {
  Serial.begin(115200);
  
  PzemSerial0.begin(9600, SERIAL_8N1, 4, 5);
  delay(2000);
  Serial.println("\n--- Iniciando ESP32_Energy_Hub Dual-Core ---");

  queueMqttTx = xQueueCreate(10, sizeof(MqttMsg));
  queueKasaCmd = xQueueCreate(10, sizeof(KasaCmd));

  xTaskCreatePinnedToCore(taskKasaCode, "TaskKasa", 8192, NULL, 1, NULL, 0);

  connectAWS();
}

// ==================== LOOP (NÚCLEO 1) ====================
void loop() {
  if (WiFi.status() != WL_CONNECTED || !client.connected()) connectAWS();
  client.loop(); 

  if (Serial.available()) {
    String comando = Serial.readStringUntil('\n');
    comando.trim();
    if (comando.equalsIgnoreCase("scan")) {
      Serial.println("\n>> COMANDO RECIBIDO: Solicitando escaneo de red...");
      KasaCmd cmdEspecial;
      strcpy(cmdEspecial.ip, "SCAN");
      cmdEspecial.state = -1;
      xQueueSend(queueKasaCmd, &cmdEspecial, portMAX_DELAY); 
    }
  }

  MqttMsg outgoingMsg;
  while (xQueueReceive(queueMqttTx, &outgoingMsg, 0) == pdPASS) {
    if (client.publish(outgoingMsg.topic, outgoingMsg.payload)) {
      Serial.printf("[CORE 1] TX Exitoso a AWS -> %s\n", outgoingMsg.topic);
    } else {
      Serial.printf("[CORE 1] ERROR TX AWS -> %s\n", outgoingMsg.topic);
    }
  }

  PzemSerial0.flush();
  if (millis() - ultimoEnvioSensores > intervaloSensores) {
    ultimoEnvioSensores = millis();

    StaticJsonDocument<512> doc;
    doc["device_id"] = THINGNAME;
    time_t now; time(&now); doc["timestamp"] = now;

    leerSensor(pzem1, doc.as<JsonObject>(), "sensor_1");
    leerSensor(pzem2, doc.as<JsonObject>(), "sensor_2");
    leerSensor(pzem3, doc.as<JsonObject>(), "sensor_3");

    MqttMsg pzemMsg;
    strlcpy(pzemMsg.topic, TOPIC_SENSORS_DATA, sizeof(pzemMsg.topic));
    
    serializeJson(doc, pzemMsg.payload, sizeof(pzemMsg.payload));
    
    xQueueSend(queueMqttTx, &pzemMsg, portMAX_DELAY);
  }
}