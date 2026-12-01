# SIMCE — Estaciones de carga EvoBike (IT Celaya)

Aplicación web para reservar y monitorear las estaciones de carga de vehículos eléctricos.

| Parte | Tecnología |
|---|---|
| Inicio de sesión, reservas y vehículos | Firebase Authentication + Firestore |
| Monitoreo (fuente principal, solo red local) | Grafana + InfluxDB en la Raspberry Pi |
| Monitoreo (respaldo) | ThingSpeak |
| Medición | ESP32 + PZEM-004T |

```
ESP32 (PZEM-004T) ──MQTT──► Python (Raspberry) ──► InfluxDB :8086 ──► Grafana :3000
        │                                                │                │
        └──────────► ThingSpeak (respaldo)               ▼                ▼
                                                 lectura actual     gráficas (iframes)
                                                        └──── aplicación web ────┘
```

La app consulta primero la Raspberry Pi. Si no responde en 3 s, usa ThingSpeak y vuelve a
intentar con la Raspberry cada minuto. La página de monitoreo indica qué fuente está usando.

---

## Iniciar la app en la Raspberry Pi con Grafana

En esta modalidad la Raspberry Pi tiene todo: InfluxDB, Grafana y la aplicación web. Los
usuarios la abren desde cualquier equipo conectado a la misma red WiFi.

### Datos de la Raspberry Pi

| Dato | Valor |
|---|---|
| IP en la red local | `192.168.1.213` (reservarla en el router) |
| Aplicación web | `http://192.168.1.213:8080` |
| Grafana | `http://192.168.1.213:3000` |
| InfluxDB 1.x | `http://192.168.1.213:8086` |
| Base de datos | `sensores_db` |
| Measurement | `lecturas_esp32` (tag `id` = número de estación) |
| Campos | `corriente`, `potencia`, `energia`, `factor_potencia` (+ `voltaje`, `frecuencia` recomendados) |

Dashboards de Grafana por estación (`App.STATIONS` en `app.js`):

| Estación | UID | Slug |
|---|---|---|
| 1 | `adq7b5k` | `pzem004t-id23-1` |
| 2 | `gigwssj` | `pzem004t-id23-2` |
| 3 | `giqt444` | `pzem004t-id23-3` |

En cada dashboard, los paneles deben tener estos IDs: **1** corriente, **2** potencia,
**3** energía y **4** factor de potencia.

### 1. Verificar que la Raspberry ya recibe datos

Desde la Raspberry (o cualquier equipo de la red):

```bash
# InfluxDB está activo (responde 204)
curl -i http://192.168.1.213:8086/ping

# Última lectura de la estación 1
curl -G http://192.168.1.213:8086/query \
  --data-urlencode "db=sensores_db" \
  --data-urlencode "q=SELECT * FROM \"lecturas_esp32\" WHERE \"id\" = '1' ORDER BY time DESC LIMIT 1"

# Grafana está activo
curl http://192.168.1.213:3000/api/health
```

Si la consulta no devuelve `series`, revisar que el script de Python esté escribiendo en
InfluxDB antes de continuar.

### 2. Configurar Grafana para mostrarse dentro de la app

En `/etc/grafana/grafana.ini`:

```ini
[security]
allow_embedding = true

[auth.anonymous]
enabled = true
org_name = Main Org.
org_role = Viewer

[date_formats]
default_timezone = America/Mexico_City
```

```bash
sudo systemctl restart grafana-server
```

El acceso anónimo es solo de lectura. No hay que exponer los puertos 3000, 8086 ni 8080
fuera de la red local.

### 3. Descargar la aplicación en la Raspberry

El repositorio es privado, así que la Raspberry necesita autenticarse con GitHub una vez:

```bash
sudo apt install -y git gh
gh auth login            # elegir GitHub.com → HTTPS → iniciar sesión en el navegador
cd /home/pi
gh repo clone sharonMi/estaciones-de-carga
```

Si la Raspberry cambió de IP, actualizar `App.LOCAL` en `app.js`:

```js
LOCAL: {
    grafanaUrl:  'http://192.168.1.213:3000',
    influxUrl:   'http://192.168.1.213:8086',
    influxDb:    'sensores_db',
    measurement: 'lecturas_esp32',
    ...
}
```

### 4. Dejar la aplicación corriendo como servicio

```bash
# Ajustar User y WorkingDirectory en el archivo si el usuario no es "pi"
sudo cp /home/pi/estaciones-de-carga/raspberry/simce-web.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now simce-web
systemctl status simce-web
```

Con esto, la app arranca sola cada vez que se enciende la Raspberry.

### 5. Autorizar la IP en Firebase (una sola vez)

Firebase solo permite iniciar sesión desde direcciones autorizadas. `192.168.1.213` ya está
autorizada (25/10/2026). Si la Raspberry cambia de IP, hay que agregar la nueva en:

**Firebase Console → Authentication → Settings → Authorized domains → Add domain**

Sin este paso, la página carga pero el inicio de sesión con Google falla.

### 6. Probar

1. Desde un equipo en la misma red WiFi, abrir `http://192.168.1.213:8080`.
2. Iniciar sesión e ir a **Monitoreo**.
3. El aviso superior debe decir **«Fuente: Grafana + InfluxDB en la Raspberry Pi (red
   local)»** y las gráficas deben tener la etiqueta **Grafana**.
4. Si dice **«Usando respaldo ThingSpeak»**, el mensaje explica el motivo (la Raspberry no
   respondió, no hay lecturas de esa estación, etc.).

### Actualizar la app en la Raspberry

```bash
cd /home/pi/estaciones-de-carga
git pull
```

No hace falta reiniciar el servicio: los cambios se ven al recargar la página.

### Limitaciones de la modalidad local

- Solo funciona dentro de la red WiFi de la Raspberry.
- Hay que abrir la app por **http**. Desde una página https, como Firebase Hosting, el
  navegador bloquea las consultas a la Raspberry y siempre se usa ThingSpeak.
- Para usarla desde fuera de la red se necesita un dominio y un túnel fijo (pendiente).

Más detalles de configuración de Grafana e InfluxDB en [`raspberry/README.md`](raspberry/README.md).

---

## Desarrollo en tu propio equipo

```bash
python3 -m http.server 8080
# abrir http://localhost:8080
```

Si el equipo está en la misma red que la Raspberry, se usan sus datos. Si no, se usa
ThingSpeak.

## Firebase

```bash
npm install -g firebase-tools
firebase login
firebase deploy --only firestore:rules   # reglas de seguridad (firestore.rules)
firebase deploy --only hosting           # publicar en Firebase Hosting (usa ThingSpeak)
```

Edita siempre `firestore.rules` en el repositorio y despliega desde aquí. Si se modifican en
la consola, el repositorio queda desactualizado.

## Métricas de funcionamiento

Mientras la página de **Monitoreo** está abierta, mide la **latencia extremo a extremo** de
cada lectura nueva y guarda un resumen por estación cada 5 minutos en la colección
`metricas` de Firestore:

```
T0  medición en el ESP32 (created_at / time, UTC)
T1  llegada a ThingSpeak o InfluxDB
T2  respuesta de la consulta a la página                ← consulta_ms = T2 − inicio de la consulta
T3  lectura dibujada en pantalla (hora del servidor)    ← latencia_ms = T3 − T0
```

| Campo | Qué indica |
|---|---|
| `latencia_ms`, `latencia_p50_ms`, `latencia_p95_ms` | Latencia extremo a extremo (indicador principal) |
| `consulta_ms`, `consulta_p95_ms` | Duración de la consulta a la fuente de datos |
| `lecturas_nuevas`, `lecturas_invalidas`, `sin_datos_recientes`, `errores_consulta` | Integridad y disponibilidad |
| `fuentes` | Consultas atendidas por Grafana y por ThingSpeak |
| `desfase_reloj_ms`, `rtt_reloj_ms` | Desfase del reloj del equipo y tiempo de ida y vuelta a Firestore |
| `zona_horaria`, `utc_offset_min` | Debe ser `America/Mexico_City` y `-360` (UTC−6, sin horario de verano) |
| `fin_periodo_cliente` vs `fecha_registro` | La diferencia valida que la corrección del reloj funciona |

La página **Reporte** (`reporte.html`) muestra estos indicadores para las últimas 24 horas, 7 o
30 días, por estación, con metas, gráficas de tendencia (p95 de latencia e integridad), tabla
de resumen, verificación del reloj y la zona horaria, y exportación a CSV para entregarlos.
Cada vez que se abre lee los registros del periodo (hasta 5000), lo que cuenta en la cuota de
lecturas de Firestore (50 000 al día en el plan gratuito).

Notas:
- La latencia incluye la espera entre consultas (10 s en red local, 30 s con ThingSpeak).
- Si el ESP32 no envía `created_at`, T0 es la hora de llegada a ThingSpeak y la latencia no
  incluye el tramo ESP32 → nube (ver `esp32/ntp_timestamp.ino`).
- Una latencia negativa indica que el reloj del ESP32 va adelantado respecto al servidor.

## Control de los relés (reservas)

La página y el ESP32 se comunican por HiveMQ Cloud en el tópico `esp32/reles` (mensaje retenido):

```
{"rele1":1,"rele2":0,"rele3":0,"fin1":1796144400000}
```

1. El usuario reserva y, al llegar, presiona **«Confirmar llegada»** en Reservar (desde 10 min antes
   del inicio hasta el fin). Sin confirmar, la estación no se enciende y la reserva queda como
   `no_confirmada`.
2. Con la reserva confirmada y en horario, la página publica `releN = 1` y `finN` (hora de fin en ms
   UTC). Cada navegador solo cambia los relés de las reservas de su usuario.
3. El ESP32 apaga el relé a la hora `finN` aunque nadie tenga la página abierta o se caiga internet
   (necesita hora NTP). Cualquier navegador que abra la app también apaga relés vencidos.

### Firmware del ESP32

`esp32/Gabinete_esp32_TS_MQTT_v2/` (3 PZEM-004T, ThingSpeak, HiveMQ y relés por 74HC595).
Las credenciales no se suben al repositorio:

```bash
cd esp32/Gabinete_esp32_TS_MQTT_v2
cp credenciales.example.h credenciales.h   # llenar WiFi, Write API Keys de ThingSpeak y HiveMQ
```

Abrir `Gabinete_esp32_TS_MQTT_v2.ino` en Arduino IDE y cargarlo. Para probar: reservar 2 minutos,
confirmar llegada, cerrar la página y verificar en el monitor serie
`>>> [Hora de fin] R1=0 ...` al terminar.

## Estructura

| Ruta | Contenido |
|---|---|
| `index.html`, `reservar.html`, `historial.html`, `monitoreo.html` | Páginas de las estaciones de carga |
| `reporte.html`, `reporte.js` | Reporte de funcionamiento (indicadores de la colección `metricas`) |
| `app.js` | Lógica compartida: Firebase, fuentes de monitoreo, sincronización temporal y estimación de carga |
| `firestore.rules` | Reglas de seguridad de Firestore |
| `raspberry/` | Configuración de Grafana/InfluxDB y servicio de systemd |
| `esp32/` | Firmware del ESP32 (`Gabinete_esp32_TS_MQTT_v2/`) y fragmento de NTP para ThingSpeak |
| `variables*.html`, `SetPoint*.html`, `Invernadero.html` | Páginas del invernadero |

## Versiones

- `v2-thingspeak`: última versión con ThingSpeak como única fuente (`git checkout v2-thingspeak`).
- `main`: Grafana + InfluxDB en red local con respaldo de ThingSpeak.
