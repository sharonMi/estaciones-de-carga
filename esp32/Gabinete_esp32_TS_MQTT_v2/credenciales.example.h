// Copia este archivo como credenciales.h (misma carpeta) y llena los valores.
// credenciales.h no se sube a GitHub (.gitignore).
#pragma once

// WiFi
const char* ssid     = "NOMBRE_DE_LA_RED";
const char* password = "CONTRASENA_WIFI";

// ThingSpeak: Write API Key de cada canal (3360039, 3372390, 3407943)
const char* API[] = { "WRITE_KEY_CANAL_1", "WRITE_KEY_CANAL_2", "WRITE_KEY_CANAL_3" };

// HiveMQ Cloud
const char* mqtt_server = "xxxxxxxx.s1.eu.hivemq.cloud";
const char* mqtt_user   = "USUARIO";
const char* mqtt_pass   = "CONTRASENA";
