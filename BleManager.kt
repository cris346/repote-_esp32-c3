package com.niapp.blutoo_esp.ble

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanResult
import android.content.Context
import android.os.Build
import android.os.Handler
import android.os.Looper
import com.niapp.blutoo_esp.utils.Constants
import java.util.UUID

/**
 * Encapsula todo el ciclo de vida BLE con el módulo ESP32-C3 del sistema de seguridad
 * vehicular: escaneo por nombre de dispositivo, conexión GATT, suscripción a
 * notificaciones y envío de comandos (con o sin PIN adjunto).
 *
 * No es thread-safe de forma explícita: las callbacks de Android BLE llegan en un hilo
 * secundario del stack Bluetooth; esta clase reenvía logs y notificaciones a través de
 * [mainHandler] para que los consumidores (p. ej. un ViewModel) puedan actualizar estado
 * observable sin preocuparse por el hilo de origen.
 *
 * Ciclo de uso esperado:
 * ```
 * val ble = BleManager(context)
 * ble.onConnectionStateChanged = { state -> /* actualizar UI */ }
 * ble.onNotificationReceived = { msg -> /* parsear STATUS/OK/ERR */ }
 * ble.startScan()
 * // ... más tarde ...
 * ble.sendCommand("UNLOCK", pin = "1234")
 * // ... al terminar ...
 * ble.disconnect()
 * ```
 *
 * @param context contexto de aplicación usado para obtener el [BluetoothManager] del sistema.
 */
@SuppressLint("MissingPermission")
class BleManager(private val context: Context) {

    private var bluetoothGatt: BluetoothGatt? = null
    private val bluetoothManager =
        context.getSystemService(Context.BLUETOOTH_SERVICE) as BluetoothManager
    private var bluetoothAdapter: BluetoothAdapter? = null
    private val mainHandler = Handler(Looper.getMainLooper())

    /** Se invoca cada vez que cambia el estado de la conexión BLE. Ver [BleConnectionState]. */
    var onConnectionStateChanged: ((BleConnectionState) -> Unit)? = null

    /** Se invoca con líneas de log legibles pensadas para depuración / panel de logs en la UI. */
    var onMessageLogged: ((String) -> Unit)? = null

    /**
     * Se invoca con cada trama recibida por notificación BLE del módulo (p. ej.
     * `STATUS:pin=1,...`, `OK:UNLOCKED`, `ERR:AUTH`). El payload llega ya decodificado a
     * String UTF-8, sin parsear.
     */
    var onNotificationReceived: ((String) -> Unit)? = null

    /**
     * Estados posibles del ciclo de conexión BLE con el módulo.
     *
     * - [DISCONNECTED]: sin conexión activa ni escaneo en curso.
     * - [SCANNING]: buscando activamente el dispositivo `ESP32_Sec`.
     * - [CONNECTING]: dispositivo encontrado, estableciendo conexión GATT.
     * - [CONNECTED]: conexión GATT establecida (aún negociando MTU / descubriendo servicios).
     * - [READY]: servicios descubiertos y notificaciones suscritas — listo para enviar comandos.
     */
    enum class BleConnectionState {
        DISCONNECTED, SCANNING, CONNECTING, CONNECTED, READY
    }

    init {
        bluetoothAdapter = bluetoothManager.adapter
    }

    // ── ESCANEO ──────────────────────────────────────────────
    private var isScanningNow = false
    private var activeScanCallback: ScanCallback? = null
    private val SCAN_TIMEOUT_MS = 15_000L

    /**
     * Inicia un escaneo BLE buscando un dispositivo cuyo nombre anunciado sea `"ESP32_Sec"`.
     * Al encontrarlo, detiene el escaneo y llama automáticamente a [connect].
     *
     * No retorna nada de forma síncrona: los resultados llegan por [onConnectionStateChanged]
     * (pasando por [BleConnectionState.SCANNING] → [BleConnectionState.CONNECTING]).
     *
     * Comportamiento:
     * - Si ya hay un escaneo en curso, la llamada se ignora (no relanza el escaneo).
     * - Si el adaptador Bluetooth está apagado o no existe, notifica [BleConnectionState.DISCONNECTED]
     *   y no hace nada más.
     * - Si no se encuentra el dispositivo en 15 segundos ([SCAN_TIMEOUT_MS]), el escaneo se
     *   detiene automáticamente y se notifica [BleConnectionState.DISCONNECTED].
     *
     * Requiere permisos `BLUETOOTH_SCAN`/`BLUETOOTH_CONNECT` (Android 12+) o
     * `ACCESS_FINE_LOCATION` (Android ≤11) ya concedidos — la anotación `@SuppressLint` en la
     * clase asume que el llamador ya validó esto (ver `MainActivity.checkBlePermissions`).
     *
     * @throws SecurityException si el sistema operativo revoca el permiso a mitad del escaneo
     *   (no capturado internamente; se propaga tal como lo lanza la API de Android).
     */
    fun startScan() {
        if (isScanningNow) {
            log("Ya hay un escaneo en curso, ignorando...")
            return
        }
        val adapter = bluetoothAdapter
        if (adapter == null || !adapter.isEnabled) {
            log("Bluetooth desactivado")
            onConnectionStateChanged?.invoke(BleConnectionState.DISCONNECTED)
            return
        }
        val scanner = adapter.bluetoothLeScanner ?: run {
            log("BLE Scanner no disponible")
            return
        }

        isScanningNow = true
        onConnectionStateChanged?.invoke(BleConnectionState.SCANNING)
        log("Starting scan for ESP32_Sec...")

        val scanCallback = object : ScanCallback() {
            override fun onScanResult(callbackType: Int, result: ScanResult) {
                val name = result.device.name ?: result.scanRecord?.deviceName ?: return
                log("Found device: ${result.device.address}")
                if (name == "ESP32_Sec") {
                    stopScanInternal(scanner, this)
                    log("Connecting to ${result.device.address}...")
                    connect(result.device)
                }
            }
            override fun onScanFailed(errorCode: Int) {
                log("Scan failed: $errorCode")
                isScanningNow = false
                onConnectionStateChanged?.invoke(BleConnectionState.DISCONNECTED)
            }
        }
        activeScanCallback = scanCallback
        scanner.startScan(scanCallback)

        mainHandler.postDelayed({
            if (isScanningNow) {
                log("Scan timeout, no se encontró ESP32_Sec")
                stopScanInternal(scanner, scanCallback)
                onConnectionStateChanged?.invoke(BleConnectionState.DISCONNECTED)
            }
        }, SCAN_TIMEOUT_MS)
    }

    private fun stopScanInternal(scanner: android.bluetooth.le.BluetoothLeScanner, callback: ScanCallback) {
        scanner.stopScan(callback)
        isScanningNow = false
        activeScanCallback = null
    }

    // ── CONEXIÓN GATT ────────────────────────────────────────
    /**
     * Abre la conexión GATT hacia el [device] encontrado por [startScan].
     * Uso interno — invocado automáticamente al hallar el dispositivo objetivo.
     *
     * @param device dispositivo Bluetooth clásico devuelto por el resultado de escaneo.
     */
    private fun connect(device: BluetoothDevice) {
        onConnectionStateChanged?.invoke(BleConnectionState.CONNECTING)
        bluetoothGatt = device.connectGatt(context, false, gattCallback, BluetoothDevice.TRANSPORT_LE)
    }

    private val gattCallback = object : BluetoothGattCallback() {

        override fun onConnectionStateChange(gatt: BluetoothGatt, status: Int, newState: Int) {
            when (newState) {
                BluetoothProfile.STATE_CONNECTED -> {
                    log("Connected! Requesting MTU 512...")
                    onConnectionStateChanged?.invoke(BleConnectionState.CONNECTED)

                    // ✅ SOLUCIÓN 2: Pide al chip de radiofrecuencia ampliar el paquete de 20 a 512 bytes
                    gatt.requestMtu(512)

                    // Pequeño delay antes de descubrir para estabilizar la conexión
                    mainHandler.postDelayed({ gatt.discoverServices() }, 600)
                }
                BluetoothProfile.STATE_DISCONNECTED -> {
                    log("Disconnected (status=$status)")
                    onConnectionStateChanged?.invoke(BleConnectionState.DISCONNECTED)
                    cleanup()
                }
            }
        }

        // ✅ NUEVO: Confirmación en pantalla de que se amplió la autopista de datos
        override fun onMtuChanged(gatt: BluetoothGatt, mtu: Int, status: Int) {
            if (status == BluetoothGatt.GATT_SUCCESS) {
                log("MTU ampliado con éxito a: $mtu bytes")
            } else {
                log("Nota: MTU se mantuvo en defecto (status=$status)")
            }
        }

        override fun onServicesDiscovered(gatt: BluetoothGatt, status: Int) {
            if (status != BluetoothGatt.GATT_SUCCESS) {
                log("Service discovery failed: $status")
                return
            }

            val service = gatt.getService(Constants.SERVICE_UUID) ?: run {
                log("Service not found!")
                return
            }

            // Característica de notificaciones (ESP32 → App)
            val notifChar = service.getCharacteristic(Constants.CHAR_NOTIF_UUID) ?: run {
                log("Notif characteristic not found!")
                return
            }

            // Habilitar notificaciones localmente
            gatt.setCharacteristicNotification(notifChar, true)

            // Escribir CCCD para activar notificaciones en el ESP32
            val descriptor = notifChar.getDescriptor(Constants.CCCD_UUID) ?: run {
                log("CCCD descriptor not found — notificaciones no disponibles")
                onConnectionStateChanged?.invoke(BleConnectionState.READY)
                log("Services discovered. Ready to write!")
                mainHandler.postDelayed({ sendRawToApp("GET_STATUS") }, 500)
                return
            }

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                gatt.writeDescriptor(descriptor, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE)
            } else {
                @Suppress("DEPRECATION")
                descriptor.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                @Suppress("DEPRECATION")
                gatt.writeDescriptor(descriptor)
            }
        }

        override fun onDescriptorWrite(
            gatt: BluetoothGatt,
            descriptor: BluetoothGattDescriptor,
            status: Int
        ) {
            // CCCD escrito → suscripción activa → ahora sí pedir estado
            log("Services discovered. Ready to write!")
            onConnectionStateChanged?.invoke(BleConnectionState.READY)
            // Esperar un poco más antes de pedir estado para dar tiempo a procesar
            mainHandler.postDelayed({ sendRawToApp("GET_STATUS") }, 400)
        }

        // API 33+
        override fun onCharacteristicChanged(
            gatt: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            value: ByteArray
        ) {
            val msg = String(value, Charsets.UTF_8)
            log("Notif: $msg")
            mainHandler.post { onNotificationReceived?.invoke(msg) }
        }

        // API < 33
        @Suppress("DEPRECATION")
        override fun onCharacteristicChanged(
            gatt: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic
        ) {
            val msg = String(characteristic.value, Charsets.UTF_8)
            log("Notif: $msg")
            mainHandler.post { onNotificationReceived?.invoke(msg) }
        }

        override fun onCharacteristicWrite(
            gatt: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            status: Int
        ) {
            if (status == BluetoothGatt.GATT_SUCCESS) log("Command sent OK")
            else log("Write failed: $status")
        }
    }

    // ── ENVIAR COMANDOS ──────────────────────────────────────
    /**
     * Envía un comando operativo al módulo por la característica de la App
     * ([Constants.CHAR_APP_UUID]), adjuntando el PIN si corresponde.
     *
     * Si [pin] es `null` o vacío, se envía sólo `command`. Si se provee, el payload final
     * es `"$command:$pin"` (p. ej. `"UNLOCK:1234"`), siguiendo el protocolo descrito en
     * `docs/PROTOCOLO_BLE.md`.
     *
     * No lanza excepciones si no hay conexión activa: en ese caso sólo registra un log
     * (`"No conectado"`) vía [onMessageLogged] y no hace nada.
     *
     * @param command nombre del comando, p. ej. `"UNLOCK"`, `"LOCK"`, `"GET_STATUS"`,
     *   `"SET_PIN:nuevoPin"`, `"FORGET_GPS"`.
     * @param pin PIN del módulo en texto plano, o `null` si el módulo no tiene PIN configurado.
     *
     * Ejemplo:
     * ```
     * bleManager.sendCommand(Constants.CMD_UNLOCK, pin = "1234")
     * bleManager.sendCommand(Constants.CMD_GET_STATUS) // sin PIN
     * ```
     */
    fun sendCommand(command: String, pin: String? = null) {
        val payload = if (pin.isNullOrEmpty()) command else "$command:$pin"
        sendRawToApp(payload)
    }

    private fun sendRawToApp(payload: String) {
        writeToChar(Constants.CHAR_APP_UUID, payload)
    }

    private fun writeToChar(charUuid: UUID, payload: String) {
        val gatt = bluetoothGatt ?: run { log("No conectado"); return }
        val service = gatt.getService(Constants.SERVICE_UUID) ?: run { log("Servicio no encontrado"); return }
        val characteristic = service.getCharacteristic(charUuid) ?: run { log("Característica $charUuid no encontrada"); return }
        val bytes = payload.toByteArray(Charsets.UTF_8)

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            gatt.writeCharacteristic(characteristic, bytes, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
        } else {
            @Suppress("DEPRECATION")
            characteristic.value = bytes
            @Suppress("DEPRECATION")
            gatt.writeCharacteristic(characteristic)
        }
    }

    // ── UTILIDADES ───────────────────────────────────────────
    /**
     * Cierra la conexión GATT activa (si existe) y libera los recursos asociados.
     * Seguro de llamar aunque no haya conexión activa (no-op en ese caso).
     */
    fun disconnect() {
        bluetoothGatt?.disconnect()
        cleanup()
    }

    private fun cleanup() {
        bluetoothGatt?.close()
        bluetoothGatt = null
    }

    /** @return `true` si hay un objeto [BluetoothGatt] activo (conectado o en proceso de estarlo). */
    fun isConnected() = bluetoothGatt != null

    private fun log(msg: String) {
        mainHandler.post { onMessageLogged?.invoke(msg) }
    }
}