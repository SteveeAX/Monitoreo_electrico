#include "secrets.h"
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include "WiFi.h"
#include <IRremoteESP8266.h>
#include <IRsend.h>
#include <IRrecv.h>
#include <IRutils.h>
#include <Preferences.h>

// ==================== Configuración ====================
#define TOPIC_AC_EVENT        "home/ac/event"
#define TOPIC_AC_CMD          "home/ac/cmd"
#define INACTIVIDAD_MS        (60UL * 60UL * 1000UL)  // 1h sin movimiento → apaga
#define RECONNECT_INTERVAL_MS 5000
#define WIFI_TIMEOUT_MS       10000
#define IR_IGNORE_MS          600

// ==================== Pines ====================
const uint16_t kIrLedPin  = 4;
const uint16_t kIrRecvPin = 32;
const int      PIN_PIR    = 33;

// ==================== IR ====================
IRsend irsend(kIrLedPin, true);
IRrecv irrecv(kIrRecvPin, 1024, 15, true);
decode_results irResults;

// ==================== Tramas Mirage 16° ====================
uint8_t tramaON[15]  = {0x56,0x6C,0x00,0x00,0x22,0x02,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x23};
uint8_t tramaOFF[15] = {0x56,0x6C,0x00,0x00,0x22,0xC2,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x2F};

// ==================== Estado ====================
bool aireEncendido      = false;
bool apagadoManualmente = false;

// ==================== NVS ====================
Preferences prefs;

// ==================== WiFi + MQTT ====================
WiFiClientSecure net;
PubSubClient     client(net);

// ==================== Timers ====================
unsigned long ultimoMovimiento   = 0;
unsigned long ultimoIntentoConex = 0;
unsigned long ultimoEnvioIR      = 0;
bool          enviandoIR         = false;


// =======================================================
// NVS
// =======================================================

void guardarEstado() {
  prefs.begin("ac", false);
  prefs.putBool("encendido", aireEncendido);
  prefs.putBool("manual",    apagadoManualmente);
  prefs.end();
}

void cargarEstado() {
  prefs.begin("ac", true);
  aireEncendido      = prefs.getBool("encendido", false);
  apagadoManualmente = prefs.getBool("manual",    false);
  prefs.end();
  Serial.printf("[NVS] AC: %s | apagadoManualmente: %s\n",
    aireEncendido      ? "ON"   : "OFF",
    apagadoManualmente ? "true" : "false");
}


// =======================================================
// MQTT — publicar evento
// =======================================================

void publishACEvent(const char* action, const char* source) {
  if (!client.connected()) return;
  StaticJsonDocument<200> doc;
  doc["device_id"] = THINGNAME;
  doc["action"]    = action;
  doc["ac_state"]  = aireEncendido ? "on" : "off";
  doc["source"]    = source;
  char buffer[256];
  serializeJson(doc, buffer);
  client.publish(TOPIC_AC_EVENT, buffer);
  Serial.printf("[MQTT TX] %s\n", buffer);
}


// =======================================================
// Función central
// =======================================================

void accionarAC(bool encender, const char* source, bool esManual) {
  enviandoIR    = true;
  ultimoEnvioIR = millis();

  irsend.sendMirage(encender ? tramaON : tramaOFF, 15);

  aireEncendido = encender;

  if (encender) {
    apagadoManualmente = false;
  } else {
    apagadoManualmente = esManual;
  }

  guardarEstado();

  Serial.printf("[AC] %-12s | fuente: %-20s | apagadoManualmente: %s\n",
    encender ? "ENCENDIENDO" : "APAGANDO",
    source,
    apagadoManualmente ? "true" : "false");

  publishACEvent(encender ? "power_on" : "power_off", source);
}


// =======================================================
// Sniffer IR
// =======================================================

void procesarSnifferIR() {
  if (enviandoIR) {
    if (millis() - ultimoEnvioIR < IR_IGNORE_MS) {
      if (irrecv.decode(&irResults)) irrecv.resume();
      return;
    }
    enviandoIR = false;
  }

  if (!irrecv.decode(&irResults)) return;

  if (irResults.bits >= 112) {
    uint16_t len = irResults.bits / 8;

    Serial.print("[IR SNIFFER] ");
    for (uint16_t i = 0; i < len; i++) {
      if (irResults.state[i] < 0x10) Serial.print("0");
      Serial.print(irResults.state[i], HEX);
      Serial.print(" ");
    }
    Serial.println();

    if (len == 15) {
      if (memcmp(irResults.state, tramaON, 15) == 0) {
        if (!aireEncendido) {
          aireEncendido      = true;
          apagadoManualmente = false;
          ultimoMovimiento   = millis();
          guardarEstado();
          Serial.println("[IR SNIFFER] Control remoto → ON");
          publishACEvent("power_on", "ir_sniffer");
        }

      } else if (memcmp(irResults.state, tramaOFF, 15) == 0) {
        if (aireEncendido) {
          aireEncendido      = false;
          apagadoManualmente = true;
          guardarEstado();
          Serial.println("[IR SNIFFER] Control remoto → OFF (manual)");
          publishACEvent("power_off", "ir_sniffer");
        }
      }
    }
  }

  irrecv.resume();
}


// =======================================================
// PIR
// =======================================================

void procesarPIR() {
  int pirState = digitalRead(PIN_PIR);

  if (pirState == HIGH) {
    ultimoMovimiento = millis();

    if (!aireEncendido && !apagadoManualmente) {
      accionarAC(true, "sensor_pir", false);
    }
  }

  if (aireEncendido && !apagadoManualmente) {
    if (millis() - ultimoMovimiento > INACTIVIDAD_MS) {
      Serial.println("[PIR] 1h sin movimiento → apagando");
      accionarAC(false, "pir_inactividad", false);
    }
  }
}


// =======================================================
// MQTT — recibir comandos
// =======================================================

void messageHandler(char* topic, byte* payload, unsigned int length) {
  StaticJsonDocument<200> doc;
  deserializeJson(doc, payload, length);

  const char* action   = doc["action"] | "";
  const char* mode     = doc["mode"]   | "manual";
  bool        esManual = (strcmp(mode, "auto") != 0);

  if (strcmp(action, "power_on") == 0 && !aireEncendido) {
    accionarAC(true, "remote", false);
  } else if (strcmp(action, "power_off") == 0 && aireEncendido) {
    accionarAC(false, "remote", esManual);
  }
}


// =======================================================
// WiFi + MQTT
// =======================================================

void setupWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("[WiFi] Conectando");
  unsigned long t = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t < WIFI_TIMEOUT_MS) {
    delay(300);
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WiFi] Conectado. IP: %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("\n[WiFi] Timeout — reintentará en el próximo ciclo.");
  }
}

void iniciarAWS() {
  net.setCACert(AWS_CERT_CA);
  net.setCertificate(AWS_CERT_CRT);
  net.setPrivateKey(AWS_CERT_PRIVATE);
  client.setServer(AWS_IOT_ENDPOINT, 8883);
  client.setCallback(messageHandler);
}

void reconectarMQTT() {
  if (client.connected()) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (millis() - ultimoIntentoConex < RECONNECT_INTERVAL_MS) return;

  ultimoIntentoConex = millis();
  Serial.print("[MQTT] Conectando...");

  if (client.connect(THINGNAME)) {
    client.subscribe(TOPIC_AC_CMD);
    Serial.println(" OK.");
    publishACEvent(aireEncendido ? "power_on" : "power_off", "reconnect");
  } else {
    Serial.printf(" falló (rc=%d) — reintentará en %dms\n",
      client.state(), RECONNECT_INTERVAL_MS);
  }
}


// =======================================================
// Setup
// =======================================================

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== NODO IR — INICIANDO ===");

  cargarEstado();

  irsend.begin();
  irrecv.enableIRIn();
  pinMode(PIN_PIR, INPUT);

  ultimoMovimiento = millis();

  setupWiFi();
  iniciarAWS();
  reconectarMQTT();

  Serial.println("=== SISTEMA LISTO ===\n");
}


// =======================================================
// Loop
// =======================================================

void loop() {
  if (WiFi.status() != WL_CONNECTED) setupWiFi();
  reconectarMQTT();
  client.loop();

  procesarSnifferIR();
  procesarPIR();
}
