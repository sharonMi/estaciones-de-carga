// Fragmento para el ESP32: apaga cada relé a la hora de fin de su reserva,
// aunque nadie tenga la página abierta y aunque se caiga internet.
//
// La página publica en el tópico esp32/reles (mensaje retenido):
//   {"rele1":1,"rele2":0,"rele3":0,"fin1":1796144400000}
// finN = hora de fin de la reserva en milisegundos desde 1970 (UTC). Solo viene
// cuando el relé N está encendido. Si un relé encendido no trae finN, se queda
// encendido hasta que la página lo apague (comportamiento anterior).
//
// Requiere: reloj sincronizado por NTP (ver syncClock() en ntp_timestamp.ino)
// y ArduinoJson (ya se usa para leer el JSON de los relés).
//
// INTEGRACIÓN (3 pasos):
//   1. Ajustar RELAY_PINS y RELAY_ON con los pines y la lógica de tu placa.
//   2. En el callback de MQTT, cuando llegue esp32/reles, llamar
//        aplicarMensajeReles(payload, length);
//      en lugar de hacer digitalWrite directamente.
//   3. En loop(), llamar revisarVencimientos();
#include <ArduinoJson.h>
#include <time.h>

const int  RELAY_PINS[3] = { 26, 27, 14 };  // <-- pines de rele1, rele2, rele3
const int  RELAY_ON      = HIGH;            // <-- LOW si el módulo de relés es activo en bajo
const int  RELAY_OFF     = (RELAY_ON == HIGH) ? LOW : HIGH;

bool     releEncendido[3] = { false, false, false };
uint64_t releFinMs[3]     = { 0, 0, 0 };    // 0 = sin hora de fin

// Hora actual en ms (UTC). Devuelve 0 si NTP aún no sincroniza.
uint64_t ahoraMs() {
  time_t s = time(nullptr);
  if (s < 1700000000) return 0;             // antes de nov-2023: reloj sin sincronizar
  return (uint64_t)s * 1000ULL;
}

void escribirRele(int i, bool encender) {
  releEncendido[i] = encender;
  digitalWrite(RELAY_PINS[i], encender ? RELAY_ON : RELAY_OFF);
}

// Aplica el estado pedido para un relé, respetando su hora de fin
void ponerRele(int i, bool encender, uint64_t finMs) {
  releFinMs[i] = encender ? finMs : 0;
  if (encender && finMs > 0) {
    uint64_t ahora = ahoraMs();
    // Reserva ya vencida (p. ej. mensaje retenido viejo al reiniciar) o reloj
    // sin sincronizar: no encender; revisarVencimientos() lo reintenta.
    if (ahora == 0 || ahora >= finMs) encender = false;
  }
  escribirRele(i, encender);
}

void aplicarMensajeReles(const byte* payload, unsigned int length) {
  StaticJsonDocument<256> doc;
  if (deserializeJson(doc, payload, length)) {
    Serial.println("JSON inválido en esp32/reles");
    return;
  }
  for (int i = 0; i < 3; i++) {
    String n = String(i + 1);
    bool encender  = (doc["rele" + n] | 0) == 1;
    uint64_t finMs = (uint64_t)(doc["fin" + n] | 0.0);   // 13 dígitos: se lee como double
    ponerRele(i, encender, finMs);
  }
}

// Llamar en loop(): apaga los relés cuyo horario terminó.
// También enciende uno pendiente si el reloj tardó en sincronizar al arrancar.
void revisarVencimientos() {
  static uint32_t ultimo = 0;
  if (millis() - ultimo < 1000) return;    // revisar una vez por segundo
  ultimo = millis();
  uint64_t ahora = ahoraMs();
  if (ahora == 0) return;
  for (int i = 0; i < 3; i++) {
    if (releFinMs[i] == 0) continue;
    bool debeEstar = ahora < releFinMs[i];
    if (releEncendido[i] != debeEstar) {
      escribirRele(i, debeEstar);
      Serial.printf("Relé %d %s por hora de fin\n", i + 1, debeEstar ? "encendido" : "apagado");
    }
    if (!debeEstar) releFinMs[i] = 0;
  }
}

// En setup(): para cada pin, pinMode(RELAY_PINS[i], OUTPUT) y
// digitalWrite(RELAY_PINS[i], RELAY_OFF) para arrancar con todo apagado.
