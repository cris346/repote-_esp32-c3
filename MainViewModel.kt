package com.niapp.blutoo_esp.ui.viewmodel

import android.app.Application
import androidx.compose.runtime.State
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.lifecycle.AndroidViewModel
import com.niapp.blutoo_esp.ble.BleManager
import com.niapp.blutoo_esp.utils.Constants
import com.niapp.blutoo_esp.utils.NotificationHelper

/**
 * Estado conocido del PIN del módulo, tal como lo reporta el ESP32 en su trama `STATUS`.
 *
 * - [UNKNOWN]: aún no se recibió la respuesta inicial del módulo tras conectar.
 * - [PIN_SET]: el módulo ya tiene un PIN guardado en su memoria (NVS) — todo comando exige PIN.
 * - [PIN_NOT_SET]: el módulo está libre, sin PIN configurado.
 */
enum class PinState {
    UNKNOWN,        // Esperando respuesta inicial del ESP32
    PIN_SET,        // El módulo ya tiene PIN en su memoria
    PIN_NOT_SET     // El módulo está libre (sin PIN configurado)
}

/**
 * ViewModel principal de la app: envuelve un [BleManager] y expone estado observable de
 * Compose para la conexión BLE, el estado del GPS, el estado del PIN y los logs de sesión.
 *
 * También implementa la lógica de los tres escenarios de PIN documentados en
 * `docs/PROTOCOLO_BLE.md`:
 * 1. Sin PIN → se asigna uno ([setPin]).
 * 2. Sin PIN → el usuario decide no configurar uno ([denegarConfiguracionPin]).
 * 3. PIN ya configurado → cada comando debe adjuntarlo (ver [variableTemporalPin]).
 *
 * @param application contexto de aplicación, requerido por [AndroidViewModel] y usado para
 *   mostrar notificaciones locales (p. ej. pérdida de GPS).
 */
class MainViewModel(application: Application) : AndroidViewModel(application) {

    private val bleManager = BleManager(application)

    private val _connectionState = mutableStateOf(BleManager.BleConnectionState.DISCONNECTED)
    val connectionState: State<BleManager.BleConnectionState> = _connectionState

    private val _isReady = mutableStateOf(false)
    val isReady: State<Boolean> = _isReady

    private val _gpsVisible = mutableStateOf(false)
    val gpsVisible: State<Boolean> = _gpsVisible

    private val _pinState = mutableStateOf(PinState.UNKNOWN)
    val pinState: State<PinState> = _pinState

    // ── VARIABLE TEMPORAL DE MEMORIA (Escenarios 1, 2 y 3) ──
    /**
     * Flag en memoria (nunca persistido en disco) que indica si el próximo comando enviado
     * debe pedirle el PIN al usuario antes de enviarse. Se recalcula en cada conexión BLE a
     * partir de la trama `STATUS` del módulo y se resetea a `false` al desconectar.
     */
    private val _variableTemporalPin = mutableStateOf(false)
    val variableTemporalPin: State<Boolean> = _variableTemporalPin

    private val _authError = mutableStateOf<String?>(null)
    val authError: State<String?> = _authError

    val logs = mutableStateListOf<String>()

    init {
        bleManager.onConnectionStateChanged = { state ->
            _connectionState.value = state
            _isReady.value = (state == BleManager.BleConnectionState.READY ||
                    state == BleManager.BleConnectionState.CONNECTED)

            // Al desconectarse el Bluetooth, se limpia la memoria temporal para la próxima sesión
            if (state == BleManager.BleConnectionState.DISCONNECTED) {
                _pinState.value = PinState.UNKNOWN
                _gpsVisible.value = false
                _variableTemporalPin.value = false
            }
        }

        bleManager.onMessageLogged = { message ->
            logs.add(message)
            if (logs.size > 60) logs.removeAt(0)
        }

        bleManager.onNotificationReceived = { msg ->
            parseNotification(msg)
        }
    }

    /**
     * Interpreta una trama cruda recibida por notificación BLE del módulo y actualiza el
     * estado observable correspondiente (conexión de GPS, estado de PIN, errores de auth).
     *
     * Formatos reconocidos: ver la tabla de eventos en `docs/PROTOCOLO_BLE.md`
     * (`STATUS:...`, `GPS_CONNECTED`, `OK:*`, `ERR:*`, etc.). Cualquier trama no reconocida
     * se ignora silenciosamente (no lanza excepción).
     *
     * @param msg payload de texto UTF-8 recibido por [BleManager.onNotificationReceived].
     */
    private fun parseNotification(msg: String) {
        when {
            // Analiza la trama STATUS que manda el ESP32 al conectarse (ej: pin=1 o pin=0)
            msg.startsWith("STATUS:") -> {
                val map = msg.removePrefix("STATUS:")
                    .split(",")
                    .associate {
                        val kv = it.split("=")
                        kv.getOrElse(0) { "" } to kv.getOrElse(1) { "" }
                    }
                _gpsVisible.value = (map["gps"] == "CONN")

                val tienePin = (map["pin"] == "1")
                _pinState.value = if (tienePin) PinState.PIN_SET else PinState.PIN_NOT_SET

                // ── ESCENARIO 3 ──
                // Si el módulo reporta pin=1, activamos la variable temporal automáticamente
                _variableTemporalPin.value = tienePin
            }

            msg == "GPS_CONNECTED" -> _gpsVisible.value = true
            msg == "GPS_WATCHDOG_TIMEOUT" || msg == "GPS_DISCONNECTED" -> {
                _gpsVisible.value = false
                NotificationHelper.showGpsLostNotification(getApplication())
            }

            msg == "OK:UNLOCKED" || msg == "OK:LOCKED" -> _authError.value = null

            // Confirmación física desde el módulo
            msg == "OK:PIN_SET" -> {
                _pinState.value = PinState.PIN_SET
                _variableTemporalPin.value = true
                _authError.value = null
            }

            msg == "OK:PIN_REMOVED" -> {
                _pinState.value = PinState.PIN_NOT_SET
                _variableTemporalPin.value = false
            }

            msg == "OK:GPS_FORGOTTEN" -> _gpsVisible.value = false

            msg == "ERR:AUTH" -> _authError.value = "PIN incorrecto o no adjuntado"
            msg == "ERR:FORMAT" || msg == "ERR:PIN_LENGTH" -> _authError.value = "Formato o longitud inválida"
        }
    }

    /**
     * Limpia los logs de la sesión anterior y dispara un nuevo ciclo de escaneo + conexión BLE.
     * Resetea [pinState] a [PinState.UNKNOWN] y [variableTemporalPin] a `false` hasta que
     * llegue la próxima trama `STATUS` del módulo.
     */
    fun startScanAndConnect() {
        logs.clear()
        _pinState.value = PinState.UNKNOWN
        _variableTemporalPin.value = false
        bleManager.startScan()
    }

    // ── ESCENARIO 2 ──
    // Si el usuario elige "No, usar sin PIN", la variable temporal se fuerza en false
    /**
     * Aplica el Escenario 2: el usuario, al ser preguntado si desea configurar un PIN,
     * decide no hacerlo. Fuerza [variableTemporalPin] a `false` y [pinState] a
     * [PinState.PIN_NOT_SET], de forma que los siguientes comandos se envíen sin PIN.
     */
    fun denegarConfiguracionPin() {
        _variableTemporalPin.value = false
        _pinState.value = PinState.PIN_NOT_SET
    }

    /** Solicita al módulo su estado actual (`GET_STATUS`); la respuesta llega vía [parseNotification]. */
    fun getStatus() = bleManager.sendCommand(Constants.CMD_GET_STATUS)

    // ── ESCENARIO 1: ASIGNACIÓN DE PIN ──
    /**
     * Aplica el Escenario 1: configura un PIN nuevo en el módulo (`SET_PIN:<pin>`).
     *
     * Actualiza [pinState] y [variableTemporalPin] de forma **optimista** (antes de que
     * llegue la confirmación BLE `OK:PIN_SET`), para que la UI reaccione sin el retraso
     * típico del enlace Bluetooth. Si el módulo rechaza el PIN (`ERR:AUTH`), la UI debe
     * corregir el estado al recibir esa notificación.
     *
     * @param newPin PIN numérico de 4 a 16 dígitos a guardar en el módulo.
     */
    fun setPin(newPin: String) {
        // 1. Enviamos el nuevo PIN al almacenamiento del ESP32
        bleManager.sendCommand("SET_PIN:$newPin")

        // 2. ACTUALIZACIÓN INMEDIATA (Solución al error del video):
        // Activamos la variable temporal en RAM al instante sin esperar el retraso del Bluetooth
        _pinState.value = PinState.PIN_SET
        _variableTemporalPin.value = true
    }

    // ── ENVÍO DE COMANDOS OPERATIVOS ──
    // Si la función recibe un PIN, lo adjunta automáticamente (ej: UNLOCK:1234)
    /**
     * Envía `UNLOCK` (activa bypass — arranque siempre permitido).
     * @param pin PIN del módulo si [variableTemporalPin] es `true`; `null` en caso contrario.
     */
    fun unlockCar(pin: String? = null) = bleManager.sendCommand(Constants.CMD_UNLOCK, pin)

    /**
     * Envía `LOCK` (desactiva bypass — el relay vuelve a depender del enlace con el GPS).
     * @param pin PIN del módulo si [variableTemporalPin] es `true`; `null` en caso contrario.
     */
    fun lockCar(pin: String? = null) = bleManager.sendCommand(Constants.CMD_LOCK, pin)

    /**
     * Envía `FORGET_GPS` (desvincula el GPS actual y reabre la ventana de gracia para uno nuevo).
     * @param pin PIN del módulo si [variableTemporalPin] es `true`; `null` en caso contrario.
     */
    fun forgetGps(pin: String? = null) = bleManager.sendCommand(Constants.CMD_FORGET_GPS, pin)

    /** Limpia cualquier mensaje de error de autenticación mostrado en la UI. */
    fun clearAuthError() { _authError.value = null }
}