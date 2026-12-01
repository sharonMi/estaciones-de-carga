/*
 * Medicion de energia con 3x PZEM-004T v3 + Control de 3 Reles via MQTT JSON (HiveMQ) + ThingSpeak
 * ===================================================================================================
 * - Publicacion 1 (Sensores): ThingSpeak (20s) + HiveMQ topico "esp32/sensores" (5s)
 * - Control/Estado 2 (Reles): Topico unico "esp32/reles" -> {"rele1":0,"rele2":0,"rele3":0}
 * - Hardware bus 74HC595: Relé 1 = bit(7), Relé 2 = bit(5), Relé 3 = bit(0)
 * - Inmunidad EMI: Triple escritura al bus en cada cambio + refresco preventivo cada 2 s.
 * - Hora de fin: la pagina agrega "finN" (ms UTC desde 1970) al encender el rele N:
 *     {"rele1":1,"rele2":0,"rele3":0,"fin1":1796144400000}
 *   El ESP32 apaga el rele a esa hora aunque nadie tenga la pagina abierta o se caiga
 *   internet. Requiere hora NTP; si un rele encendido no trae finN, espera a que la
 *   pagina lo apague (comportamiento anterior).
 * - Credenciales en credenciales.h (no se sube a GitHub; ver credenciales.example.h).
 */

#include <PZEM004Tv30.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <ThingSpeak.h>
#include <PubSubClient.h>
#include <time.h>
#include "credenciales.h"

// ======================= CREDENCIALES =======================
// ssid, password, API[] (Write API Keys de ThingSpeak), mqtt_server, mqtt_user y
// mqtt_pass se definen en credenciales.h

// ======================= ThingSpeak =======================
const unsigned long CH[] = { 3360039, 3372390, 3407943 };
#define TS_INTERVALO_MS         20000UL

// ======================= MQTT / HiveMQ Cloud =======================
const int   mqtt_port         = 8883;
const char* mqtt_topic_sensor = "esp32/sensores";
const char* mqtt_topic_reles  = "esp32/reles";

#define MQTT_INTERVALO_MS       5000UL
#define MQTT_REINTENTO_MS       5000UL

// ======================= Tiempos y tolerancias =======================
#define WIFI_REINTENTO_MS       10000UL
#define TIMEOUT_COMUNICACION    3
#define REINTENTOS_VOLTAJE      2
#define REESCANEO_INTERVALO_MS  60000UL
#define WIFI_RESET_SIN_RED_MS   300000UL
#define REINICIO_SIN_RED_MS     1800000UL

// ======================= Pines =======================
#define LED_WIFI     16
#define LED_LECTURA  17

#define MUX_S0 26
#define MUX_S1 25
#define MUX_S2 33
#define MUX_S3 32
#define PZEM_RX 35
#define PZEM_TX 4

#define PIN_DS     13
#define PIN_RELOJ  27
#define PIN_LAUNCH 14

// ======================= PZEM / Relevadores =======================
#define N 3
uint8_t ids[N] = { 0x01, 0x02, 0x03 };

// Relé 1 -> bit 7, Relé 2 -> bit 5, Relé 3 -> bit 0
const int8_t ASIGNACION_RELES[N] = { 7, 5, 0 };

PZEM004Tv30 pzems[N] = {
  PZEM004Tv30(Serial1, PZEM_RX, PZEM_TX, ids[0]),
  PZEM004Tv30(Serial1, PZEM_RX, PZEM_TX, ids[1]),
  PZEM004Tv30(Serial1, PZEM_RX, PZEM_TX, ids[2])
};

// ======================= Estado =======================
enum EstadoCanal : uint8_t {
  EST_NO_ENCONTRADO,
  EST_SIN_RELE,
  EST_ERROR_INICIAL,
  EST_ACTIVO,
  EST_ERROR_COMUNICACION
};

int mapa[N] = { -1, -1, -1 };
int8_t rele[N] = { -1, -1, -1 };
bool activo[N] = { false, false, false };
bool preparado[N] = { false, false, false };
bool lecturaValida[N] = { false, false, false };
EstadoCanal estadoCanal[N] = {
  EST_NO_ENCONTRADO, EST_NO_ENCONTRADO, EST_NO_ENCONTRADO
};

float baseWh[N]   = { 0, 0, 0 };
float energiaWh[N]= { 0, 0, 0 };
float lastV[N]    = { 0, 0, 0 };
float lastA[N]    = { 0, 0, 0 };
float lastW[N]    = { 0, 0, 0 };
float lastPF[N]   = { 0, 0, 0 };
uint8_t fallosComunicacion[N] = { 0, 0, 0 };

// Estado dinámico controlado por MQTT (arranca en 0x00 = todos apagados)
uint8_t estadoReles = 0x00;    // lo que se escribe en el bus
uint8_t estadoPedido = 0x00;   // lo que pidió el último mensaje de esp32/reles
uint64_t finReleMs[N] = { 0, 0, 0 };   // hora de fin de cada relé (ms UTC); 0 = sin hora de fin
unsigned long tVencimientos = 0;

// ======================= Hora NTP (para la hora de fin) =======================
const char* NTP_1 = "pool.ntp.org";
const char* NTP_2 = "time.google.com";
const char* NTP_3 = "time.cloudflare.com";

WiFiClient        tsClient;
WiFiClientSecure  mqttClient;
PubSubClient      mqtt(mqttClient);

SemaphoreHandle_t mutexEstado = nullptr;
unsigned long tLectura    = 0;
unsigned long tRefresco   = 0;
unsigned long tReescaneo  = 0;
unsigned long contadorLectura = 0;

// ======================= Utilidades =======================
const char* textoEstado(EstadoCanal e) {
  switch (e) {
    case EST_NO_ENCONTRADO:      return "NO ENCONTRADO";
    case EST_SIN_RELE:           return "SIN RELE ASIGNADO; MIDIENDO";
    case EST_ERROR_INICIAL:      return "ERROR INICIAL; MIDIENDO SI RESPONDE";
    case EST_ACTIVO:             return "RELE ACTIVADO; MIDIENDO";
    case EST_ERROR_COMUNICACION: return "FALLO DE COMUNICACION";
    default:                     return "ESTADO DESCONOCIDO";
  }
}

void vaciarSerial() { while (Serial1.available()) Serial1.read(); }

// ======================= BUS 8 BITS -> 74HC595 =======================
void enviarBus(uint8_t v) {
  digitalWrite(PIN_LAUNCH, LOW);
  for (int8_t b = 7; b >= 0; b--) {
    digitalWrite(PIN_DS, (v >> b) & 1);
    delayMicroseconds(2);
    digitalWrite(PIN_RELOJ, HIGH);
    delayMicroseconds(2);
    digitalWrite(PIN_RELOJ, LOW);
  }
  digitalWrite(PIN_LAUNCH, HIGH);
  delayMicroseconds(2);
  digitalWrite(PIN_LAUNCH, LOW);
}

// Aplica el bus 3 veces para proteger contra chispazos de cargas inductivas
void aplicarBusReforzado(uint8_t v) {
  for (int k = 0; k < 3; k++) {
    enviarBus(v);
    delay(3);
  }
}

// Extrae 0 o 1 de una clave JSON simple: "rele1":1
int extraerValorJson(const String& json, const String& clave, int valorActual) {
  int idx = json.indexOf("\"" + clave + "\"");
  if (idx == -1) return valorActual;
  int colon = json.indexOf(':', idx);
  if (colon == -1) return valorActual;
  for (int i = colon + 1; i < (int)json.length(); i++) {
    char c = json.charAt(i);
    if (c == '1') return 1;
    if (c == '0') return 0;
  }
  return valorActual;
}

// Extrae un número entero grande de una clave JSON: "fin1":1796144400000 (0 si no está)
uint64_t extraerNumeroJson(const String& json, const String& clave) {
  int idx = json.indexOf("\"" + clave + "\"");
  if (idx == -1) return 0;
  int colon = json.indexOf(':', idx);
  if (colon == -1) return 0;
  return strtoull(json.c_str() + colon + 1, nullptr, 10);
}

// Hora actual en ms UTC; 0 si NTP todavía no sincroniza
uint64_t ahoraMs() {
  time_t s = time(nullptr);
  if (s < 1700000000) return 0;
  return (uint64_t)s * 1000ULL;
}

// Estado del bus según lo pedido y la hora de fin de cada relé.
// Un relé con hora de fin solo se enciende si hay hora NTP y aún no llega el fin;
// al vencer se olvida el pedido para que no vuelva a encender.
// Llamar con mutexEstado tomado.
uint8_t calcularEstadoReles() {
  uint64_t ahora = ahoraMs();
  uint8_t estado = estadoPedido;
  for (int i = 0; i < N; i++) {
    int b = ASIGNACION_RELES[i];
    if (!bitRead(estadoPedido, b) || finReleMs[i] == 0) continue;
    if (ahora == 0) {
      bitClear(estado, b);                 // sin hora todavía: esperar
    } else if (ahora >= finReleMs[i]) {
      bitClear(estado, b);                 // reserva terminada
      bitClear(estadoPedido, b);
      finReleMs[i] = 0;
    }
  }
  return estado;
}

// ======================= CALLBACK MQTT (TOPICO UNICO esp32/reles) =======================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  if (String(topic) != mqtt_topic_reles) return;

  String msg = "";
  for (unsigned int i = 0; i < length; i++) {
    msg += (char)payload[i];
  }

  xSemaphoreTake(mutexEstado, portMAX_DELAY);
  int r1 = bitRead(estadoPedido, 7);
  int r2 = bitRead(estadoPedido, 5);
  int r3 = bitRead(estadoPedido, 0);

  int n1 = extraerValorJson(msg, "rele1", r1);
  int n2 = extraerValorJson(msg, "rele2", r2);
  int n3 = extraerValorJson(msg, "rele3", r3);

  uint8_t pedido = 0x00;
  if (n1 == 1) pedido |= bit(7);
  if (n2 == 1) pedido |= bit(5);
  if (n3 == 1) pedido |= bit(0);
  estadoPedido = pedido;
  finReleMs[0] = n1 ? extraerNumeroJson(msg, "fin1") : 0;
  finReleMs[1] = n2 ? extraerNumeroJson(msg, "fin2") : 0;
  finReleMs[2] = n3 ? extraerNumeroJson(msg, "fin3") : 0;

  uint8_t nuevoEstado = calcularEstadoReles();
  bool cambio = (nuevoEstado != estadoReles);
  estadoReles = nuevoEstado;
  aplicarBusReforzado(estadoReles);
  xSemaphoreGive(mutexEstado);

  if (cambio) {
    Serial.printf(">>> [MQTT esp32/reles] R1=%d R2=%d R3=%d (Bus: 0x%02X)\n",
                  bitRead(nuevoEstado, 7), bitRead(nuevoEstado, 5), bitRead(nuevoEstado, 0), nuevoEstado);
  }
}

// Llamar en loop(): apaga los relés cuya hora de fin ya pasó (y enciende uno
// que esperaba la hora NTP al arrancar)
void revisarVencimientos() {
  xSemaphoreTake(mutexEstado, portMAX_DELAY);
  uint8_t nuevoEstado = calcularEstadoReles();
  bool cambio = (nuevoEstado != estadoReles);
  if (cambio) {
    estadoReles = nuevoEstado;
    aplicarBusReforzado(estadoReles);
  }
  xSemaphoreGive(mutexEstado);
  if (cambio) {
    Serial.printf(">>> [Hora de fin] R1=%d R2=%d R3=%d (Bus: 0x%02X)\n",
                  bitRead(nuevoEstado, 7), bitRead(nuevoEstado, 5), bitRead(nuevoEstado, 0), nuevoEstado);
  }
}

void setCanal(int c) {
  digitalWrite(MUX_S0, bitRead(c, 0));
  digitalWrite(MUX_S1, bitRead(c, 1));
  digitalWrite(MUX_S2, bitRead(c, 2));
  digitalWrite(MUX_S3, bitRead(c, 3));
  delay(80);
  vaciarSerial();
}

float leerV(int i, int reintentos = 3) {
  for (int j = 0; j < reintentos; j++) {
    float v = pzems[i].voltage();
    if (!isnan(v)) return v;
    vaciarSerial();
    if (j < reintentos - 1) delay(200);
  }
  return NAN;
}

void iniciarSerialPzem() {
  Serial1.end();
  delay(100);
  Serial1.begin(9600, SERIAL_8N1, PZEM_RX, PZEM_TX);
  delay(200);
}

void buscarCanales(const bool* buscar, int* hallado, int reintentos) {
  for (int i = 0; i < N; i++) hallado[i] = -1;
  for (int c = 0; c < 16; c++) {
    setCanal(c);
    bool pendiente = false;
    for (int i = 0; i < N; i++) {
      if (!buscar[i] || hallado[i] != -1) continue;
      float v = leerV(i, reintentos);
      if (!isnan(v)) {
        hallado[i] = c;
        Serial.printf("  ID 0x%02X -> CH%d (%.1f V)\n", ids[i], c, v);
      } else {
        pendiente = true;
      }
    }
    if (!pendiente) break;
  }
}

void escanear() {
  iniciarSerialPzem();
  Serial.println("\n>>> ESCANEANDO TODOS LOS CANALES DEL MUX (0..15)...");
  bool buscar[N]; int hallado[N];
  for (int i = 0; i < N; i++) buscar[i] = true;
  buscarCanales(buscar, hallado, 3);
  xSemaphoreTake(mutexEstado, portMAX_DELAY);
  for (int i = 0; i < N; i++) mapa[i] = hallado[i];
  xSemaphoreGive(mutexEstado);
  Serial.println(">>> FIN ESCANEO\n");
}

// ======================= PREPARAR MEDICION DE ENERGIA =======================
bool prepararEnergia(int i) {
  if (mapa[i] == -1) return false;
  float base = 0.0f;
  bool reinicioConfirmado = false;
  setCanal(mapa[i]);
  for (int r = 0; r < 3; r++) {
    if (pzems[i].resetEnergy()) {
      delay(350);
      float e = pzems[i].energy();
      if (!isnan(e) && e < 0.0015f) {
        Serial.printf("  PZEM%d: energia reiniciada OK\n", i + 1);
        reinicioConfirmado = true; base = 0.0f; break;
      }
    }
    delay(200); vaciarSerial();
  }
  if (!reinicioConfirmado) {
    delay(250);
    float e = pzems[i].energy();
    if (isnan(e)) {
      Serial.printf("  PZEM%d: no responde durante la preparacion\n", i + 1);
      preparado[i] = false; return false;
    }
    base = e * 1000.0f;
    Serial.printf("  PZEM%d: reset no verificado, base = %.0f Wh\n", i + 1, base);
  }
  xSemaphoreTake(mutexEstado, portMAX_DELAY);
  baseWh[i] = base;
  energiaWh[i] = 0.0f;
  preparado[i] = true;
  fallosComunicacion[i] = 0;
  lecturaValida[i] = false;
  xSemaphoreGive(mutexEstado);
  return true;
}

void iniciarMedicion() {
  xSemaphoreTake(mutexEstado, portMAX_DELAY);
  for (int i = 0; i < N; i++) {
    activo[i] = false;
    if (mapa[i] == -1) {
      estadoCanal[i] = EST_NO_ENCONTRADO;
    } else if (rele[i] < 0 || rele[i] >= 8) {
      estadoCanal[i] = EST_SIN_RELE;
    } else if (!preparado[i]) {
      estadoCanal[i] = EST_ERROR_INICIAL;
    } else {
      activo[i] = true;
      estadoCanal[i] = EST_ACTIVO;
      fallosComunicacion[i] = 0;
    }
  }
  enviarBus(estadoReles);
  xSemaphoreGive(mutexEstado);
  Serial.println(">>> Medicion iniciada. Reles en espera de reservas via MQTT (esp32/reles).");
}

// ======================= FALLO DE COMUNICACION =======================
void cortarPorFalloComunicacion(int i) {
  xSemaphoreTake(mutexEstado, portMAX_DELAY);
  activo[i] = false;
  estadoCanal[i] = EST_ERROR_COMUNICACION;
  xSemaphoreGive(mutexEstado);
  Serial.printf(">>> PZEM%d: %d fallos consecutivos; ERROR REGISTRADO.\n",
                i + 1, TIMEOUT_COMUNICACION);
}

void registrarFallo(int i) {
  xSemaphoreTake(mutexEstado, portMAX_DELAY);
  lecturaValida[i] = false;
  xSemaphoreGive(mutexEstado);
  vaciarSerial();
  if (fallosComunicacion[i] < 255) fallosComunicacion[i]++;
  if (fallosComunicacion[i] >= TIMEOUT_COMUNICACION) cortarPorFalloComunicacion(i);
}

void leer(int i) {
  if (mapa[i] == -1) return;
  setCanal(mapa[i]);
  float v = leerV(i, REINTENTOS_VOLTAJE);
  if (isnan(v)) { registrarFallo(i); return; }

  float a  = pzems[i].current();
  float w  = pzems[i].power();
  float e  = pzems[i].energy();
  float pf = pzems[i].pf();
  if (isnan(e)) { registrarFallo(i); return; }

  xSemaphoreTake(mutexEstado, portMAX_DELAY);
  lastV[i] = v;
  if (!isnan(a)) lastA[i] = a;
  if (!isnan(w)) lastW[i] = w;
  if (!isnan(pf)) lastPF[i] = pf;
  float calculo = (e * 1000.0f) - baseWh[i];
  if (calculo >= 0.0f) energiaWh[i] = calculo;
  lecturaValida[i] = true;
  if (estadoCanal[i] == EST_ERROR_COMUNICACION) {
    estadoCanal[i] = (rele[i] >= 0 && rele[i] < 8) ? EST_ACTIVO : EST_SIN_RELE;
    activo[i] = (rele[i] >= 0 && rele[i] < 8);
  }
  xSemaphoreGive(mutexEstado);
  fallosComunicacion[i] = 0;
}

// ======================= RE-ESCANEO =======================
void reescanearPerdidos() {
  bool buscar[N]; bool hayAlgo = false;
  for (int i = 0; i < N; i++) {
    buscar[i] = (mapa[i] == -1) || (fallosComunicacion[i] >= TIMEOUT_COMUNICACION);
    if (buscar[i]) hayAlgo = true;
  }
  if (!hayAlgo) return;
  Serial.println(">>> Re-escaneo de PZEM perdidos...");
  int hallado[N];
  buscarCanales(buscar, hallado, 1);
  for (int i = 0; i < N; i++) {
    if (!buscar[i] || hallado[i] == -1) continue;
    bool necesitaPreparar = (mapa[i] == -1) || !preparado[i];
    xSemaphoreTake(mutexEstado, portMAX_DELAY);
    if (mapa[i] != hallado[i]) {
      Serial.printf(">>> PZEM%d ahora en CH%d\n", i + 1, hallado[i]);
      mapa[i] = hallado[i];
    }
    fallosComunicacion[i] = 0;
    xSemaphoreGive(mutexEstado);
    if (necesitaPreparar) {
      bool ok = prepararEnergia(i);
      xSemaphoreTake(mutexEstado, portMAX_DELAY);
      if (rele[i] < 0 || rele[i] >= 8)      estadoCanal[i] = EST_SIN_RELE;
      else if (!ok)                         estadoCanal[i] = EST_ERROR_INICIAL;
      else { activo[i] = true;              estadoCanal[i] = EST_ACTIVO; }
      xSemaphoreGive(mutexEstado);
    }
  }
}

void imprimirEstado(int i) {
  EstadoCanal estado; float v,a,w,e,pf; int canal; uint8_t busSnap;
  xSemaphoreTake(mutexEstado, portMAX_DELAY);
  canal = mapa[i]; estado = estadoCanal[i]; busSnap = estadoReles;
  v = lastV[i]; a = lastA[i]; w = lastW[i]; e = energiaWh[i]; pf = lastPF[i];
  xSemaphoreGive(mutexEstado);

  bool releOn = (rele[i] >= 0) ? bitRead(busSnap, rele[i]) : false;
  if (canal == -1) { Serial.printf("[PZEM%d] NO ENCONTRADO (Rele=%s)\n", i + 1, releOn ? "ON" : "OFF"); return; }

  Serial.printf("[PZEM%d CH%d Rele=%s] %s  V=%.1fV I=%.3fA P=%.1fW E=%.3fWh PF=%.2f\n",
                i + 1, canal, releOn ? "ON" : "OFF", textoEstado(estado), v, a, w, e, pf);
}

// ======================= PUBLICACION THINGSPEAK =======================
bool subirThingSpeak() {
  if (WiFi.status() != WL_CONNECTED) return false;
  int intentos = 0, sinConexion = 0;
  for (int i = 0; i < N; i++) {
    float v,a,w,e,pf; bool valido; int canal;
    xSemaphoreTake(mutexEstado, portMAX_DELAY);
    canal = mapa[i]; v = lastV[i]; a = lastA[i]; w = lastW[i];
    e = energiaWh[i]; pf = lastPF[i]; valido = lecturaValida[i];
    xSemaphoreGive(mutexEstado);

    if (canal == -1 || !valido) continue;

    ThingSpeak.setField(1, v);
    ThingSpeak.setField(2, a);
    ThingSpeak.setField(3, w);
    ThingSpeak.setField(4, e);
    ThingSpeak.setField(6, pf);

    int code = ThingSpeak.writeFields(CH[i], API[i]);
    Serial.printf("  PZEM%d -> ThingSpeak: %s (HTTP %d)\n",
                  i + 1, code == 200 ? "OK" : "ERROR", code);
    intentos++;
    if (code <= -301 && code >= -304) sinConexion++;
    if (i < N - 1) vTaskDelay(pdMS_TO_TICKS(300));
  }
  return !(intentos > 0 && sinConexion == intentos);
}

// ======================= PUBLICACION Y SUSCRIPCION MQTT =======================
bool conectarMQTT() {
  if (mqtt.connected()) return true;
  String clientId = "ESP32Gabinete-";
  clientId += String((uint32_t)esp_random(), HEX);
  Serial.print(">>> Conectando a HiveMQ... ");
  if (mqtt.connect(clientId.c_str(), mqtt_user, mqtt_pass)) {
    Serial.println("¡Conectado!");
    mqtt.subscribe(mqtt_topic_reles); // Suscripcion al topico unico de relés
    return true;
  }
  Serial.printf("fallo, rc=%d\n", mqtt.state());
  return false;
}

bool publicarMQTT() {
  if (WiFi.status() != WL_CONNECTED || !mqtt.connected()) return false;

  contadorLectura++;
  int intentos = 0, exitos = 0;
  for (int i = 0; i < N; i++) {
    float a,w,e,pf; bool valido; int canal;
    xSemaphoreTake(mutexEstado, portMAX_DELAY);
    canal = mapa[i]; a = lastA[i]; w = lastW[i];
    e = energiaWh[i]; pf = lastPF[i]; valido = lecturaValida[i];
    xSemaphoreGive(mutexEstado);

    if (canal == -1 || !valido) continue;

    String mensaje = "{";
    mensaje += "\"id\": "              + String((int)ids[i]) + ",";
    mensaje += "\"corriente\": "       + String(a, 2)        + ",";
    mensaje += "\"potencia\": "        + String(w, 2)        + ",";
    mensaje += "\"energia\": "         + String(e, 3)        + ",";
    mensaje += "\"factor_potencia\": " + String(pf, 2)       + ",";
    mensaje += "\"lectura\": "         + String(contadorLectura);
    mensaje += "}";

    bool ok = mqtt.publish(mqtt_topic_sensor, mensaje.c_str());
    Serial.printf("  PZEM%d -> HiveMQ: %s  %s\n", i + 1, ok ? "OK" : "ERROR", mensaje.c_str());
    intentos++; if (ok) exitos++;
    mqtt.loop();
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return !(intentos > 0 && exitos == 0);
}

// ======================= RED / RECUPERACION =======================
void reiniciarWiFi() {
  Serial.println(">>> Sin red sana por mucho tiempo: reiniciando la pila WiFi...");
  mqtt.disconnect();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  vTaskDelay(pdMS_TO_TICKS(500));
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
}

void tareaRed(void* parametro) {
  (void)parametro;
  unsigned long ultimoEnvioTS     = millis();
  unsigned long ultimoEnvioMQTT   = millis();
  unsigned long ultimoIntentoWiFi = millis();
  unsigned long ultimoIntentoMQTT = 0;
  unsigned long ultimoExito       = millis();
  unsigned long ultimoResetWiFi   = millis();

  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      digitalWrite(LED_WIFI, LOW);
      if (millis() - ultimoIntentoWiFi >= WIFI_REINTENTO_MS) {
        Serial.println(">>> WiFi desconectado; reconectando...");
        WiFi.begin(ssid, password);
        ultimoIntentoWiFi = millis();
      }
    } else {
      digitalWrite(LED_WIFI, HIGH);

      if (!mqtt.connected()) {
        if (millis() - ultimoIntentoMQTT >= MQTT_REINTENTO_MS) {
          ultimoIntentoMQTT = millis();
          conectarMQTT();
        }
      } else {
        mqtt.loop();
      }

      if (millis() - ultimoEnvioTS >= TS_INTERVALO_MS) {
        ultimoEnvioTS = millis();
        if (subirThingSpeak()) ultimoExito = millis();
      }

      if (millis() - ultimoEnvioMQTT >= MQTT_INTERVALO_MS) {
        ultimoEnvioMQTT = millis();
        if (publicarMQTT()) ultimoExito = millis();
      }
    }

    unsigned long sinRed = millis() - ultimoExito;
    if (sinRed >= REINICIO_SIN_RED_MS) {
      Serial.println(">>> 30 min sin red sana: reiniciando ESP32.");
      Serial.flush();
      ESP.restart();
    } else if (sinRed >= WIFI_RESET_SIN_RED_MS &&
               millis() - ultimoResetWiFi >= WIFI_RESET_SIN_RED_MS) {
      ultimoResetWiFi = millis();
      reiniciarWiFi();
      ultimoIntentoWiFi = millis();
      ultimoIntentoMQTT = millis();
    }

    vTaskDelay(pdMS_TO_TICKS(WiFi.status() == WL_CONNECTED ? 50 : 500));
  }
}

// ======================= SETUP =======================
void setup() {
  Serial.begin(115200);
  mutexEstado = xSemaphoreCreateMutex();
  if (mutexEstado == nullptr) {
    while (true) delay(1000);
  }

  pinMode(LED_WIFI, OUTPUT);    digitalWrite(LED_WIFI, LOW);
  pinMode(LED_LECTURA, OUTPUT); digitalWrite(LED_LECTURA, LOW);

  pinMode(PIN_DS, OUTPUT); pinMode(PIN_RELOJ, OUTPUT); pinMode(PIN_LAUNCH, OUTPUT);
  digitalWrite(PIN_DS, LOW); digitalWrite(PIN_RELOJ, LOW); digitalWrite(PIN_LAUNCH, LOW);

  // Arrancar con los 3 relés apagados
  estadoReles = 0x00;
  aplicarBusReforzado(estadoReles);

  pinMode(MUX_S0, OUTPUT); pinMode(MUX_S1, OUTPUT);
  pinMode(MUX_S2, OUTPUT); pinMode(MUX_S3, OUTPUT);

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);

  // Hora UTC por NTP: se sincroniza sola al conectar el WiFi y cada hora
  configTime(0, 0, NTP_1, NTP_2, NTP_3);

  tsClient.setTimeout(3000);
  ThingSpeak.begin(tsClient);

  mqttClient.setInsecure();
  mqtt.setServer(mqtt_server, mqtt_port);
  mqtt.setCallback(mqttCallback); // Registrar escucha del tópico esp32/reles
  mqtt.setSocketTimeout(5);
  mqtt.setKeepAlive(30);
  mqtt.setBufferSize(512);

  delay(1000);
  Serial.println("=== Medicion ESP32 + 3 PZEM + Control Reles JSON (esp32/reles) ===");
  escanear();

  for (int i = 0; i < N; i++) {
    rele[i] = ASIGNACION_RELES[i];
    if (mapa[i] == -1) {
      preparado[i] = false;
      estadoCanal[i] = EST_NO_ENCONTRADO;
      continue;
    }
    bool ok = prepararEnergia(i);
    if (!ok) estadoCanal[i] = EST_ERROR_INICIAL;
  }

  iniciarMedicion();

  xTaskCreate(tareaRed, "RedTS_MQTT", 12288, nullptr, 1, nullptr);
  tReescaneo = millis();
  Serial.println(">>> Sistema listo. Topicos activos: 'esp32/sensores' y 'esp32/reles'.\n");
}

// ======================= LOOP =======================
void loop() {
  // Refresco preventivo del bus cada 2 segundos para mantener sincronizados los relés
  if (millis() - tRefresco >= 2000UL) {
    tRefresco = millis();
    xSemaphoreTake(mutexEstado, portMAX_DELAY);
    uint8_t estadoActual = estadoReles;
    xSemaphoreGive(mutexEstado);
    enviarBus(estadoActual);
  }

  // Apagar los relés cuya reserva terminó (revisión cada segundo)
  if (millis() - tVencimientos >= 1000UL) {
    tVencimientos = millis();
    revisarVencimientos();
  }

  // Lectura de los 3 PZEM cada 5 segundos
  if (millis() - tLectura >= 5000UL) {
    tLectura = millis();
    digitalWrite(LED_LECTURA, HIGH);
    for (int i = 0; i < N; i++) { leer(i); imprimirEstado(i); }
    Serial.println();
    digitalWrite(LED_LECTURA, LOW);
  }

  if (millis() - tReescaneo >= REESCANEO_INTERVALO_MS) {
    tReescaneo = millis();
    reescanearPerdidos();
  }

  delay(1);
}