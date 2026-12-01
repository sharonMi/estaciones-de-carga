const App = {
    STATIONS: [
        { id: 1, channel: '3360039', apiKey: 'MMUHRVIAOTKL8QHQ' },
        { id: 2, channel: '3372390', apiKey: 'UQYT8WT4I9PS085D' },
        { id: 3, channel: '3407943', apiKey: 'SVABK6Q2I4RN2QX4' }
    ],

    // ---------- Configuración HiveMQ Cloud (Tópico Único JSON) ----------
    MQTT_CONFIG: {
        url: 'wss://39fadc2abcaa4073814191b4fb25319e.s1.eu.hivemq.cloud:8884/mqtt',
        user: 'eber_zavala',
        pass: 'zavala_rasp',
        topicReles: 'esp32/reles'
    },
    mqttClient: null,
    mqttConnected: false,
    lastPublishedPayload: null,
    relayStates: { rele1: 0, rele2: 0, rele3: 0 },
    // Estado real del broker (mensaje retenido). Hasta conocerlo no se publica,
    // para no sobrescribir con ceros un relé encendido por otro usuario.
    relayStateKnown: false,
    // Relés que encendió ESTE navegador por una reserva del usuario
    ownedRelays: {},
    // Estaciones con una reserva vencida cuyo relé falta apagar
    pendingOff: {},
    cachedReservations: [],
    reservationsLoaded: false,
    schedulerTimer: null,

    initMQTT() {
        if (typeof mqtt === 'undefined' || this.mqttClient) return;

        var self = this;
        var clientId = 'simce_reles_' + Math.random().toString(16).substring(2, 8);

        this.mqttClient = mqtt.connect(this.MQTT_CONFIG.url, {
            clientId: clientId,
            username: this.MQTT_CONFIG.user,
            password: this.MQTT_CONFIG.pass,
            clean: true,
            reconnectPeriod: 3000
        });

        this.mqttClient.on('connect', function() {
            self.mqttConnected = true;
            self.mqttClient.subscribe(self.MQTT_CONFIG.topicReles);
            self.lastPublishedPayload = null;
            // Si el broker no tiene mensaje retenido, se asume todo apagado tras 2 s
            setTimeout(function() {
                if (!self.relayStateKnown) { self.relayStateKnown = true; self.evaluateRelaySchedule(); }
            }, 2000);
            window.dispatchEvent(new Event('simce:mqtt-update'));
        });

        this.mqttClient.on('message', function(topic, message) {
            if (topic === self.MQTT_CONFIG.topicReles) {
                try {
                    self.relayStates = self.parseRelayState(JSON.parse(message.toString()));
                    var first = !self.relayStateKnown;
                    self.relayStateKnown = true;
                    if (first) self.evaluateRelaySchedule();
                    window.dispatchEvent(new Event('simce:mqtt-update'));
                } catch (e) {
                    console.warn('JSON inválido en esp32/reles:', e);
                }
            }
        });

        this.mqttClient.on('close', function() {
            self.mqttConnected = false;
            self.relayStateKnown = false;
            window.dispatchEvent(new Event('simce:mqtt-update'));
        });
    },

    // Mensaje del tópico: {"rele1":1,"rele2":0,"rele3":0,"fin1":<ms>}
    // finN = hora (epoch ms, UTC) en que termina la reserva que encendió el relé N.
    // Con ella cualquier navegador puede apagar un relé vencido aunque su dueño ya no
    // tenga la página abierta. El ESP32 solo necesita leer releN.
    parseRelayState(data) {
        var st = {};
        [1, 2, 3].forEach(function(id) { st['rele' + id] = data['rele' + id] ? 1 : 0; });
        [1, 2, 3].forEach(function(id) {
            var fin = Number(data['fin' + id]);
            if (st['rele' + id] && fin > 0) st['fin' + id] = fin;
        });
        return st;
    },

    // Confirmación de llegada: el relé solo se enciende si el usuario confirma desde la
    // app que ya está en la estación. Se puede confirmar desde CONFIRM_EARLY_MS antes
    // del inicio hasta el fin (si llega tarde, carga el tiempo que queda). Si nunca
    // confirma, la estación no se enciende y la reserva queda como "no_confirmada".
    CONFIRM_EARLY_MS: 10 * 60 * 1000,

    reservationWindow(r) {
        var startMs = Date.parse(r.date + 'T' + this.normalizeTime(r.startTime));
        var endMs   = Date.parse(r.date + 'T' + this.normalizeTime(r.endTime));
        if (endMs < startMs) endMs += 24 * 60 * 60 * 1000;
        var now = this.serverNow();
        return {
            startMs: startMs, endMs: endMs,
            canConfirm: !r.confirmada && now >= startMs - this.CONFIRM_EARLY_MS && now < endMs,
            charging:   !!r.confirmada && now >= startMs && now < endMs
        };
    },

    confirmReservationAsync(id) {
        var self = this;
        return fbDb.collection('reservas').doc(id).update({
            confirmada: true,
            hora_confirmacion: firebase.firestore.FieldValue.serverTimestamp()
        }).then(function() { return self.refreshReservationsCache(); });
    },

    normalizeTime(t) {
        return (t && t.length === 5) ? t + ':00' : t;
    },

    startRelayScheduler() {
        var self = this;
        if (this.schedulerTimer) return;

        // Cargar reservas activas/pendientes desde Firestore
        this.refreshReservationsCache();
        setInterval(function() { self.refreshReservationsCache(); }, 15000);

        // Evaluar el reloj cada 500 ms
        this.schedulerTimer = setInterval(function() {
            self.evaluateRelaySchedule();
        }, 500);
    },

    refreshReservationsCache() {
        var self = this;
        if (!fbAuth.currentUser) return Promise.resolve([]);
        return this.getReservationsAsync().then(function(list) {
            self.cachedReservations = list;
            self.reservationsLoaded = true;
            self.evaluateRelaySchedule();
            return list;
        }).catch(function(err) {
            console.error('Error al cargar reservas:', err);
            return self.cachedReservations;
        });
    },

    evaluateRelaySchedule() {
        var nowMs = this.serverNow();
        var nowDate = new Date(nowMs);
        var activeByStation  = { 1: null, 2: null, 3: null };   // confirmadas y en horario
        var waitingByStation = { 1: null, 2: null, 3: null };   // en horario, sin confirmar
        var expiredIds = [];
        var expiredUnconfirmed = {};
        var expiredStations = {};
        var activeEnd = {};

        this.cachedReservations.forEach(function(r) {
            if (r.estado !== 'pendiente') return;
            var startMs = Date.parse(r.date + 'T' + App.normalizeTime(r.startTime));
            var endMs   = Date.parse(r.date + 'T' + App.normalizeTime(r.endTime));
            // Reserva que cruza la medianoche: termina al día siguiente
            if (endMs < startMs) endMs += 24 * 60 * 60 * 1000;

            if (nowMs >= endMs) {
                expiredIds.push(r.id);
                expiredStations[r.stationId] = true;
                if (!r.confirmada) expiredUnconfirmed[r.id] = true;
            } else if (nowMs >= startMs && nowMs < endMs && !r.confirmada) {
                waitingByStation[r.stationId] = r;
            } else if (nowMs >= startMs && nowMs < endMs) {
                activeByStation[r.stationId] = r;
                activeEnd[r.stationId] = Math.max(activeEnd[r.stationId] || 0, endMs);
            }
        });

        // Marcar como completadas en Firestore las reservas cuyo tiempo terminó
        if (expiredIds.length) {
            expiredIds.forEach(function(id) {
                var estado = expiredUnconfirmed[id] ? 'no_confirmada' : 'completada';
                fbDb.collection('reservas').doc(id).update({ estado: estado }).catch(function() {});
            });
            this.cachedReservations = this.cachedReservations.filter(function(r) {
                return expiredIds.indexOf(r.id) === -1;
            });
            window.dispatchEvent(new Event('simce:reservations-updated'));
        }

        // Construir el JSON único para los 3 relés partiendo del estado actual del broker.
        // Este navegador solo conoce las reservas de su usuario, así que solo cambia
        // los relés de esas reservas: enciende al iniciar y apaga al terminar o cancelar.
        // Los relés de otros usuarios se dejan como estén.
        var self = this;
        var current = this.relayStates;
        var on = {}, fin = {}, owned = {};
        Object.keys(expiredStations).forEach(function(id) { self.pendingOff[id] = true; });
        [1, 2, 3].forEach(function(id) {
            on[id]  = current['rele' + id] ? 1 : 0;
            fin[id] = current['fin' + id];
            if (activeByStation[id]) {
                on[id] = 1; fin[id] = activeEnd[id]; owned[id] = true;
            } else if (self.ownedRelays[id] || self.pendingOff[id] || (on[id] && fin[id] && nowMs >= fin[id])) {
                on[id] = 0;
            }
        });
        var targetState = this.parseRelayState({
            rele1: on[1], rele2: on[2], rele3: on[3], fin1: fin[1], fin2: fin[2], fin3: fin[3]
        });
        var payload = JSON.stringify(targetState);

        // No publicar hasta tener las reservas y el estado retenido del broker
        if (this.reservationsLoaded && this.relayStateKnown && this.mqttClient && this.mqttClient.connected) {
            if (payload !== JSON.stringify(this.relayStates) && payload !== this.lastPublishedPayload) {
                this.mqttClient.publish(this.MQTT_CONFIG.topicReles, payload, { qos: 1, retain: true });
                this.lastPublishedPayload = payload;
                this.relayStates = targetState;
            }
            this.ownedRelays = owned;
            this.pendingOff  = {};
        }

        window.dispatchEvent(new CustomEvent('simce:tick', {
            detail: { now: nowDate, activeByStation: activeByStation, waitingByStation: waitingByStation, relayStates: targetState }
        }));
    },

    getStationConfig(stationId) {
        return this.STATIONS.find(function(s) { return s.id === stationId; });
    },

    tsFeedUrl(stationId) {
        var cfg = this.getStationConfig(stationId);
        return 'https://api.thingspeak.com/channels/' + cfg.channel + '/feeds/last.json?api_key=' + cfg.apiKey;
    },

    tsChartUrl(stationId, field, color, title, yaxis) {
        var cfg = this.getStationConfig(stationId);
        return 'https://thingspeak.com/channels/' + cfg.channel + '/charts/' + field +
            '?bgcolor=%23ffffff&color=%23' + color + '&dynamic=true&results=60&title=' + encodeURIComponent(title) +
            '&type=line&xaxis=Tiempo&yaxis=' + encodeURIComponent(yaxis) + '&api_key=' + cfg.apiKey;
    },

    GRAFANA: {
        baseUrl: 'https://pi.tail300962.ts.net',
        orgId: 1,
        theme: 'light',
        refresh: '5s',
        from: 'now-2m',
        to: 'now',
        probeTimeoutMs: 4000,
        stations: {
            1: { uid: 'adq7b5k', slug: 'pzem004t-id23-1', panels: { 2: 1, 3: 2, 4: 3, 6: 4 } },
            2: { uid: 'gigwssj', slug: 'pzem004t-id23-2', panels: { 2: 1, 3: 2, 4: 3, 6: 4 } },
            3: { uid: 'giqt444', slug: 'pzem004t-id23-3', panels: { 2: 1, 3: 2, 4: 3, 6: 4 } }
        }
    },
    grafanaAvailable: false,

    grafanaConfigured(stationId, field) {
        var st = this.GRAFANA.stations[stationId];
        return !!(st && st.uid && st.panels && st.panels[field]);
    },

    grafanaChartUrl(stationId, field) {
        var g = this.GRAFANA, st = g.stations[stationId];
        return g.baseUrl + '/d-solo/' + encodeURIComponent(st.uid) + '/' + encodeURIComponent(st.slug || 'estacion') +
            '?orgId=' + g.orgId + '&panelId=' + st.panels[field] +
            '&theme=' + g.theme + '&refresh=' + g.refresh +
            '&from=' + encodeURIComponent(g.from) + '&to=' + encodeURIComponent(g.to);
    },

    probeGrafana() {
        var self = this;
        var ctrl = (typeof AbortController !== 'undefined') ? new AbortController() : null;
        var timer = ctrl ? setTimeout(function() { ctrl.abort(); }, this.GRAFANA.probeTimeoutMs) : null;
        return fetch(this.GRAFANA.baseUrl + '/api/health', { mode: 'no-cors', cache: 'no-store', signal: ctrl ? ctrl.signal : undefined })
            .then(function() { self.grafanaAvailable = true; return true; })
            .catch(function() { self.grafanaAvailable = false; return false; })
            .then(function(ok) { if (timer) clearTimeout(timer); return ok; });
    },

    chartSource(stationId, field) {
        return (this.grafanaAvailable && this.grafanaConfigured(stationId, field)) ? 'grafana' : 'thingspeak';
    },

    chartUrl(stationId, field, color, title, yaxis) {
        return this.chartSource(stationId, field) === 'grafana'
            ? this.grafanaChartUrl(stationId, field)
            : this.tsChartUrl(stationId, field, color, title, yaxis);
    },

    logout() {
        fbAuth.signOut().then(function() {
            window.location.href = 'login.html';
        });
    },

    initUI(activePage) {
        var self = this;
        return new Promise(function(resolve) {
            fbAuth.onAuthStateChanged(function(user) {
                if (!user) {
                    window.location.href = 'login.html';
                    resolve(false);
                    return;
                }

                var displayName = user.displayName || user.email;
                var userEl = document.querySelector('.user-info strong');
                if (userEl) userEl.textContent = displayName;

                var avatarEl = document.querySelector('.avatar');
                if (avatarEl) avatarEl.textContent = displayName.charAt(0).toUpperCase();

                document.querySelectorAll('.sidebar-nav a').forEach(function(a) {
                    if (a.getAttribute('data-page') === activePage) a.classList.add('active');
                });

                var dateEl = document.querySelector('.date-display');
                if (dateEl) {
                    dateEl.textContent = new Date().toLocaleDateString('es-MX', {
                        weekday: 'long', year: 'numeric', month: 'long', day: 'numeric'
                    });
                }

                document.querySelector('.logout-btn')?.addEventListener('click', function() {
                    self.logout();
                });

                var toggle  = document.querySelector('.menu-toggle');
                var sidebar = document.querySelector('.sidebar');
                var overlay = document.querySelector('.overlay');
                if (toggle && sidebar) {
                    toggle.addEventListener('click', function() {
                        sidebar.classList.toggle('open');
                        overlay?.classList.toggle('active');
                    });
                    overlay?.addEventListener('click', function() {
                        sidebar.classList.remove('open');
                        overlay.classList.remove('active');
                    });
                }

                self.initMockData();
                self.initMQTT();
                self.startRelayScheduler();
                resolve(true);
            });
        });
    },

    initMockData() {
        if (!localStorage.getItem('ev_stations')) {
            localStorage.setItem('ev_stations', JSON.stringify([
                { id: 1, name: 'Estación 1', status: 'available', vehicle: null, pzem: { voltage: 0, current: 0, power: 0, energy: 0, frequency: 0, pf: 0 } },
                { id: 2, name: 'Estación 2', status: 'available', vehicle: null, pzem: { voltage: 0, current: 0, power: 0, energy: 0, frequency: 0, pf: 0 } },
                { id: 3, name: 'Estación 3', status: 'available', vehicle: null, pzem: { voltage: 0, current: 0, power: 0, energy: 0, frequency: 0, pf: 0 } }
            ]));
        }
        if (!localStorage.getItem('ev_history')) {
            localStorage.setItem('ev_history', JSON.stringify([
                { id: 'h1', stationId: 1, date: '2026-09-16', startTime: '08:00', endTime: '09:30', vehicleBrand: 'NIU NQi GT', energyConsumed: 2.1, user: 'juan.p', peakPower: 1450 }
            ]));
        }
    },

    getStations() { return JSON.parse(localStorage.getItem('ev_stations') || '[]'); },
    getHistory()  { return JSON.parse(localStorage.getItem('ev_history')  || '[]'); },

    // --- Firestore: Reservaciones ---
    addReservationAsync(r) {
        var self = this;
        var user = fbAuth.currentUser;
        r.id_usuario     = user.uid;
        r.email_usuario  = user.email;
        r.nombre_usuario = user.displayName || user.email;
        r.estado         = 'pendiente';
        r.confirmada     = false;
        r.fecha_creacion = firebase.firestore.FieldValue.serverTimestamp();
        return fbDb.collection('reservas').add(r).then(function(ref) {
            return self.refreshReservationsCache().then(function() { return ref; });
        });
    },

    getReservationsAsync() {
        var user = fbAuth.currentUser;
        // Solo las pendientes: se consulta cada 15 s y así no se leen las ya terminadas
        return fbDb.collection('reservas')
            .where('id_usuario', '==', user.uid)
            .where('estado', '==', 'pendiente')
            .get()
            .then(function(snapshot) {
                var docs = snapshot.docs.map(function(doc) {
                    return Object.assign({ id: doc.id }, doc.data());
                });
                return docs
                    .sort(function(a, b) {
                        var ta = a.fecha_creacion ? a.fecha_creacion.seconds : 0;
                        var tb = b.fecha_creacion ? b.fecha_creacion.seconds : 0;
                        return tb - ta;
                    });
            });
    },

    cancelReservationAsync(id) {
        var self = this;
        return fbDb.collection('reservas').doc(id).update({ estado: 'cancelada' }).then(function() {
            return self.refreshReservationsCache();
        });
    },

    getAllReservationsAsync() {
        var user = fbAuth.currentUser;
        return fbDb.collection('reservas')
            .where('id_usuario', '==', user.uid)
            .get()
            .then(function(snapshot) {
                return snapshot.docs.map(function(doc) {
                    return Object.assign({ id: doc.id }, doc.data());
                }).sort(function(a, b) {
                    var ta = a.fecha_creacion ? a.fecha_creacion.seconds : 0;
                    var tb = b.fecha_creacion ? b.fecha_creacion.seconds : 0;
                    return tb - ta;
                });
            });
    },

    // --- Firestore: Vehículos ---
    addVehicleAsync(v) {
        var user = fbAuth.currentUser;
        v.id_usuario     = user.uid;
        v.fecha_registro = firebase.firestore.FieldValue.serverTimestamp();
        return fbDb.collection('vehiculos').add(v);
    },

    getVehiclesAsync() {
        var user = fbAuth.currentUser;
        return fbDb.collection('vehiculos')
            .where('id_usuario', '==', user.uid)
            .get()
            .then(function(snapshot) {
                return snapshot.docs.map(function(doc) {
                    return Object.assign({ id: doc.id }, doc.data());
                });
            });
    },

    updateVehicleAsync(vehiculoId, cambios) {
        return fbDb.collection('vehiculos').doc(vehiculoId).update(cambios);
    },

    deleteVehicleAsync(vehiculoId) {
        var self = this;
        var user = fbAuth.currentUser;
        return fbDb.collection('reservas')
            .where('id_usuario', '==', user.uid)
            .where('id_vehiculo', '==', vehiculoId)
            .get()
            .then(function(snapshot) {
                var batch = fbDb.batch();
                snapshot.docs.forEach(function(doc) { batch.delete(doc.ref); });
                batch.delete(fbDb.collection('vehiculos').doc(vehiculoId));
                return batch.commit().then(function() {
                    return self.refreshReservationsCache();
                });
            });
    },

    // --- Sincronización temporal ---
    TIME_RULES: {
        maxFutureSkew: 2 * 60 * 1000,
        maxAge:        5 * 60 * 1000,
        maxClockSkew:  30 * 1000
    },
    clockOffset: 0,
    clockRtt:    null,
    clockSynced: false,
    lastReadings: {},

    syncServerClock() {
        var self = this;
        var user = fbAuth.currentUser;
        var ref  = fbDb.collection('sincronizacion').doc(user.uid);
        var t0   = Date.now();
        return ref.set({ hora_servidor: firebase.firestore.FieldValue.serverTimestamp() })
            .then(function() { return ref.get({ source: 'server' }); })
            .then(function(doc) {
                var t1  = Date.now();
                var srv = doc.data().hora_servidor.toMillis();
                self.clockOffset = srv - (t0 + t1) / 2;
                self.clockRtt    = t1 - t0;
                self.clockSynced = true;
                return { offset: self.clockOffset, rtt: t1 - t0 };
            });
    },

    serverNow() {
        return Date.now() + this.clockOffset;
    },

    validateReading(stationId, createdAt, entryId) {
        var rules = this.TIME_RULES;
        var time  = Date.parse(createdAt);
        var prev  = this.lastReadings[stationId];

        if (isNaN(time)) return { level: 'error', message: 'Marca de tiempo inválida' };
        var age = this.serverNow() - time;
        var result;

        if (prev && entryId < prev.entryId) {
            result = { level: 'error', message: 'Lectura fuera de orden (entry #' + entryId + ' < #' + prev.entryId + ')' };
        } else if (prev && entryId > prev.entryId && time <= prev.time) {
            result = { level: 'error', message: 'Marca de tiempo no creciente respecto a la lectura anterior' };
        } else if (age < -rules.maxFutureSkew) {
            result = { level: 'error', message: 'Marca de tiempo en el futuro: revisar NTP del dispositivo' };
        } else if (age > rules.maxAge) {
            result = { level: 'warning', message: 'Sin datos recientes (hace ' + this.formatAge(age) + ')' };
        } else if (prev && entryId === prev.entryId) {
            result = { level: 'ok', message: 'Sin lecturas nuevas desde la última consulta' };
        } else {
            result = { level: 'ok', message: 'Sincronizado (hace ' + this.formatAge(age) + ')' };
        }

        result.isNew = !prev || entryId !== prev.entryId;
        if (result.level !== 'error') this.lastReadings[stationId] = { entryId: entryId, time: time };
        result.age = age;
        return result;
    },

    // --- Métricas ---
    METRICS_FLUSH_MS: 5 * 60 * 1000,
    METRICS_MAX_SAMPLES: 300,
    metrics: {},
    metricsStart: null,

    metricsBucket(stationId) {
        if (!this.metrics[stationId]) {
            this.metrics[stationId] = {
                latencias: [], consultas: [], fuentes: {},
                nuevas: 0, invalidas: 0, sinDatosRecientes: 0, total: 0, errores: 0
            };
        }
        return this.metrics[stationId];
    },

    recordReading(stationId, reading, check) {
        var b = this.metricsBucket(stationId);
        if (this.metricsStart === null) this.metricsStart = this.serverNow();
        b.total++;
        b.fuentes[reading.source] = (b.fuentes[reading.source] || 0) + 1;
        if (b.consultas.length < this.METRICS_MAX_SAMPLES) b.consultas.push(reading.fetchMs);
        if (check.level === 'error')   b.invalidas++;
        if (check.level === 'warning') b.sinDatosRecientes++;
        if (check.isNew && check.level !== 'error') {
            b.nuevas++;
            var latencia = Math.round(this.serverNow() - Date.parse(reading.time));
            if (b.latencias.length < this.METRICS_MAX_SAMPLES) b.latencias.push(latencia);
        }
    },

    recordFetchError(stationId) {
        if (this.metricsStart === null) this.metricsStart = this.serverNow();
        var b = this.metricsBucket(stationId);
        b.total++;
        b.errores++;
    },

    percentile(values, p) {
        if (!values.length) return null;
        var sorted = values.slice().sort(function(a, b) { return a - b; });
        var idx = Math.min(sorted.length - 1, Math.ceil(p / 100 * sorted.length) - 1);
        return sorted[Math.max(0, idx)];
    },

    flushMetrics(pagina) {
        var self = this;
        var user = fbAuth.currentUser;
        var ids  = Object.keys(this.metrics);
        if (!user || !ids.length) return Promise.resolve(0);

        var inicio = this.metricsStart;
        var fin    = this.serverNow();
        var tz     = Intl.DateTimeFormat().resolvedOptions().timeZone || '';
        var batch  = fbDb.batch();

        ids.forEach(function(id) {
            var b = self.metrics[id];
            batch.set(fbDb.collection('metricas').doc(), {
                id_usuario: user.uid, pagina: pagina, estacion: parseInt(id, 10),
                fuentes: b.fuentes, consultas: b.total, lecturas_nuevas: b.nuevas,
                lecturas_invalidas: b.invalidas, sin_datos_recientes: b.sinDatosRecientes,
                errores_consulta: b.errores, latencia_ms: b.latencias,
                latencia_p50_ms: self.percentile(b.latencias, 50),
                latencia_p95_ms: self.percentile(b.latencias, 95),
                consulta_ms: b.consultas, consulta_p95_ms: self.percentile(b.consultas, 95),
                desfase_reloj_ms: self.clockSynced ? Math.round(self.clockOffset) : null,
                rtt_reloj_ms: self.clockRtt, zona_horaria: tz,
                utc_offset_min: -new Date().getTimezoneOffset(),
                inicio_periodo: new Date(inicio), fin_periodo_cliente: new Date(fin),
                fecha_registro: firebase.firestore.FieldValue.serverTimestamp()
            });
        });

        this.metrics = {};
        this.metricsStart = null;
        return batch.commit().then(function() { return ids.length; });
    },

    startMetrics(pagina) {
        var self = this;
        var flush = function() {
            self.flushMetrics(pagina).catch(function(err) { console.error('Error métricas:', err); });
        };
        setInterval(flush, this.METRICS_FLUSH_MS);
        document.addEventListener('visibilitychange', function() {
            if (document.visibilityState === 'hidden') flush();
        });
    },

    formatAge(ms) {
        var s = Math.round(Math.abs(ms) / 1000);
        if (s < 60)    return s + ' s';
        if (s < 3600)  return Math.round(s / 60) + ' min';
        if (s < 86400) return Math.round(s / 3600) + ' h';
        return Math.round(s / 86400) + ' días';
    },

    // --- Estimación de carga ---
    BATTERY_TYPES: {
        'Litio-ion':    { eficiencia: 0.90, cvDesde: 80, cvFactor: 2.0, degradacion: 0.03 },
        'LiFePO4':      { eficiencia: 0.92, cvDesde: 90, cvFactor: 2.0, degradacion: 0.015 },
        'Plomo-ácido':  { eficiencia: 0.80, cvDesde: 70, cvFactor: 2.5, degradacion: 0.08 }
    },
    VEHICLE_DEFAULTS: {
        'Motocicleta':     { capacidad_kwh: 2.0, cargador_kw: 0.8 },
        'Patín eléctrico': { capacidad_kwh: 0.5, cargador_kw: 0.1 }
    },
    MODEL_CATALOG: {
        'NIU NQi GT': 2.1, 'Super Soco TC': 1.56,
        'Xiaomi Pro 2': 0.474, 'Segway Ninebot Max G30': 0.551
    },

    vehicleCapacity(v) {
        if (v.capacidad_bateria > 0) return v.capacidad_bateria;
        if (v.voltaje > 0 && v.amperaje_hora > 0) return v.voltaje * v.amperaje_hora / 1000;
        return null;
    },

    estimateCharge(v, currentPct, targetPct, stationKw) {
        var defaults  = this.VEHICLE_DEFAULTS[v.tipo] || this.VEHICLE_DEFAULTS['Motocicleta'];
        var supuestos = [];
        var quimica = this.BATTERY_TYPES[v.tipo_bateria];
        if (!quimica) { quimica = this.BATTERY_TYPES['Litio-ion']; supuestos.push('batería de litio-ion'); }

        var capacidad = this.vehicleCapacity(v);
        if (!capacidad) {
            capacidad = defaults.capacidad_kwh;
            supuestos.push('capacidad de ' + capacidad + ' kWh (típica de ' + (v.tipo || 'motocicleta').toLowerCase() + ')');
        }

        var salud = 1;
        if (this.hasValue(v.antiguedad_anios)) {
            salud = Math.max(0.6, 1 - quimica.degradacion * v.antiguedad_anios);
        } else { supuestos.push('batería nueva'); }

        var cargador = v.cargador_kw;
        if (!(cargador > 0)) { cargador = defaults.cargador_kw; supuestos.push('cargador de ' + cargador + ' kW'); }
        var potencia = Math.min(stationKw || cargador, cargador);

        var util   = capacidad * salud;
        var desde  = Math.min(currentPct, targetPct);
        var corte  = Math.max(desde, Math.min(targetPct, quimica.cvDesde));
        var kwhCC  = util * (corte - desde) / 100;
        var kwhCV  = util * (targetPct - corte) / 100;
        var horas  = (kwhCC + kwhCV * quimica.cvFactor) / (potencia * quimica.eficiencia);

        var conocidos = 4 - supuestos.length;
        return {
            horas: Math.round(horas * 10) / 10, kwhBateria: kwhCC + kwhCV,
            kwhRed: (kwhCC + kwhCV) / quimica.eficiencia, potencia: potencia,
            capacidadUtil: util, supuestos: supuestos,
            precision: conocidos >= 4 ? 'alta' : conocidos >= 2 ? 'media' : 'baja'
        };
    },

    missingDetails(v) {
        var faltan = [];
        if (!v.marca) faltan.push('marca/modelo');
        if (!this.vehicleCapacity(v)) faltan.push('capacidad');
        if (!(v.cargador_kw > 0)) faltan.push('potencia del cargador');
        if (!this.hasValue(v.antiguedad_anios)) faltan.push('antigüedad');
        return faltan;
    },

    hasValue(x) { return x !== undefined && x !== null && x !== '' && !isNaN(x); },
    escapeHtml(s) {
        var map = { '&': 'amp', '<': 'lt', '>': 'gt', '"': 'quot', "'": '#39' };
        return String(s === undefined || s === null ? '' : s).replace(/[&<>"']/g, function(c) {
            return '&' + map[c] + ';';
        });
    },
    calculateChargeTime(capacity, currentPct, targetPct, power) {
        power = power || 1.5;
        const kwh = capacity * (targetPct - currentPct) / 100;
        return Math.round(kwh / power * 10) / 10;
    },
    formatDate(d) {
        return new Date(d + 'T12:00:00').toLocaleDateString('es-MX', { day: 'numeric', month: 'short', year: 'numeric' });
    },
    getParam(name) {
        return new URLSearchParams(window.location.search).get(name);
    }
};