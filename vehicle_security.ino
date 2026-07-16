// ==============================================================================
//  ESP32-C3 VEHICLE SECURITY - FIRMWARE DEFINITIVO (NimBLE-Arduino 2.x)
//  Soporte total para Escenarios 1, 2 y 3 (App Móvil + GPS Teltonika)
//  ✅ ACTUALIZACIÓN: Watchdog por Hardware (WDT) ELIMINADO.
//  ✅ ACTUALIZACIÓN: Sistema Anti-Fuerza Bruta blindado contra desbordamientos.
// ==============================================================================

#include <NimBLEDevice.h>
#include <Preferences.h>

// ─── PINES DE HARDWARE ────────────────────────────────────────────────────────
#define RELAY_PIN         8
#define LED_PIN           5

#define RELAY_ACTIVE_HIGH false // Cambia a 'true' si tu módulo relé se activa con HIGH
#define RELAY_ON          (RELAY_ACTIVE_HIGH ? HIGH : LOW)
#define RELAY_OFF         (RELAY_ACTIVE_HIGH ? LOW  : HIGH)

// ─── TIEMPOS DE TOLERANCIA / GRACIA ───────────────────────────────────────────
#define TIEMPO_TOLERANCIA_BLE  60000UL  // 1 minuto tras desconexión del GPS antes de cortar
#define GRACE_BOOT_MS         180000UL  // 3 minutos de gracia al encender el auto para que el GPS conecte
#define GRACE_LOCK_MS           5000UL  // 5 s de gracia al activar LOCK desde la App

// ─── UUIDs BLE (Idénticos a tu App Android y Teltonika Configurator) ──────────
#define SERVICE_UUID    "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define CHAR_GPS_UUID   "beb5483e-36e1-4688-b7f5-ea07361b26a9" // GPS escribe aquí
#define CHAR_APP_UUID   "beb5483e-36e1-4688-b7f5-ea07361b26a8" // App escribe aquí
#define CHAR_NOTIF_UUID "beb5483e-36e1-4688-b7f5-ea07361b26ab" // ESP32 notifica a la App

#define DEFAULT_BLE_NAME "ESP32_Sec"
#define MAX_NAME_LEN     20

// ─── VARIABLES GLOBALES Y DE MEMORIA ──────────────────────────────────────────
Preferences prefs;

NimBLEServer* pServer     = nullptr;
NimBLECharacteristic* pCharGps   = nullptr;
NimBLECharacteristic* pCharApp   = nullptr;
NimBLECharacteristic* pCharNotif = nullptr;

// Estado de sincronización en RAM (Evita lecturas continuas a Flash)
bool        hasPin    = false;
std::string storedPin = "";

// Estado operativo del vehículo
volatile bool          bypassActive  = false;
volatile bool          gpsCutActive  = false;
volatile bool          gpsConnected  = false;   // Enlace BLE del GPS activo ahora mismo
volatile unsigned long lastPingTime  = 0;       // Solo informativo (telemetría / STATUS)
uint16_t               gpsConnHandle = 0xFFFF;

// Cronómetro de tolerancia tras desvinculación del GPS
volatile bool          desvinculacionPendiente = false;
unsigned long          tiempoDesvinculacion     = 0;

// VARIABLES ANTI-FUERZA BRUTA BLINDADAS (PUNTO 2)
int intentosFallidos = 0;
unsigned long tiempoBloqueoAuth = 0;
unsigned long ultimoIntentoFallido = 0;
const unsigned long DURACION_BLOQUEO_MS   = 30000UL;  // 30 segundos de castigo tras 3 errores
const unsigned long VENTANA_OLVIDO_ERR_MS = 900000UL; // 15 minutos para perdonar errores viejos

// Ventana de gracia genérica (boot / LOCK / FORGET_GPS)
unsigned long          graceStart   = 0;
unsigned long          gracePeriod  = GRACE_BOOT_MS;

// Cola asíncrona de notificaciones BLE
volatile bool pendingNotif = false;
char          notifBuf[160];

// ─── FUNCIONES AUXILIARES (HELPERS) ───────────────────────────────────────────

/**
 * @brief Encola un mensaje para ser enviado a la App por notificación BLE.
 *
 * No transmite de inmediato: guarda el mensaje en el buffer global @ref notifBuf y marca
 * @ref pendingNotif como true. El envío real ocurre en la siguiente llamada a flushNotif()
 * dentro de loop(). Esto evita bloquear las callbacks de escritura BLE con operaciones de
 * notificación.
 *
 * @param msg Cadena C terminada en nulo con el mensaje a enviar (máx. 159 caracteres útiles,
 *            se trunca de forma segura si es más largo).
 */
void enqueueNotif(const char* msg) {
    strncpy(notifBuf, msg, sizeof(notifBuf) - 1);
    notifBuf[sizeof(notifBuf) - 1] = '\0';
    pendingNotif = true;
}

/**
 * @brief Envía por BLE el mensaje pendiente encolado por enqueueNotif(), si existe.
 *
 * Debe llamarse en cada iteración de loop(). No hace nada si no hay ninguna app conectada
 * (pServer->getConnectedCount() == 0) o si no hay mensaje pendiente; en ese caso simplemente
 * descarta el flag sin reintentar.
 */
void flushNotif() {
    if (pendingNotif && pCharNotif && pServer && pServer->getConnectedCount() > 0) {
        pendingNotif = false;
        pCharNotif->notify((uint8_t*)notifBuf, strlen(notifBuf));
        Serial.printf(">> [NOTIF APP] %s\n", notifBuf);
    } else if (pendingNotif) {
        pendingNotif = false;
    }
}

// Construye la trama de estado para la App (PIN al principio para evitar cortes por límite de 20 bytes)
/**
 * @brief Construye la trama de estado (`STATUS:...`) que se envía a la App al conectar
 *        o en respuesta a `GET_STATUS`.
 *
 * El PIN se reporta al principio de la trama a propósito (ver comentario original: evita
 * que se pierda información relevante si la trama se corta por el límite de 20 bytes de
 * un solo paquete BLE en dispositivos que no negociaron MTU ampliado).
 *
 * @param buf Buffer de salida donde se escribe la trama (formato printf-style), debe tener
 *            capacidad suficiente (se usa con `len = sizeof(buf)` por el llamador).
 * @param len Tamaño en bytes de @p buf.
 *
 * Formato de salida: `STATUS:pin=<0|1>,relay=<ON|OFF>,bypass=<0|1>,gps=<CONN|DISC>,cut=<0|1>,ping=<n>s,tol=<n>s`
 */
void buildStatus(char* buf, size_t len) {
    bool relayOn = (digitalRead(RELAY_PIN) == RELAY_ON);
    unsigned long sincePin = (lastPingTime > 0) ? (millis() - lastPingTime) / 1000 : 9999UL;
    unsigned long tolRestante = desvinculacionPendiente
        ? (TIEMPO_TOLERANCIA_BLE - (millis() - tiempoDesvinculacion)) / 1000
        : 0UL;

    snprintf(buf, len,
        "STATUS:pin=%d,relay=%s,bypass=%d,gps=%s,cut=%d,ping=%lus,tol=%lus",
        hasPin       ? 1      : 0,
        relayOn      ? "ON"   : "OFF",
        (int)bypassActive,
        gpsConnected ? "CONN" : "DISC",
        (int)gpsCutActive,
        sincePin,
        tolRestante
    );
}

// Guarda o actualiza el PIN con protección contra sobreescritura accidental
/**
 * @brief Guarda o rota el PIN del modulo en Flash (NVS) y en RAM.
 *
 * Si el modulo ya tiene un PIN configurado (hasPin == true), exige que
 * pinActualAutorizado coincida con el PIN vigente antes de sobreescribirlo, lo
 * que evita que un tercero rote el PIN sin conocer el actual.
 *
 * @param nuevoPin Nuevo PIN a guardar. Debe tener entre 4 y 16 caracteres.
 * @param pinActualAutorizado PIN vigente, requerido solo si ya existe un PIN
 *        configurado. Cadena vacia por defecto (valido cuando hasPin == false).
 * @return true si el PIN se guardo correctamente; false si la autorizacion
 *         fallo o la longitud es invalida (en ambos casos no se modifica el estado).
 */
bool guardarNuevoPin(const std::string& nuevoPin, const std::string& pinActualAutorizado = "") {
    if (hasPin && pinActualAutorizado != storedPin) {
        Serial.println("[MEMORIA] 🚫 ALERTA: Intento de sobreescritura bloqueado por seguridad interna.");
        return false;
    }
    if (nuevoPin.length() < 4 || nuevoPin.length() > 16) {
        Serial.println("[MEMORIA] 🚫 Error: Longitud de PIN inválida.");
        return false;
    }
    prefs.putString("pin", nuevoPin.c_str());
    storedPin = nuevoPin;
    hasPin    = true;
    Serial.printf("[MEMORIA] 🔑 Nuevo PIN guardado en Flash y RAM: %s\n", storedPin.c_str());
    return true;
}

// Borra el PIN sincronizando RAM y Flash
/**
 * @brief Elimina el PIN configurado, sincronizando Flash (NVS) y RAM.
 *
 * Tras esta llamada, hasPin es false y el modulo acepta comandos sin PIN
 * adjunto (Escenario 2 documentado en docs/PROTOCOLO_BLE.md).
 */
void borrarPinMemoria() {
    prefs.remove("pin");
    storedPin = "";
    hasPin    = false;
    Serial.println("[MEMORIA] 🔓 PIN eliminado. El módulo está libre.");
}

// ─── VALIDADOR UNIVERSAL DE COMANDOS CON ANTI-FUERZA BRUTA BLINDADO ───────────
/**
 * @brief Validador universal de comandos entrantes (App o GPS) con proteccion
 *        anti-fuerza-bruta.
 *
 * Reglas aplicadas en orden:
 * 1. Si hay un bloqueo activo (3 fallos consecutivos), rechaza todo hasta que
 *    expire DURACION_BLOQUEO_MS (30 s).
 * 2. Si pasaron mas de VENTANA_OLVIDO_ERR_MS (15 min) desde el ultimo fallo,
 *    perdona los intentos previos.
 * 3. Si el modulo no tiene PIN configurado (hasPin == false), acepta el
 *    comando tal cual (recorta el PIN si viniera adjunto, pero no lo exige).
 * 4. Si el modulo tiene PIN, exige que rawCommand traiga "COMANDO:PIN" y que
 *    el PIN coincida con storedPin; en caso contrario cuenta como intento
 *    fallido (y puede activar el bloqueo de 30 s al tercer fallo).
 *
 * @param rawCommand Payload crudo recibido por BLE, p. ej. "UNLOCK:1234" o "UNLOCK".
 * @param[out] comandoLimpio Recibe el nombre del comando sin el PIN adjunto
 *        (p. ej. "UNLOCK"), solo si la validacion fue exitosa.
 * @param isApp true si el comando proviene del canal de la App (habilita el
 *        envio de notificaciones ERR:AUTH / ERR:LOCKED_OUT); false si proviene
 *        del canal del GPS (no notifica, solo registra en el log serie).
 * @return true si el comando es valido y debe ejecutarse; false si debe
 *         descartarse sin efecto.
 */
bool validarPin(const std::string& rawCommand, std::string& comandoLimpio, bool isApp) {
    unsigned long now = millis();

    // 1. Verificar si está activo el bloqueo (Inmune a desbordamiento de millis)
    if (tiempoBloqueoAuth > 0) {
        if ((now - tiempoBloqueoAuth) < DURACION_BLOQUEO_MS) {
            Serial.println("[SEGURIDAD] 🚨 Módulo bloqueado temporalmente por ataques.");
            if (isApp) enqueueNotif("ERR:LOCKED_OUT");
            return false;
        } else {
            tiempoBloqueoAuth = 0; // Castigo expirado
            Serial.println("[SEGURIDAD] 🔓 Castigo expirado. Autenticación habilitada.");
        }
    }

    // 2. Si pasaron más de 15 minutos desde el último error, perdonamos fallos previos
    if (intentosFallidos > 0 && (now - ultimoIntentoFallido) > VENTANA_OLVIDO_ERR_MS) {
        intentosFallidos = 0;
        Serial.println("[SEGURIDAD] 🕒 Contador de intentos fallidos reseteado por inactividad.");
    }

    size_t colonIndex = rawCommand.find(':');

    // Módulo sin PIN configurado
    if (!hasPin) {
        if (colonIndex != std::string::npos) {
            comandoLimpio = rawCommand.substr(0, colonIndex);
        } else {
            comandoLimpio = rawCommand;
        }
        return true;
    }

    // Módulo con PIN configurado
    if (colonIndex == std::string::npos) {
        Serial.printf("[%s] 🚫 Rechazado: El módulo tiene PIN pero el comando '%s' no lo adjuntó.\n",
                      isApp ? "APP" : "GPS", rawCommand.c_str());
        if (isApp) enqueueNotif("ERR:AUTH");
        return false;
    }

    comandoLimpio = rawCommand.substr(0, colonIndex);
    std::string pinRecibido = rawCommand.substr(colonIndex + 1);

    if (pinRecibido == storedPin) {
        intentosFallidos = 0; // PIN Correcto, limpiamos el historial de errores
        return true;
    } else {
        intentosFallidos++;
        ultimoIntentoFallido = now; // Guardamos la marca de tiempo de este error
        Serial.printf("[%s] 🚫 PIN incorrecto. Intento fallido %d de 3.\n", isApp ? "APP" : "GPS", intentosFallidos);
        
        if (intentosFallidos >= 3) {
            tiempoBloqueoAuth = now; // Guardamos el momento exacto del bloqueo
            Serial.println("[SEGURIDAD] 🚨 Bloqueando autenticación por 30 segundos.");
            if (isApp) enqueueNotif("ERR:LOCKED_OUT");
        } else {
            if (isApp) enqueueNotif("ERR:AUTH");
        }
        return false;
    }
}

/**
 * @brief Aplica un nuevo nombre de anuncio BLE y reinicia el ESP32 para que
 *        surta efecto.
 *
 * @param name Nuevo nombre a anunciar (debe cumplir MAX_NAME_LEN, validado por
 *        el llamador antes de invocar esta funcion).
 * @note Esta funcion no retorna de forma normal: llama a ESP.restart() luego
 *       de notificar OK:NAME_SET, por lo que el resto del loop() no se ejecuta
 *       tras esta llamada.
 */
void applyBleName(const char* name) {
    Serial.printf("[BLE] Aplicando nuevo nombre '%s' — reiniciando...\n", name);
    enqueueNotif("OK:NAME_SET");
    delay(300);
    ESP.restart();
}

// Vincula (o revincula) al GPS y cancela cualquier tolerancia pendiente
/**
 * @brief Vincula (o revincula) el GPS y cancela cualquier tolerancia de
 *        desconexion pendiente.
 *
 * Si habia una desconexion pendiente (desvinculacionPendiente == true), la
 * cancela y notifica GPS_RESTORED. Si es una vinculacion nueva (el GPS no
 * estaba conectado), notifica GPS_CONNECTED. En ambos casos actualiza
 * gpsConnected y gpsConnHandle.
 *
 * @param handle Handle de conexion BLE (NimBLEConnInfo::getConnHandle()) del
 *        cliente que acaba de escribir en el canal del GPS.
 */
void vincularGps(uint16_t handle) {
    if (desvinculacionPendiente) {
        desvinculacionPendiente = false;
        Serial.println("[GPS] 🟢 ¡GPS reconectado a tiempo! Tolerancia cancelada. Motor a salvo.");
        enqueueNotif("GPS_RESTORED");
    } else if (!gpsConnected) {
        Serial.printf("[GPS] ✅ FMC920 vinculado correctamente (Handle: 0x%04X)\n", handle);
        enqueueNotif("GPS_CONNECTED");
    }
    gpsConnected  = true;
    gpsConnHandle = handle;
}

// ─── CALLBACKS BLE: CONEXIONES ────────────────────────────────────────────────
/**
 * @class ServerCallbacks
 * @brief Callbacks de ciclo de vida de conexion BLE (conectar/desconectar de
 *        cualquier cliente: App o GPS).
 *
 * Relanza el anuncio BLE tras cada evento (para permitir multiples clientes
 * secuenciales) y, si el cliente que se desconecto era el GPS vinculado,
 * arranca la ventana de tolerancia de 60 s (TIEMPO_TOLERANCIA_BLE) antes de
 * inmovilizar el vehiculo.
 */
class ServerCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer*, NimBLEConnInfo& info) override {
        Serial.printf("[BLE] ✅ Dispositivo conectado (Handle: 0x%04X)\n", info.getConnHandle());
        NimBLEDevice::getAdvertising()->start();
    }

    void onDisconnect(NimBLEServer*, NimBLEConnInfo& info, int reason) override {
        uint16_t handle = info.getConnHandle();
        Serial.printf("[BLE] 📴 Desconectado (Handle: 0x%04X, Razón: %d)\n", handle, reason);

        // Si quien se desconectó fue el GPS vinculado, iniciamos la tolerancia de 1 minuto
        if (handle == gpsConnHandle && gpsConnected) {
            Serial.println("[GPS] ⚠️ GPS desconectado — iniciando tolerancia de 1 minuto antes de cortar...");
            gpsConnected            = false;
            gpsConnHandle           = 0xFFFF;
            desvinculacionPendiente = true;
            tiempoDesvinculacion    = millis();
            enqueueNotif("GPS_DISCONNECTED");
        }
        NimBLEDevice::getAdvertising()->start();
    }
};

// ─── CALLBACKS BLE: NOTIFICACIONES (APP SE SUSCRIBE) ──────────────────────────
/**
 * @class NotifCallbacks
 * @brief Callback de suscripcion a la caracteristica de notificaciones.
 *
 * Al suscribirse la App (subValue != 0), envia inmediatamente una trama
 * STATUS con el estado actual del modulo, evitando que la App tenga que
 * esperar al primer GET_STATUS manual.
 */
class NotifCallbacks : public NimBLECharacteristicCallbacks {
    void onSubscribe(NimBLECharacteristic* pChar, NimBLEConnInfo& info, uint16_t subValue) override {
        if (subValue != 0) {
            Serial.println("[BLE] 🔔 App suscrita a notificaciones.");
            char buf[160];
            buildStatus(buf, sizeof(buf));
            enqueueNotif(buf);
        } else {
            Serial.println("[BLE] App canceló la suscripción.");
        }
    }
};

// ─── CALLBACKS BLE: COMANDOS DEL GPS (FMC920) ─────────────────────────────────
/**
 * @class GpsWriteCallbacks
 * @brief Maneja los comandos escritos por el GPS Teltonika en CHAR_GPS_UUID.
 *
 * Comandos soportados: `SET_PIN:<pin>` (solo si aun no hay PIN), `PING`
 * (heartbeat, exento de PIN), `CUT` y `RESTORE` (requieren PIN si hasPin es
 * true). Cualquier escritura en este canal vincula automaticamente al GPS
 * (ver vincularGps()) si no lo estaba ya.
 */
class GpsWriteCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo& info) override {
        std::string val = chr->getValue();
        if (val.empty()) return;

        uint16_t handle = info.getConnHandle();

        // 🛡️ RECONEXIÓN: Si el GPS escribe algo, lo registramos y cancelamos el cronómetro
        if (!gpsConnected || gpsConnHandle != handle) {
            vincularGps(handle);
        }

        // Asignación de PIN inicial desde el GPS
        if (!hasPin && val.rfind("SET_PIN:", 0) == 0) {
            std::string nuevoPin = val.substr(8);
            if (guardarNuevoPin(nuevoPin)) {
                Serial.println("[GPS] 🔑 PIN configurado exitosamente desde el GPS.");
            }
            return;
        }

        // 🛡️ EXENCIÓN DE LATIDO: El PING pasa directo sin pedir PIN
        if (val == "PING" || val.rfind("PING:", 0) == 0) {
            lastPingTime = millis();
            static unsigned long lastPingLog = 0;
            if (millis() - lastPingLog > 60000) {
                lastPingLog = millis();
                Serial.println("[GPS] 💓 Heartbeat activo.");
            }
            return;
        }

        // Validación de PIN para comandos SMS de Control (CUT, RESTORE)
        std::string comandoLimpio = "";
        if (!validarPin(val, comandoLimpio, false)) {
            return;
        }

        // Ejecución de comandos del GPS
        if (comandoLimpio == "CUT") {
            gpsCutActive = true;
            lastPingTime = millis();
            digitalWrite(RELAY_PIN, RELAY_OFF);
            Serial.println("[GPS] 🚫 Comando CUT ejecutado — RELAY OFF");
            enqueueNotif("GPS_CUT");

        } else if (comandoLimpio == "RESTORE") {
            gpsCutActive = false;
            lastPingTime = millis();
            Serial.println("[GPS] ✅ Comando RESTORE ejecutado — Relay habilitado");
            enqueueNotif("GPS_RESTORED");

        } else {
            Serial.printf("[GPS] ⚠️ Comando desconocido: %s\n", comandoLimpio.c_str());
        }
    }
};

// ─── CALLBACKS BLE: COMANDOS DE LA APP MÓVIL ──────────────────────────────────
/**
 * @class AppWriteCallbacks
 * @brief Maneja los comandos escritos por la App movil en CHAR_APP_UUID.
 *
 * Comandos soportados: `GET_STATUS`, `SET_PIN:<nuevo>[:<actual>]`,
 * `REMOVE_PIN:<actual>`, `SET_NAME:<nombre>[:<pin>]`, y los comandos
 * operativos autenticados `UNLOCK`, `LOCK`, `FORGET_GPS` (validados por
 * validarPin()). Ver docs/PROTOCOLO_BLE.md para el detalle de cada uno.
 */
class AppWriteCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo&) override {
        std::string val = chr->getValue();
        if (val.empty()) return;
        Serial.printf("[APP] Comando recibido: %s\n", val.c_str());

        if (val == "GET_STATUS") {
            char buf[160];
            buildStatus(buf, sizeof(buf));
            enqueueNotif(buf);
            return;
        }

        if (val.rfind("SET_PIN:", 0) == 0) {
            std::string payload = val.substr(8);
            std::string newPin, curPin;
            size_t sep = payload.find(':');
            if (sep != std::string::npos) {
                newPin = payload.substr(0, sep);
                curPin = payload.substr(sep + 1);
            } else {
                newPin = payload;
                curPin = "";
            }
            if (guardarNuevoPin(newPin, curPin)) {
                enqueueNotif("OK:PIN_SET");
            } else {
                enqueueNotif("ERR:AUTH");
            }
            return;
        }

        if (val.rfind("REMOVE_PIN:", 0) == 0) {
            if (!hasPin) { enqueueNotif("OK:NO_PIN"); return; }
            std::string curPin = val.substr(11);
            if (curPin != storedPin) { enqueueNotif("ERR:AUTH"); return; }
            borrarPinMemoria();
            enqueueNotif("OK:PIN_REMOVED");
            return;
        }

        if (val.rfind("SET_NAME:", 0) == 0) {
            std::string payload = val.substr(9);
            std::string newName, curPin;
            size_t sep = payload.find(':');
            if (sep != std::string::npos) {
                newName = payload.substr(0, sep);
                curPin  = payload.substr(sep + 1);
            } else {
                newName = payload;
                curPin  = "";
            }
            if (hasPin && curPin != storedPin) { enqueueNotif("ERR:AUTH"); return; }
            if (newName.empty() || newName.length() > MAX_NAME_LEN) { enqueueNotif("ERR:NAME_LENGTH"); return; }

            prefs.putString("ble_name", newName.c_str());
            enqueueNotif("OK:NAME_SET");
            applyBleName(newName.c_str());
            return;
        }

        std::string comandoLimpio = "";
        if (!validarPin(val, comandoLimpio, true)) {
            return;
        }

        if (comandoLimpio == "UNLOCK") {
            bypassActive = true;
            gpsCutActive = false;
            prefs.putBool("bypass", true);
            digitalWrite(RELAY_PIN, RELAY_ON);
            Serial.println("[APP] 🔓 BYPASS ON — Arranque permitido");
            enqueueNotif("OK:UNLOCKED");
            return;
        }

        if (comandoLimpio == "LOCK") {
            bypassActive = false;
            prefs.putBool("bypass", false);
            graceStart  = millis();
            gracePeriod = GRACE_LOCK_MS;
            Serial.println("[APP] 🔒 LOCK — Relay depende del GPS");
            enqueueNotif("OK:LOCKED");
            return;
        }

        if (comandoLimpio == "FORGET_GPS") {
            if (gpsConnected && gpsConnHandle != 0xFFFF) {
                pServer->disconnect(gpsConnHandle);
            }
            gpsConnected            = false;
            gpsConnHandle           = 0xFFFF;
            lastPingTime            = 0;
            gpsCutActive            = false;
            desvinculacionPendiente = false;
            graceStart              = millis();
            gracePeriod             = GRACE_BOOT_MS;
            Serial.println("[APP] 🔄 GPS olvidado — Listo para vincular nuevo FMC920");
            enqueueNotif("OK:GPS_FORGOTTEN");
            return;
        }

        Serial.printf("[APP] ⚠️ Comando desconocido: %s\n", val.c_str());
        enqueueNotif("ERR:UNKNOWN");
    }
};

// ─── SETUP (INICIALIZACIÓN DEL SISTEMA) ───────────────────────────────────────
void setup() {
    Serial.begin(115200);
    delay(500);

    Serial.println("\n╔═══════════════════════════════════════════════════╗");
    Serial.println("║  ESP32-C3 VEHICLE SECURITY - FIRMWARE DEFINITIVO  ║");
    Serial.println("╚═══════════════════════════════════════════════════╝\n");

    pinMode(RELAY_PIN, OUTPUT);
    pinMode(LED_PIN,   OUTPUT);
    digitalWrite(RELAY_PIN, RELAY_OFF);
    digitalWrite(LED_PIN,   LOW);

    prefs.begin("security", false);

    storedPin = prefs.getString("pin", "").c_str();
    hasPin    = (storedPin.length() > 0);

    bypassActive = prefs.getBool("bypass", false);
    if (bypassActive) {
        digitalWrite(RELAY_PIN, RELAY_ON);
    }

    std::string bleName = prefs.getString("ble_name", DEFAULT_BLE_NAME).c_str();
    if (bleName.empty()) bleName = DEFAULT_BLE_NAME;

    Serial.printf("[BOOT] Nombre BLE : %s\n", bleName.c_str());
    Serial.printf("[BOOT] Estado PIN : %s\n", hasPin ? ("Configurado (" + storedPin + ")").c_str() : "SIN PIN (Libre)");
    Serial.printf("[BOOT] Bypass     : %s\n", bypassActive ? "ON (Arranque directo)" : "OFF (Protegido)");

    graceStart  = millis();
    gracePeriod = GRACE_BOOT_MS;

    NimBLEDevice::init(bleName.c_str());
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);

    pServer = NimBLEDevice::createServer();
    pServer->setCallbacks(new ServerCallbacks());

    NimBLEService* pService = pServer->createService(SERVICE_UUID);

    pCharGps = pService->createCharacteristic(CHAR_GPS_UUID, NIMBLE_PROPERTY::WRITE);
    pCharGps->setCallbacks(new GpsWriteCallbacks());

    pCharApp = pService->createCharacteristic(CHAR_APP_UUID, NIMBLE_PROPERTY::WRITE);
    pCharApp->setCallbacks(new AppWriteCallbacks());

    pCharNotif = pService->createCharacteristic(CHAR_NOTIF_UUID, NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::READ);
    pCharNotif->setCallbacks(new NotifCallbacks());

    pService->start();

    NimBLEAdvertising* pAdv = NimBLEDevice::getAdvertising();
    pAdv->setName(bleName.c_str());
    pAdv->addServiceUUID(SERVICE_UUID);
    pAdv->start();

    Serial.printf("[BLE] ✅ Anunciando como '%s'\n", bleName.c_str());
    Serial.println("\n✅ SISTEMA LISTO Y OPERATIVO\n");
}

// ─── LOOP PRINCIPAL ───────────────────────────────────────────────────────────
void loop() {
    unsigned long now = millis();

    flushNotif();

    // ── 🕒 EVALUACIÓN DEL CRONÓMETRO DE TOLERANCIA (1 MINUTO) ──
    if (desvinculacionPendiente) {
        if (now - tiempoDesvinculacion >= TIEMPO_TOLERANCIA_BLE) {
            desvinculacionPendiente = false;
            Serial.println("[ALERTA CRÍTICA] 🚨 Expiró el minuto de tolerancia sin señal GPS. INMOVILIZANDO VEHÍCULO.");
            enqueueNotif("GPS_WATCHDOG_TIMEOUT");
        } else {
            static unsigned long lastLogGracia = 0;
            if (now - lastLogGracia > 10000) {
                lastLogGracia = now;
                Serial.printf("[TOLERANCIA BLE] ⏳ GPS desconectado. Corte en %lu segundos...\n",
                              (TIEMPO_TOLERANCIA_BLE - (now - tiempoDesvinculacion)) / 1000);
            }
        }
    }

    unsigned long sinceGrace = now - graceStart;
    bool inGrace = (sinceGrace < gracePeriod);

    bool relayOn = false;
    const char* reason = "";

    // ── MÁQUINA DE ESTADOS DEL RELÉ (SIN WDT POR HARDWARE) ──
    if (bypassActive) {
        relayOn = true;
        reason  = "BYPASS MANUAL";
    } else if (gpsCutActive) {
        relayOn = false;
        reason  = "CORTE POR SMS (CUT)";
    } else if (gpsConnected) {
        relayOn = true;
        reason  = "GPS VINCULADO (Enlace BLE OK)";
    } else if (desvinculacionPendiente) {
        relayOn = true;
        reason  = "TOLERANCIA 1 MINUTO (Esperando reconexión GPS)";
    } else if (inGrace) {
        relayOn = true;
        reason  = "GRACIA: ESPERANDO GPS";
    } else {
        relayOn = false;
        reason  = "SIN ENLACE GPS (Inmovilizado)";
    }

    digitalWrite(RELAY_PIN, relayOn ? RELAY_ON : RELAY_OFF);

    // Control del LED indicador
    if (bypassActive) {
        digitalWrite(LED_PIN, HIGH);
    } else if (relayOn) {
        if ((inGrace || desvinculacionPendiente) && !gpsConnected)
             digitalWrite(LED_PIN, (now / 500) % 2); // Parpadeo lento (gracia/tolerancia)
        else digitalWrite(LED_PIN, HIGH);            // Encendido fijo (OK)
    } else {
        digitalWrite(LED_PIN, (now / 80) % 2);       // Parpadeo rápido (Alerta/Corte)
    }

    // Log de consola cada 10 segundos
    static unsigned long lastLog = 0;
    if (now - lastLog > 10000) {
        lastLog = now;
        Serial.println("┌─────────────────────────────────────────────────┐");
        Serial.printf( "│ RELAY: %-4s │ Razón: %s\n", relayOn ? "ON " : "OFF", reason);
        Serial.printf( "│ GPS: %-11s│ Clientes BLE Conectados: %d\n",
                       gpsConnected ? "CONECTADO  " : "DESCONECT  ",
                       pServer->getConnectedCount());
        Serial.printf( "│ Seguridad: %-8s │ Bypass: %-3s │ Corte: %-3s\n",
                       hasPin ? "CON PIN" : "SIN PIN",
                       bypassActive ? "ON" : "OFF",
                       gpsCutActive ? "ON" : "OFF");
        Serial.println("└─────────────────────────────────────────────────┘");
    }

    delay(100);
}