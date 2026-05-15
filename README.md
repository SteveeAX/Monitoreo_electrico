# Monitoreo Eléctrico Domótico

Sistema IoT para monitoreo y control del consumo eléctrico del hogar, desarrollado como proyecto de tesis universitaria. Integra nodos ESP32 como sensores de campo, AWS como infraestructura cloud y una app móvil Flutter para visualización y control en tiempo real.

---

## Arquitectura

```
ESP32 Nodos  ──MQTT/TLS──►  AWS IoT Core  ──IoT Rules──►  Lambda  ──►  DynamoDB
                                 │
                                 ▼
                           API Gateway  ◄──  Lambda  ◄──  Flutter App
                                                               │
                                                    MQTT TLS ◄─┘
```

---

## Componentes

### Nodos ESP32

| Nodo | Función |
|------|---------|
| **ESP32_Energy_Hub** | 3 sensores PZEM-004T (Sala / Cocina / A/C) + control de 4 enchufes Kasa Smart vía TCP |
| **NODO_BATHROOM** | Sensor PIR + control de foco Kasa (encendido automático por movimiento) |
| **NODO_IR** | Módulo IR para control del aire acondicionado |

Todos los nodos se conectan a **AWS IoT Core** mediante MQTT con TLS mutuo (certificados X.509).

### Cloud (AWS)

- **IoT Core** — broker MQTT, endpoint `a1a6hez6a92ayl-ats.iot.us-east-2.amazonaws.com`
- **Lambda `smarthome_store`** — recibe eventos vía IoT Rules y los persiste en DynamoDB
- **Lambda `smarthome_query`** — expone una API REST para consulta histórica
- **DynamoDB** — dos tablas: `smarthome_energy` (lecturas cada 5 s) y `smarthome_events` (eventos de enchufe, A/C y luz)
- **API Gateway** — `https://onsgis0y84.execute-api.us-east-2.amazonaws.com/prod`

### App móvil (`app/`)

Aplicación Flutter con soporte Android y Windows. Usa MQTT con TLS para datos en tiempo real y HTTP para historial.

**Pantallas principales:**

| Tab | Contenido |
|-----|-----------|
| Dashboard | Resumen general del estado del hogar |
| Energía | Consumo en tiempo real (W) e historial (kWh) por zona con gráficas |
| Dispositivos | Control de enchufes Kasa y foco del baño |
| A/C | Control y historial del aire acondicionado |

**Modos de operación:**
- `Monitoreo` — solo visualización de energía (fase de observación)
- `Control` — acceso completo a todas las pantallas

---

## Topics MQTT

| Topic | Descripción |
|-------|-------------|
| `home/energy/pzem` | Lecturas PZEM cada 5 s (Sala / Cocina / A/C) |
| `home/plugs/event` | Eventos de enchufe (ON/OFF + IP) |
| `home/plugs/cmd` | Comando enchufe desde app |
| `home/ac/event` | Eventos de A/C (ON/OFF + fuente) |
| `home/ac/cmd` | Comando A/C desde app |
| `home/bathroom/light/state` | Estado del foco del baño |
| `home/bathroom/light/cmd` | Comando foco desde app |

---

## Instalación y uso

### Requisitos
- Flutter SDK `>=3.11.4`
- Cuenta AWS con IoT Core configurado
- Certificados TLS del dispositivo (no incluidos en el repositorio)

### App Flutter

```bash
cd app
flutter pub get
flutter build apk --debug     # Android
flutter run -d windows        # Windows
```

Los certificados TLS deben colocarse en `app/assets/certs/` antes de compilar:
- `AmazonRootCA1.pem`
- `certificate.pem.crt`
- `private.pem.key`

> **Nota:** MQTT solo funciona en Android y Windows. `dart:io SecurityContext` no está disponible en web.

### Desplegar Lambda

```bash
cd AWS_Lambda
Compress-Archive -Path smarthome_query.py -DestinationPath smarthome_query.zip
aws lambda update-function-code --function-name smarthome_query \
  --zip-file fileb://smarthome_query.zip --region us-east-2
```

---

## Estructura del repositorio

```
├── app/                        # Aplicación Flutter
│   ├── lib/
│   │   ├── main.dart
│   │   ├── models/             # EnergyPoint, HistoricEvent, LightEvent...
│   │   ├── providers/          # Estado: energía, enchufes, A/C, baño
│   │   ├── screens/            # Dashboard, Energía, Dispositivos, A/C
│   │   ├── services/           # MQTT, API REST, exportación PDF/CSV
│   │   └── widgets/            # Componentes reutilizables
│   └── assets/certs/           # Certificados TLS (no incluidos)
└── AWS_Lambda/                 # Funciones Lambda
    ├── smarthome_store.py
    └── smarthome_query.py
```

---

## Tecnologías

- **ESP32** — Arduino framework, UART PZEM-004T, TCP Kasa, IR
- **AWS** — IoT Core, Lambda, DynamoDB, API Gateway
- **Flutter / Dart** — Provider, mqtt_client, fl_chart, pdf, share_plus
- **Protocolos** — MQTT sobre TLS, HTTP REST, TCP (Kasa), IR
