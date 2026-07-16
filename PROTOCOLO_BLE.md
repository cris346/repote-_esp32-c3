# Protocolo BLE — Guía de "API"

El sistema no expone HTTP/REST: la comunicación es **BLE GATT**. Cada característica (characteristic) actúa como un endpoint. Este documento describe cada uno con el mismo nivel de detalle que una API REST: método (operación GATT), "ruta" (UUID), payload, respuesta y errores.

Servicio BLE: `SERVICE_UUID = 4fafc201-1fb5-459e-8fcc-c5c9c331914b`
Nombre de anuncio (advertising) por defecto: `ESP32_Sec`

---

## 1. `CHAR_APP_UUID` — Canal de comandos de la App

- **UUID**: `beb5483e-36e1-4688-b7f5-ea07361b26a8`
- **Operación GATT**: `WRITE` (`WRITE_TYPE_DEFAULT`, con respuesta — el ESP32 no acepta *write without response*)
- **Descripción**: única vía por la que la app móvil envía comandos operativos al módulo.
- **Formato de payload**: texto plano UTF-8. `COMANDO` o `COMANDO:PIN` si el módulo tiene PIN configurado (`hasPin == true`).

### 1.1 `GET_STATUS`

- **Payload de ejemplo**: `GET_STATUS`
- **PIN requerido**: No (se responde siempre, con o sin PIN).
- **Respuesta exitosa** (vía notificación, ver más abajo): `STATUS:pin=1,relay=ON,bypass=0,gps=CONN,cut=0,ping=3s,tol=0s`
- **Errores posibles**: ninguno; si la característica no existe (firmware desactualizado), la escritura falla a nivel GATT (`status != GATT_SUCCESS`).

### 1.2 `SET_PIN:<nuevoPin>` o `SET_PIN:<nuevoPin>:<pinActualAutorizado>`

- **Descripción**: crea o rota el PIN del módulo. Si ya existe un PIN, se debe adjuntar el PIN actual para autorizarlo.
- **Parámetros**:

| Nombre | Tipo | Descripción | Obligatorio |
|---|---|---|---|
| `nuevoPin` | string numérico, 4–16 caracteres | Nuevo PIN a guardar | Sí |
| `pinActualAutorizado` | string | PIN vigente, requerido sólo si `hasPin == true` | Sólo si ya hay PIN |

- **Body de ejemplo (sin PIN previo)**: `SET_PIN:1234`
- **Body de ejemplo (rotando PIN existente)**: `SET_PIN:5678:1234`
- **Respuesta exitosa**: notificación `OK:PIN_SET`
- **Errores posibles**:
  - `ERR:AUTH` — el módulo ya tiene PIN y `pinActualAutorizado` no coincide (o falta).
  - Longitud inválida (< 4 o > 16 caracteres): la operación se rechaza silenciosamente a nivel de log serie; no se emite notificación de error específica — se recomienda validar longitud en la app antes de enviar.

### 1.3 `REMOVE_PIN:<pinActual>`

- **Descripción**: elimina el PIN configurado, dejando el módulo libre (sin autenticación).
- **Body de ejemplo**: `REMOVE_PIN:1234`
- **Respuesta exitosa**: `OK:PIN_REMOVED`
- **Respuesta si no había PIN**: `OK:NO_PIN`
- **Errores posibles**: `ERR:AUTH` si `pinActual` no coincide con el guardado.

### 1.4 `SET_NAME:<nuevoNombre>` o `SET_NAME:<nuevoNombre>:<pinActual>`

- **Descripción**: cambia el nombre de anuncio BLE del módulo. **Reinicia el ESP32** al aplicar el cambio.
- **Parámetros**: `nuevoNombre` (máx. `MAX_NAME_LEN = 20` caracteres), `pinActual` (si `hasPin == true`).
- **Body de ejemplo**: `SET_NAME:MiAuto:1234`
- **Respuesta exitosa**: `OK:NAME_SET` (seguida de reinicio y re-anuncio con el nuevo nombre)
- **Errores posibles**:
  - `ERR:AUTH` — PIN incorrecto o faltante.
  - `ERR:NAME_LENGTH` — nombre vacío o mayor a 20 caracteres.

### 1.5 `UNLOCK[:<pin>]`

- **Descripción**: activa el bypass manual — el relay permanece encendido (arranque permitido) sin depender del GPS. Se persiste en NVS.
- **Body de ejemplo**: `UNLOCK:1234` (o `UNLOCK` si el módulo no tiene PIN)
- **Respuesta exitosa**: `OK:UNLOCKED`
- **Errores posibles**: `ERR:AUTH` (PIN incorrecto o ausente) · `ERR:LOCKED_OUT` (bloqueado tras 3 intentos fallidos, ver [Anti-fuerza-bruta](#anti-fuerza-bruta))

### 1.6 `LOCK[:<pin>]`

- **Descripción**: desactiva el bypass; el relay vuelve a depender del enlace BLE con el GPS (con 5 s de gracia).
- **Body de ejemplo**: `LOCK:1234`
- **Respuesta exitosa**: `OK:LOCKED`
- **Errores posibles**: `ERR:AUTH` · `ERR:LOCKED_OUT`

### 1.7 `FORGET_GPS[:<pin>]`

- **Descripción**: desvincula el GPS actualmente conectado (si lo hay) y reinicia la ventana de gracia de 180 s para aceptar un nuevo GPS.
- **Body de ejemplo**: `FORGET_GPS:1234`
- **Respuesta exitosa**: `OK:GPS_FORGOTTEN`
- **Errores posibles**: `ERR:AUTH` · `ERR:LOCKED_OUT`

---

## 2. `CHAR_GPS_UUID` — Canal de comandos del GPS (Teltonika FMC920)

- **UUID**: `beb5483e-36e1-4688-b7f5-ea07361b26a9`
- **Operación GATT**: `WRITE`
- **Descripción**: canal reservado para el rastreador GPS. La primera escritura de una conexión vincula automáticamente al GPS (`vincularGps`), cancelando cualquier tolerancia pendiente.

### 2.1 `PING` o `PING:<...>`

- **Descripción**: latido (heartbeat) del GPS. No requiere PIN nunca — pasa directo para no perder el enlace si el PIN cambia de forma remota.
- **Respuesta**: ninguna notificación explícita; actualiza `lastPingTime` internamente.

### 2.2 `SET_PIN:<nuevoPin>` (sólo si el módulo aún no tiene PIN)

- **Descripción**: permite que el GPS asigne el primer PIN del módulo, igual que la app.
- **Body de ejemplo**: `SET_PIN:1234`
- **Respuesta**: no emite notificación BLE (este canal no está suscrito por la app); se registra en log serie.
- **Nota**: si el módulo ya tiene PIN, este comando se ignora silenciosamente por este canal (no hay flujo de rotación de PIN vía GPS).

### 2.3 `CUT[:<pin>]`

- **Descripción**: corta la bomba de gasolina de inmediato (equivalente a una orden de corte por SMS/config del rastreador).
- **Body de ejemplo**: `CUT:1234`
- **Respuesta**: no hay notificación BLE directa (canal GPS no notifica a la app), pero el estado se refleja en la siguiente respuesta a `GET_STATUS` (`cut=1`).
- **Errores posibles**: si el módulo tiene PIN y no coincide/no viene adjunto, el comando se descarta sin ejecutar acción (ver `validarPin`).

### 2.4 `RESTORE[:<pin>]`

- **Descripción**: revierte un `CUT` previo, habilitando el relay nuevamente.
- **Body de ejemplo**: `RESTORE:1234`
- **Errores posibles**: igual que `CUT` — se ignora si el PIN no coincide.

---

## 3. `CHAR_NOTIF_UUID` — Canal de notificaciones (ESP32 → App)

- **UUID**: `beb5483e-36e1-4688-b7f5-ea07361b26ab`
- **Operación GATT**: `NOTIFY` / `READ`
- **Descripción**: único canal de salida hacia la app. La app debe suscribirse escribiendo el descriptor CCCD (`00002902-0000-1000-8000-00805f9b34fb`) tras el descubrimiento de servicios.

### Eventos que puede emitir

| Evento | Cuándo se emite | Payload / formato |
|---|---|---|
| `STATUS:pin=<0\|1>,relay=<ON\|OFF>,bypass=<0\|1>,gps=<CONN\|DISC>,cut=<0\|1>,ping=<n>s,tol=<n>s` | Al suscribirse la app, o en respuesta a `GET_STATUS` | Trama de estado completa |
| `GPS_CONNECTED` | El GPS se vincula por primera vez en la sesión | — |
| `GPS_RESTORED` | El GPS reconecta dentro de la ventana de tolerancia | — |
| `GPS_DISCONNECTED` | El GPS se desconecta (inicia tolerancia de 60 s) | — |
| `GPS_CUT` | El GPS ejecutó `CUT` | — |
| `GPS_WATCHDOG_TIMEOUT` | Se venció la tolerancia sin que el GPS reconectara — vehículo inmovilizado | — |
| `OK:UNLOCKED` / `OK:LOCKED` / `OK:GPS_FORGOTTEN` / `OK:NAME_SET` / `OK:PIN_SET` / `OK:PIN_REMOVED` / `OK:NO_PIN` | Confirmación de un comando de la app | — |
| `ERR:AUTH` | PIN incorrecto o no adjuntado en un comando que lo requería | — |
| `ERR:LOCKED_OUT` | Autenticación bloqueada temporalmente (ver abajo) | — |
| `ERR:NAME_LENGTH` | `SET_NAME` con nombre vacío o > 20 caracteres | — |
| `ERR:UNKNOWN` | Comando de la app no reconocido | — |

---

## Anti-fuerza-bruta

Aplica a **cualquier comando autenticado** (`UNLOCK`, `LOCK`, `FORGET_GPS`, `SET_NAME`) en ambos canales (App y GPS):

- 3 intentos fallidos consecutivos → bloqueo de 30 s (`DURACION_BLOQUEO_MS`), respondiendo `ERR:LOCKED_OUT` a cualquier intento durante ese lapso.
- Los intentos fallidos se "perdonan" (contador vuelve a 0) si pasan 15 minutos (`VENTANA_OLVIDO_ERR_MS`) sin nuevos errores.
- Un PIN correcto resetea el contador de inmediato.

## Escenarios de PIN soportados

1. **Sin PIN, se asigna uno** — el módulo notifica `pin=0`; la app o el GPS lo configuran con `SET_PIN`; desde ese momento todo comando exige el PIN adjunto.
2. **Sin PIN, el usuario decide no configurar** — los comandos se aceptan sin PIN (la app fuerza su "variable temporal" a `false` y no vuelve a pedirlo mientras dure la sesión BLE).
3. **PIN ya configurado** — el módulo notifica `pin=1` en cada conexión; todo comando debe traer el PIN correcto o se descarta (o se cuenta como intento fallido si el PIN viene pero no coincide).

> Nota de diseño: la app **nunca persiste el PIN** en almacenamiento local; sólo mantiene un flag en memoria (`variableTemporalPin`) mientras dura la conexión BLE, y solicita el PIN al usuario en cada comando cuando ese flag es `true`.
