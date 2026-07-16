# Vehicle Security Module (ESP32-C3 + App Android BLE)

Módulo de inmovilización vehicular basado en un ESP32-C3 que corta la bomba de gasolina mediante un relay. Se controla desde una app Android (BLE GATT) y se integra con un rastreador GPS Teltonika (FMC920) como segundo canal de mando. Todo comando (de la app o del GPS) puede exigir un PIN de 4 a 16 dígitos, configurable en caliente y validado con protección anti-fuerza-bruta.

## Tabla de contenidos

- [Descripción](#descripción)
- [Arquitectura](#arquitectura)
- [Requisitos previos](#requisitos-previos)
- [Instalación](#instalación)
  - [Firmware (ESP32-C3)](#firmware-esp32-c3)
  - [App Android](#app-android)
- [Uso rápido](#uso-rápido)
- [Estructura del proyecto](#estructura-del-proyecto)
- [Variables de entorno / configuración](#variables-de-entorno--configuración)
- [Protocolo BLE (API)](#protocolo-ble-api)
- [Tests](#tests)
- [Cómo contribuir](#cómo-contribuir)

## Descripción

El sistema resuelve un problema concreto: permitir el corte remoto (y seguro) del suministro de gasolina de un vehículo para prevenir robo, con múltiples vías de control (app móvil del dueño + GPS Teltonika) y sin depender de un servidor externo — toda la lógica de autenticación y estado vive en el propio ESP32 vía BLE. La app no persiste el PIN; sólo lo solicita en el momento y lo adjunta al comando.

## Arquitectura

```
                     BLE GATT (WRITE)
   [App Android] ───────────────────────▶ [CHAR_APP_UUID]
        ▲                                        │
        │ NOTIFY                                 ▼
        └────────────────────────────── [ESP32-C3 NimBLE Server] ──▶ GPIO relay ──▶ Bomba de gasolina
                                                  ▲
                                                  │ WRITE
   [GPS Teltonika FMC920] ─────────────────────── [CHAR_GPS_UUID]
```

- El ESP32 actúa como **servidor BLE** (periférico) con tres características GATT: una de escritura para la app, una de escritura para el GPS y una de notificación (estado + eventos) hacia la app.
- El estado del PIN y del bypass se persiste en NVS (`Preferences`), por lo que sobrevive a reinicios y cortes de energía.
- Si el GPS se desvincula, el módulo da 60 s de tolerancia (`TIEMPO_TOLERANCIA_BLE`) antes de inmovilizar el vehículo; al arrancar da 180 s de gracia (`GRACE_BOOT_MS`) para que el GPS alcance a conectar.

## Requisitos previos

**Firmware**

| Componente | Versión probada |
|---|---|
| Arduino IDE | 2.3.9 |
| Paquete de placas Arduino ESP32 | 2.0.18 |
| Librería NimBLE-Arduino (h2zero) | 2.5.x |
| Placa objetivo | ESP32-C3 (Arduino Nano ESP32 / genérica) |

**App Android**

| Componente | Versión probada |
|---|---|
| Android Studio | Ladybug o superior |
| Kotlin | 1.9+ (Compose compiler plugin) |
| compileSdk / targetSdk | 36 |
| minSdk | 28 (Android 9) |
| Gradle / AGP | Version Catalog (`libs.versions.toml`) del proyecto |

## Instalación

### Firmware (ESP32-C3)

```bash
# 1. Instalar Arduino IDE 2.x y el core de ESP32
#    Archivo > Preferencias > URLs de gestor de tarjetas adicionales:
#    https://raw.githubusercontent.com/espressif/arduino-esp32/gh-pages/package_esp32_index.json

# 2. Instalar la librería NimBLE-Arduino (h2zero) desde el Gestor de Librerías
#    Herramientas > Administrar bibliotecas > buscar "NimBLE-Arduino" > instalar 2.5.x

# 3. Seleccionar la placa
#    Herramientas > Placa > ESP32 Arduino > "ESP32C3 Dev Module" (o tu variante)

# 4. Abrir el .ino del firmware, verificar y subir
#    Herramientas > Puerto > (tu puerto serie) > Subir (Ctrl+U)

# 5. Verificar en el Monitor Serie a 115200 baudios
#    Deberías ver: "SISTEMA LISTO Y OPERATIVO"
```

### App Android

```bash
# 1. Clonar / descomprimir el proyecto
git clone <url-del-repo> vehicle-security-app
cd vehicle-security-app

# 2. Abrir con Android Studio (File > Open > seleccionar la carpeta raíz)

# 3. Sincronizar Gradle (Android Studio lo hace automáticamente al abrir)

# 4. Conectar un dispositivo físico (BLE no funciona bien en emulador) y ejecutar
./gradlew installDebug

# 5. Al primer arranque, conceder los permisos de Bluetooth y Ubicación que solicita la app
```

## Uso rápido

1. Enciende el módulo (alimenta el ESP32). El LED parpadea rápido si el relay está en OFF.
2. Abre la app y pulsa **Escanear**. La app busca el dispositivo BLE `ESP32_Sec`, conecta y se suscribe a notificaciones.
3. Al conectar, el ESP32 reporta su estado (`STATUS:pin=0|1,...`).
   - Si `pin=0`, la app pregunta si deseas configurar un PIN. Si aceptas, define un PIN de 4 a 16 dígitos, que se guarda en el ESP32 (no en el teléfono).
   - Si `pin=1`, la app exige el PIN en cada comando (no lo recuerda entre comandos).
4. Usa los botones de la pantalla principal:
   - **ACTIVAR BYPASS** → arranque permitido siempre (`UNLOCK`).
   - **ACTIVAR SEGURIDAD** → vuelve a depender del enlace con el GPS (`LOCK`).
   - **MODO ESCANEO** → olvida el GPS vinculado y vuelve a esperar uno nuevo (`FORGET_GPS`).
5. Si el GPS Teltonika pierde el enlace BLE, la app recibe una notificación push local ("GPS Teltonika perdido. Bomba de gasolina cortada.") tras vencer los 60 s de tolerancia.

## Estructura del proyecto

```
proyecto/
├── firmware/
│   └── vehicle_security.ino        # Firmware ESP32-C3 (NimBLE server + GPS + App + anti-fuerza-bruta)
│
└── app/                             # App Android (módulo Gradle "app")
    └── src/main/java/com/niapp/blutoo_esp/
        ├── MainActivity.kt          # Entry point: permisos runtime, Bluetooth adapter, hosting de Compose
        ├── ble/
        │   └── BleManager.kt        # Escaneo BLE, conexión GATT, envío/recepción de comandos
        ├── domain/bluetooth/
        │   └── BluetoothDevice.kt   # Modelo de dominio simplificado de un dispositivo BLE
        ├── ui/
        │   ├── screens/MainScreen.kt    # Pantalla principal Compose (botones, diálogos de PIN, logs)
        │   ├── viewmodel/MainViewModel.kt # Estado de la UI, parseo de notificaciones, orquestación de comandos
        │   └── theme/                    # Color.kt, Type.kt, Theme.kt — tema Compose
        └── utils/
            ├── Constants.kt         # UUIDs de servicio/características y strings de comando
            └── NotificationHelper.kt # Canal y notificación push de "GPS perdido"
```

## Variables de entorno / configuración

Este proyecto no usa variables de entorno en tiempo de ejecución (no hay backend ni `.env`). La configuración vive como constantes en el código fuente:

| Nombre | Dónde | Descripción | Ejemplo | Obligatoria |
|---|---|---|---|---|
| `SERVICE_UUID` | `Constants.kt` / firmware | UUID del servicio BLE compartido entre app y firmware | `4fafc201-1fb5-459e-8fcc-c5c9c331914b` | Sí |
| `CHAR_APP_UUID` | `Constants.kt` / firmware | Característica donde la app escribe comandos | `beb5483e-...26a8` | Sí |
| `CHAR_GPS_UUID` | `Constants.kt` / firmware | Característica donde el GPS escribe comandos | `beb5483e-...26a9` | Sí |
| `CHAR_NOTIF_UUID` | `Constants.kt` / firmware | Característica de notificaciones ESP32 → App | `beb5483e-...26ab` | Sí |
| `RELAY_PIN` | firmware | GPIO conectado al relay de la bomba | `8` | Sí |
| `RELAY_ACTIVE_HIGH` | firmware | `true` si el relay activa con HIGH, `false` si es opto-acoplador activo en LOW | `false` | Sí |
| `TIEMPO_TOLERANCIA_BLE` | firmware | ms de tolerancia tras perder el GPS antes de cortar | `60000` | No (tiene default) |
| `GRACE_BOOT_MS` | firmware | ms de gracia al encender para que el GPS conecte | `180000` | No (tiene default) |

> Estos valores se cambian editando las constantes (`#define` en el firmware, `object Constants` en Kotlin) y volviendo a compilar/flashear — no hay inyección de configuración externa.

## Protocolo BLE (API)

Ver [`docs/PROTOCOLO_BLE.md`](./PROTOCOLO_BLE.md) para el detalle completo de cada "endpoint" (característica GATT), payloads y respuestas.

## Tests

El módulo `app` incluye los scaffolds por defecto de Android Studio:

```bash
# Unit tests (JVM, sin dispositivo)
./gradlew test

# Instrumented tests (requieren dispositivo/emulador conectado)
./gradlew connectedAndroidTest
```

> Estado actual: sólo existen las pruebas de plantilla (`ExampleUnitTest`, `ExampleInstrumentedTest`). No hay pruebas automatizadas del firmware — se valida manualmente por Monitor Serie. Se recomienda añadir pruebas unitarias para `BleManager` (parseo de `STATUS`) y `MainViewModel.parseNotification`.

## Cómo contribuir

1. Haz fork del repositorio y crea una rama descriptiva (`feature/nombre` o `fix/nombre`).
2. Firmware: prueba siempre en hardware real antes de abrir PR (BLE no es simulable de forma confiable).
3. App: corre `./gradlew test` antes de subir cambios.
4. Describe en el PR qué escenario de PIN (1, 2 o 3 — ver `PROTOCOLO_BLE.md`) afecta tu cambio.
5. No subas UUIDs de producción distintos a los del hardware real sin documentarlo.
