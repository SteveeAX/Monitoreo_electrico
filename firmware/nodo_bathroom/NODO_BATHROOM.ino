#include "secrets.h"
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <time.h>

// ==================== Tópicos MQTT ====================
#define TOPIC_PIR_EVENT   "home/bathroom/pir"
#define TOPIC_LIGHT_STATE "home/bathroom/light/state"
#define TOPIC_LIGHT_CMD   "home/bathroom/light/cmd"

// ==================== Hardware ====================
#define PIR_PIN   14
#define BULB_IP   "10.3.141.17"
#define BULB_PORT 9999

// ==================== Temporización ====================
#define AUTO_OFF_MS (30UL * 1000)   // 30 segundos de inactividad para apagado automático
#define KASA_SYNC_MS 5000           // Consultar estado del foco cada 5 segundos

// ==================== Estado ====================
bool lightOn       = false;
bool motionActive  = false;
unsigned long lastMotionTime = 0;
unsigned long lastKasaSyncTime = 0; // Temporizador para la sincronización

// ==================== Objetos AWS ====================
WiFiClientSecure net;
PubSubClient client(net);

// ====================================================================
// Control y Sincronización del foco Kasa (XOR)
// ====================================================================

// Envía un comando de ON/OFF al foco
bool kasaBulbSet(bool state) {
  Serial.printf("[BULB] Intentando %s foco en %s...\n", state ? "ENCENDER" : "APAGAR", BULB_IP);
  WiFiClient localClient;
  localClient.setTimeout(3000);
  if (!localClient.connect(BULB_IP, BULB_PORT)) {
    Serial.println("[BULB] ERROR: no se pudo conectar al foco (sin respuesta)");
    return false;
  }

  String cmd = "{\"smartlife.iot.smartbulb.lightingservice\":"
               "{\"transition_light_state\":"
               "{\"on_off\":" + String(state ? 1 : 0) + ",\"transition_period\":0}}}";
  uint16_t len = cmd.length();

  uint8_t buffer[4 + len];
  buffer[0] = 0; buffer[1] = 0;
  buffer[2] = (len >> 8) & 0xFF; buffer[3] = len & 0xFF;

  uint8_t key = 171;
  for (uint16_t i = 0; i < len; i++) {
    key = buffer[4 + i] = key ^ cmd.charAt(i);
  }

  localClient.write(buffer, 4 + len);
  localClient.stop();
  Serial.printf("[BULB] OK: foco %s\n", state ? "ENCENDIDO" : "APAGADO");
  return true;
}

// Consulta el estado real del foco
bool getKasaBulbState() {
  WiFiClient localClient;
  localClient.setTimeout(2000);
  if (!localClient.connect(BULB_IP, BULB_PORT)) {
    return lightOn; // Si falla la red, asumimos que no ha cambiado
  }

  String cmd = "{\"system\":{\"get_sysinfo\":{}}}";
  uint16_t len = cmd.length();
  uint8_t buffer[4 + len];
  buffer[0] = 0; buffer[1] = 0;
  buffer[2] = (len >> 8) & 0xFF; buffer[3] = len & 0xFF;

  uint8_t key = 171;
  for (uint16_t i = 0; i < len; i++) {
    key = buffer[4 + i] = key ^ cmd.charAt(i);
  }

  localClient.write(buffer, 4 + len);

  // Esperar respuesta con timeout
  unsigned long timeout = millis();
  while (!localClient.available() && millis() - timeout < 2000) { delay(10); }

  if (!localClient.available()) {
    localClient.stop();
    return lightOn;
  }

  // Descartar cabecera TCP (4 bytes)
  for(int i = 0; i < 4; i++) localClient.read();

  // Desencriptar respuesta
  String response = "";
  key = 171;
  while (localClient.available()) {
    uint8_t cipher = localClient.read();
    uint8_t plain = key ^ cipher;
    key = cipher;
    response += (char)plain;
  }
  localClient.stop();

  // Parsear el JSON del foco
  StaticJsonDocument<1024> doc;
  DeserializationError error = deserializeJson(doc, response);

  if (!error && doc["system"]["get_sysinfo"]["light_state"].containsKey("on_off")) {
    int state = doc["system"]["get_sysinfo"]["light_state"]["on_off"];
    return (state == 1);
  }
  return lightOn;
}

// Cambia el estado del foco (vía software o PIR) y publica a AWS
void setLight(bool state, const char* source) {
  if (lightOn == state) return;

  bool ok = kasaBulbSet(state);
  lightOn = state;

  StaticJsonDocument<128> doc;
  doc["device_id"] = THINGNAME;
  doc["state"]     = state ? "ON" : "OFF";
  doc["source"]    = source;
  doc["bulb_ok"]   = ok;
  doc["timestamp"] = time(nullptr);

  char payload[128];
  serializeJson(doc, payload, sizeof(payload));
  client.publish(TOPIC_LIGHT_STATE, payload);

  if (!ok) Serial.println("[LIGHT] Advertencia: estado actualizado en software pero el foco no respondio");
}

// ====================================================================
// Handler MQTT y Conexión
// ====================================================================
void messageHandler(char* topic, byte* payload, unsigned int length) {
  char msg[length + 1];
  memcpy(msg, payload, length);
  msg[length] = '\0';

  if (strcmp(topic, TOPIC_LIGHT_CMD) == 0) {
    StaticJsonDocument<64> doc;
    if (!deserializeJson(doc, msg)) {
      const char* state = doc["state"] | "";
      if (strcmp(state, "ON") == 0)       setLight(true,  "manual");
      else if (strcmp(state, "OFF") == 0) setLight(false, "manual");
    }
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
  client.setBufferSize(512);
  client.setCallback(messageHandler);

  Serial.print("--- Conectando a AWS IoT Core ");
  while (!client.connect(THINGNAME)) { delay(1000); Serial.print("."); }
  Serial.println(" ¡ÉXITO!");

  client.subscribe(TOPIC_LIGHT_CMD);
}

// ====================================================================
// Setup
// ====================================================================
void setup() {
  Serial.begin(115200);
  pinMode(PIR_PIN, INPUT);
  delay(2000);
  Serial.println("\n--- Iniciando ESP32_Bathroom_Hub ---");
  connectAWS();
  Serial.println("Sistema listo. Monitoreando movimiento...\n");
}

// ====================================================================
// Loop principal
// ====================================================================
void loop() {
  if (WiFi.status() != WL_CONNECTED || !client.connected()) connectAWS();
  client.loop();

  // --- 1. Sincronización periódica con el foco Kasa ---
  if (millis() - lastKasaSyncTime > KASA_SYNC_MS) {
    lastKasaSyncTime = millis();
    bool realState = getKasaBulbState();

    if (realState != lightOn) {
      lightOn = realState;
      Serial.printf("[SYNC] Cambio detectado externamente. Foco ahora: %s\n", lightOn ? "ON" : "OFF");

      // Publicar el cambio en AWS para mantener el Cloud actualizado
      StaticJsonDocument<128> doc;
      doc["device_id"] = THINGNAME;
      doc["state"]     = lightOn ? "ON" : "OFF";
      doc["source"]    = "sync_api"; // Indicador de que fue sincronizado de la app/PC
      doc["bulb_ok"]   = true;
      doc["timestamp"] = time(nullptr);

      char payload[128];
      serializeJson(doc, payload, sizeof(payload));
      client.publish(TOPIC_LIGHT_STATE, payload);
    }
  }

  // --- 2. Lógica del Sensor PIR ---
  bool pirDetected = digitalRead(PIR_PIN) == HIGH;

  if (pirDetected) {
    lastMotionTime = millis();

    if (!motionActive) {
      motionActive = true;
      Serial.println("[PIR] Movimiento detectado → encendiendo luz");

      StaticJsonDocument<128> doc;
      doc["device_id"] = THINGNAME;
      doc["motion"]    = true;
      doc["timestamp"] = time(nullptr);
      char payload[128];
      serializeJson(doc, payload, sizeof(payload));
      client.publish(TOPIC_PIR_EVENT, payload);

      setLight(true, "pir");
    }
  } else {
    if (motionActive) {
      motionActive = false;
      Serial.println("[PIR] Sin movimiento — iniciando contador de apagado");

      StaticJsonDocument<128> doc;
      doc["device_id"] = THINGNAME;
      doc["motion"]    = false;
      doc["timestamp"] = time(nullptr);
      char payload[128];
      serializeJson(doc, payload, sizeof(payload));
      client.publish(TOPIC_PIR_EVENT, payload);
    }

    if (lightOn && (millis() - lastMotionTime > AUTO_OFF_MS)) {
      Serial.println("[PIR] Timeout → apagando luz");
      setLight(false, "pir_timeout");
    }
  }

  delay(100);
}