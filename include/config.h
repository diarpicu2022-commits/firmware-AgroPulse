#ifndef DRYER_CONFIG_H
#define DRYER_CONFIG_H

/*
 * Secador de Café — Firmware v1.0 — Configuración de hardware
 * Base derivada de SISCAN v3.0 (arquitectura de sensores/actuadores
 * dinámicos reutilizada; dominio migrado de invernadero a secado de café).
 * Todos los pines, umbrales y parámetros centralizados.
 * Cambiar aquí, nunca en el código de lógica.
 */

// ── Identificación del dispositivo ────────────────────────────
#define DEVICE_ID        "ESP32-SC-001"   // SC = Secador Café
#define FIRMWARE_VERSION "1.0.0"

// ── Backend WordPress CISNA (servidor institucional) ──────────
// El firmware migra automáticamente a esta URL si detecta el backend
// viejo de Render en NVS (ver cargarConfig() en comm.cpp).
#define BACKEND_URL_DEFAULT  "https://cisna.narino.gov.co/wp-json/secador/v1"
#define BACKEND_CODE_DEFAULT "SC-001"   // código de vinculación del secador
#define BACKEND_GHID_DEFAULT 1          // id del greenhouse en WordPress (SC-001 → 1)
#define COMM_CFG_VER         2          // subir para forzar re-migración de la config (v2: marca SISCAN)

// Clave de dispositivo: autoriza las escrituras del ESP32 en el backend.
//
// YA NO VIVE AQUÍ. Estaba escrita en claro en este archivo Y en el plugin PHP,
// o sea que cualquiera con acceso al repositorio (o al PDF de la tesis, donde
// suele ir el código como anexo) podía inyectar lecturas falsas y contaminar
// los datos experimentales. Ahora va en `include/secrets.h`, que NO se
// comparte; hay una plantilla en `include/secrets.example.h`.
//
// Debe coincidir EXACTAMENTE con la que muestre el plugin en
// WordPress → Ajustes → SISCAN.
#if __has_include("secrets.h")
  #include "secrets.h"
#else
  #error "Falta include/secrets.h — copia include/secrets.example.h, pon ahí la clave que muestra WordPress → Ajustes → SISCAN, y vuelve a compilar."
#endif
#ifndef DEVICE_API_KEY
  #error "secrets.h no define DEVICE_API_KEY."
#endif

// ── Pines — PCB rev. C (ESP32 DevKit v1, WiFi) ─────────────────
//
// ⚠ ESTE MAPEO ES EL DEL PCB, no el del montaje con módulo de relés.
// Se alineó con `Pcb/secador_cafe_pcb` el 2026-09-07. Cuatro pines cambiaron
// respecto del prototipo de protoboard, y uno de ellos era peligroso:
//
//   · GPIO13 pasó de relé de luces a BOTÓN «abajo».  Antes el firmware lo
//     conducía como salida contra un pulsador a masa: cada pulsación era un
//     cortocircuito de la salida.
//   · GPIO16 es ahora el tercer canal SSR (el que mueve las luces).
//   · GPIO17 dejó de ser un canal SSR y es el TX del PZEM.
//   · GPIO5 dejó de ser el DHT11 exterior y es S0 del multiplexor.
//   · GPIO18 ya no existe como canal: el PCB solo tiene 3 canales de potencia.
//
// La tabla verificada contra la serigrafía del footprint está en
// `Pcb/secador_cafe_pcb/CLAUDE.md`, sección 4. No recalcular a ojo.
//
// Migración a LilyGo T-Call (SIM800L): el módem reclama de fábrica varios de
// estos pines, así que este mapeo NO sirve para esa placa. Se documentará
// aparte cuando llegue esa fase.

// ── Bus de sensores DHT sobre 74HC4051 (U3 del PCB) ────────────
// Los DHT NO son un bus: su protocolo de un hilo no tiene direccionamiento, y
// varios sensores en la misma línea responden al mismo pulso y colisionan. El
// 74HC4051 es un conmutador analógico bidireccional 8:1 que deja pasar el
// protocolo en ambos sentidos con ~100 Ω de resistencia de canal.
//
// Un solo pull-up (R3, 4.7 k) en el lado común Z. NO poner uno por sensor:
// quedarían en paralelo sobre el canal activo.
#define PIN_DHT_BUS              4   // línea común Z del mux ← todos los DHT
#define PIN_MUX_S0               5   // selección de canal, bit 0
#define PIN_MUX_S1              14   // selección de canal, bit 1
#define PIN_MUX_S2              15   // selección de canal, bit 2

// Canales del mux. Los cinco primeros son DHT22 dentro del secador; el sexto
// es el DHT11 del ambiente exterior. Y6 e Y7 quedan libres para expansión.
#define MUX_CH_CAMARA_1          0   // entrada de aire
#define MUX_CH_CAMARA_2          1
#define MUX_CH_CAMARA_3          2   // centro
#define MUX_CH_CAMARA_4          3
#define MUX_CH_CAMARA_5          4   // salida de aire
#define MUX_CH_EXTERIOR          5   // DHT11 ambiente
#define MUX_SETTLE_MS            2   // asentamiento tras conmutar, antes del pulso

// ── Sensor de humedad de café (sonda resistiva, ADC1) ──────────
// GPIO34 es solo-entrada: no interfiere con el bus I2C ni con los SSR.
// Filtro R9 (1 k) + C8 (100 nF) en el PCB, fc ≈ 1,6 kHz, pegado al pad.
#define PIN_HUMEDAD_CAFE        34
// Sensor RESISTIVO: aire/seco = ADC bajo, húmedo/agua = ADC alto.
// Para calibrar: mira el serial "[Hum Cafe] raw=XXX" en aire → RAW_DRY;
// luego la sonda en agua → ese raw → RAW_WET.
#define MOISTURE_CAFE_RAW_DRY   550   // calibrado: máx raw en aire (medido: 475-544)
#define MOISTURE_CAFE_RAW_WET  3000   // FC-28: max en agua ~3000 (12-bit ESP32)

// ── Medición de energía — PZEM-004T v3.0 (AC) ──────────────────
// Sustituye al ACS712, que estaba sobre el riel DC midiendo ~0,15 A con un
// sensor de 66 mV/A: 10 mV de señal contra una ventana de descarte de ±50 mV.
// Nunca pudo medir, y nada medía la línea AC. Ver PROGRESO_SESION.md sesión 13.
//
// Dos módulos en el MISMO par TX/RX, en bus Modbus con direcciones distintas.
// ⚠ De fábrica los dos vienen en 0xF8 y se pisarían: hay que grabarles la
// dirección de uno en uno, con el otro desconectado (comando `pzem:addr`).
#define PIN_PZEM_TX             17   // ESP32 → RX del módulo (3,3 V, sale directo)
#define PIN_PZEM_RX             35   // módulo → ESP32, por divisor R10/R11 (5 V → 3,0 V)
#define PZEM_BAUD             9600
#define PZEM_ADDR_TOTAL       0x01   // línea AC completa
#define PZEM_ADDR_HEATER      0x02   // rama del calefactor
#define PZEM_TIMEOUT_MS        200
#define PZEM_VOLTAGE_MIN_V    80.0f  // por debajo de esto la lectura no es creíble
#define PZEM_VOLTAGE_MAX_V   260.0f

// ── Medición de energía — INA219 (riel DC del PCB) ─────────────
// Comparte el bus I2C del OLED. 0x40 no choca con el 0x3C del SSD1306.
// El módulo va FUERA de la placa, en el mazo de la fuente, igual que iba el
// ACS712. Mide el consumo del propio PCB.
//
// ⚠ Este consumo YA ESTÁ DENTRO del total que mide el PZEM, medido del otro
// lado de la fuente AC-DC. NO se suman: el INA219 desglosa, no agrega.
#define INA219_ADDR           0x40
#define INA219_SHUNT_OHMS     0.1f   // shunt del breakout
#define INA219_PRESENT_MIN_MV  100   // bus por debajo de esto = módulo ausente

// ── Potencia nominal de actuadores (estimación de respaldo) ────
// Con el PZEM instalado esto deja de ser el dato y pasa a ser un RESULTADO:
// permite reportar cuánto se desvía la estimación por potencia nominal × tiempo
// respecto de lo medido, y valida hacia atrás el método usado en el piloto A/B.
#define FAN_NOMINAL_POWER_W      210.0f   // 3 ventiladores × 70 W
#define HEATER_NOMINAL_POWER_W  1500.0f   // resistencia calefactora
#define LIGHT_NOMINAL_POWER_W    500.0f   // 2 bombillos incandescentes × 250 W

// ── Tarifa energética (referencia para cálculo de costo) ──────
#define TARIFA_KWH_COP       800.0f   // ≈ tarifa residencial Nariño 2024

// ── Pines actuadores — 3 canales SSR vía ULN2803A (U2) ─────────
//
// ⚠ POLARIDAD INVERTIDA respecto del montaje anterior. El módulo de relés era
// activo en LOW; el PCB lleva un ULN2803A, que es un driver Darlington de
// colector abierto: un HIGH en su entrada satura el transistor y hunde la
// corriente del LED del SSR. Es decir, **HIGH = encendido**.
//
// Poner esto al revés deja los tres canales encendidos en reposo, con el
// calefactor de 1500 W entre ellos. Por eso `activeLow` es false y el arranque
// seguro escribe LOW.
//
//   Canal 1 → GPIO 26 → U2 IN1 → TB_SSR1 · Ventiladores
//   Canal 2 → GPIO 27 → U2 IN2 → TB_SSR2 · Calefactor
//   Canal 3 → GPIO 16 → U2 IN3 → TB_SSR3 · Luces incandescentes
//
// El cuarto canal desapareció: GPIO17 se reasignó al TX del PZEM. El firmware
// nunca lo usó —estaba declarado como `PIN_RELE_LIBRE`, «reservado, sin
// conectar»—, así que no se pierde nada en funcionamiento.
#define PIN_RELE_VENTILADORES   26
#define PIN_RELE_CALEFACTOR     27
#define PIN_RELE_LUCES          16   // era GPIO13, que ahora es un botón
#define PIN_LED_STATUS           2

// ── Pines botones (INPUT_PULLUP — presión = LOW) ───────────────
#define PIN_BTN_UP      25
#define PIN_BTN_DOWN    13   // era GPIO23, que el PCB reserva para MOSI del TFT
#define PIN_BTN_SELECT  32
#define PIN_BTN_BACK    33

// ── OLED I2C (SSD1306 128×64) — HMI local ──────────────────────
#define PIN_SDA         21
#define PIN_SCL         22

// ── Calibración ADC ───────────────────────────────────────────
#define ADC_MIN        150    // valor mínimo para considerar sensor presente
#define ADC_MAX       3900    // valor máximo para considerar sensor presente

// ── Intervalos de temporización ───────────────────────────────
// Monitoreo continuo 24h durante el secado: lectura local frecuente,
// envío a la nube más espaciado para no saturar el enlace GSM/WiFi,
// pero suficientemente denso para graficar curvas humedad-tiempo legibles.
#define INTERVALO_LECTURA_MS   10000   // releer sensores cada 10 s (local + OLED + control)
#define INTERVALO_ENVIO_MS     60000   // enviar al backend cada 60 s (ajustable; doc sugiere 15-30 min si el enlace GSM es limitado)
#define INTERVALO_UI_MS          300   // refresco OLED cada 300 ms
#define DEBOUNCE_MS               50   // debounce de botones
#define DHT_MAX_INTENTOS           3   // reintentos DHT antes de marcar desconectado
#define TIMEOUT_HTTP_MS         3000   // timeout peticiones HTTP

// ── NTP (UTC-5 Colombia) ──────────────────────────────────────
#define NTP_SERVIDOR  "pool.ntp.org"
#define NTP_GMT_OFF   (-5L * 3600L)
#define NTP_DST_OFF   0

// ── Umbrales de control automático — Ventilador (histéresis) ───
// Se usan como respaldo/seguridad; el setpoint real por protocolo lo
// define protocol.h (temperatura objetivo 40°C o 48°C según A/B/C/D).
#define DEFAULT_FAN_ON_THRESHOLD     30.0f   // activar ventiladores si temp cama > umbral
#define DEFAULT_FAN_OFF_THRESHOLD    26.0f
#define DEFAULT_HEATER_ON_THRESHOLD  38.0f   // activar calefactor si temp < umbral (protocolo activo)
#define DEFAULT_HEATER_OFF_THRESHOLD 41.0f

// ── Límite de seguridad absoluto del grano (Cenicafé: nunca >50°C) ─
#define TEMP_SEGURIDAD_MAX_C   50.0f   // corte de emergencia del calefactor, sin importar protocolo

/* ── Control de temperatura: PID y PWM por tiempo (control.h) ───
 *
 * VENTANA del PWM. La resistencia se conmuta por SSR de cruce por cero, que no
 * tiene desgaste mecánico, así que la ventana puede ser corta. 60 s frente a
 * una planta térmica de varios minutos de constante de tiempo deja un rizado
 * despreciable. Con un relé mecánico este valor tendría que ser de minutos.
 *
 * MIN_MS es la zona muerta en los extremos: por debajo, el pulso no calienta
 * nada medible pero sí cuenta como conmutación y calienta el propio SSR. */
#define CONTROL_PWM_VENTANA_MS  60000UL   // ventana del ciclo de trabajo
#define CONTROL_PWM_MIN_MS       2000UL   // < 2 s se redondea a 0 % (y su simétrico a 100 %)

/* GANANCIAS POR DEFECTO — PROVISIONALES, sin sintonizar.
 *
 * Kp = 0,15 equivale a una banda proporcional de 1/0,15 ≈ 6,7 °C: la salida
 * llega al 100 % cuando la cama está 6,7 °C por debajo del setpoint. Es un
 * valor conservador de arranque, NO el resultado de sintonizar nada.
 *
 * Ki y Kd arrancan en CERO a propósito. Un integrador con ganancia inventada
 * acumula error durante el calentamiento inicial y produce un sobrepico que,
 * con el grano dentro y el límite de Cenicafé en 50 °C, no es un problema
 * académico. Los tres valores salen del ENSAYO DE ESCALÓN con el secador
 * vacío ('step:' por serial) y se cargan con 'pid:'. Hasta entonces el
 * controlador es proporcional puro y el firmware lo reporta como PROVISIONAL. */
#define CONTROL_PID_KP_DEFAULT   0.15f
#define CONTROL_PID_KI_DEFAULT   0.0f
#define CONTROL_PID_KD_DEFAULT   0.0f
#define CONTROL_PID_D_FILTRO     0.2f     // filtro de la derivada (0..1; 1 = sin filtrar)
#define CONTROL_STEP_MAX_MIN     240      // tope de duración del ensayo de escalón (4 h)

// ── OTA (Over-The-Air update) ─────────────────────────────────
#define OTA_HTTP_TIMEOUT_MS      5000
#define OTA_DOWNLOAD_TIMEOUT_MS 60000

// ── Serial ────────────────────────────────────────────────────
#define SERIAL_BAUD_RATE 115200

// ── Debug condicional ─────────────────────────────────────────
#ifdef SISCAN_DEBUG
  #define DBG(fmt, ...) Serial.printf("[DBG] " fmt "\n", ##__VA_ARGS__)
#else
  #define DBG(fmt, ...)
#endif

#endif // DRYER_CONFIG_H
