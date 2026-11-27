# SISCAN Firmware v2.0 — ESP32

Firmware para el microcontrolador ESP32-WROOM-32D que actúa como nodo de campo del sistema SISCAN.

---

## Estructura

```
firmware/
├── platformio.ini         ← Configuración PlatformIO (dependencias, board)
├── include/
│   └── config.h           ← Todos los pines, umbrales y parámetros de red
└── src/
    ├── main.cpp           ← Punto de entrada (setup + loop)
    ├── sensors.h / .cpp   ← DHT por el mux 74HC4051 + sonda de humedad de grano
    ├── energy.h / .cpp    ← PZEM-004T (AC, Modbus) e INA219 (riel DC, I2C)
    ├── control.h / .cpp   ← Estrategia de temperatura: On-Off, PID, escalon
    ├── protocol.h / .cpp  ← Protocolos A/B/C/D y sus permisos de actuador
    ├── actuators.h / .cpp ← 3 canales SSR via ULN2803A (activos en HIGH)
    ├── comm.h / .cpp      ← WiFi-HTTP al backend + fallback Serial
    └── display.h / .cpp   ← Pantalla OLED SSD1306
```

---

## Hardware conectado — PCB rev. C

Mapa verificado contra la netlist del PCB el 2026-09-08. La comprobación no es
manual: `scripts/verificar_pines_vs_pcb.py` lee los `#define` de `config.h` y
los pads de `U1` en `secador_cafe.kicad_pcb` y falla si alguno no coincide.

```bash
python scripts/verificar_pines_vs_pcb.py
```

| GPIO | Net del PCB | Función |
|---:|---|---|
| 2 | `LED_STATUS` | LED integrado del ESP32 |
| 4 | `DHT_BUS` | Línea común de los DHT, a través del 74HC4051 |
| 5 | `MUX_S0` | Selección de canal del mux, bit 0 |
| 13 | `BTN_DOWN` | Pulsador «abajo» |
| 14 | `MUX_S1` | Selección de canal, bit 1 |
| 15 | `MUX_S2` | Selección de canal, bit 2 |
| 16 | `SSR_HEAT_2` | Canal 3 SSR — luces incandescentes |
| 17 | `PZEM_CMD` | TX hacia los PZEM (Modbus) |
| 21 / 22 | `I2C_SDA` / `I2C_SCL` | OLED SSD1306 (0x3C) e INA219 (0x40) |
| 25 | `BTN_UP` | Pulsador «arriba» |
| 26 | `SSR_FAN` | Canal 1 SSR — ventiladores |
| 27 | `SSR_HEAT_1` | Canal 2 SSR — calefactor |
| 32 | `BTN_SEL` | Pulsador «seleccionar» |
| 33 | `BTN_BACK` | Pulsador «atrás» |
| 34 | `ADC_HUM` | Sonda de humedad del grano (solo entrada) |
| 35 | `PZEM_RSP` | RX de los PZEM, por divisor R10/R11 (solo entrada) |

### Sensores por multiplexor

Los DHT **no son un bus**: su protocolo de un hilo no tiene direccionamiento, y
varios sensores en la misma línea colisionan. El `74HC4051` (U3) conmuta uno a
la vez. Un solo pull-up de 4,7 kΩ en el lado común.

| Canal | Conector | Sensor | Tipo que reporta |
|---|---|---|---|
| Y0 | `J_DHT1` | DHT22 | `TEMPERATURE_CAMA_INFERIOR` / `HUMIDITY_…` |
| Y1 | `J_DHT2` | DHT22 | `TEMPERATURE_CAMA_SUPERIOR` / `HUMIDITY_…` |
| Y2 | `J_DHT3` | DHT22 | `TEMPERATURE_TOPE` / `HUMIDITY_TOPE` |
| Y3 | `J_DHT4` | DHT22 | `TEMPERATURE_SALIDA_AIRE` / `HUMIDITY_…` |
| Y4 | `J_DHT5` | — | libre |
| Y5 | `J_DHT6` | DHT11 | `TEMPERATURE_EXTERIOR` / `HUMIDITY_EXTERIOR` |

Son los cinco puntos de medida que compromete la propuesta aprobada: exterior,
tope, dos en la cama y salida de aire. Y4, Y6 e Y7 quedan para expansión.

### Medición de energía

| Instrumento | Dónde | Interfaz |
|---|---|---|
| PZEM-004T v3.0 `0x01` | Línea AC total | Modbus-RTU, UART2 |
| PZEM-004T v3.0 `0x02` | Rama del calefactor | mismo bus |
| INA219 `0x40` | Riel DC del PCB | I2C, compartido con el OLED |

⚠ **Los dos números no se suman.** El consumo DC ya está dentro del total que
mide el PZEM, medido del otro lado de la fuente AC-DC: el INA219 desglosa, no
agrega.

⚠ **Los PZEM salen de fábrica en la dirección `0xF8` y se pisarían en el bus.**
Hay que grabarles la dirección **de uno en uno**, con el otro desconectado:

```
pzem:addr 1     # línea total
pzem:addr 2     # rama del calefactor
```

### Actuadores — polaridad

Los tres canales pasan por un **ULN2803A** (U2), que es un driver Darlington de
colector abierto: un HIGH en su entrada satura el transistor y hunde la
corriente del LED del SSR. **HIGH enciende.** El montaje anterior, con módulo
de relés mecánicos, era al revés; invertirlo dejaría los tres canales
encendidos en reposo, con el calefactor de 1500 W entre ellos.

### Comandos serie de energía

```
energia          # lecturas de los dos PZEM y del INA219
energia:reset    # pone los acumuladores a cero (opcional, ver energy.h)
pzem:addr <1|2>  # graba la dirección Modbus — UN SOLO módulo conectado
```

### Sobre la LilyGO T-Call (SIM800L) — evaluada y descartada

La propuesta aprobada nombraba una LilyGO T-Call por su conectividad GSM. Se
migró el firmware, se comprobó que compilaba y **se descartó**: el SIM800L es
solo 2G, y en Nariño el 2G está apagado (Tigo a nivel nacional desde el
1-nov-2022; Movistar incluyó a Nariño en la Fase 1 de oct-2024). Además dejaba
el diseño con cero pines de margen. El análisis completo está en
`PROGRESO_SESION.md`, sesión 15.

Si en el futuro hace falta celular, el sucesor es un **SIM7000G**
(LTE-M/NB-IoT + GNSS), no un SIM800L.

---

## Inicio rápido

1. Editar `include/config.h` — cambiar `WIFI_SSID`, `WIFI_PASSWORD` y `BACKEND_HOST`
2. Conectar el ESP32 por USB
3. Compilar y flashear:

```bash
cd firmware
pio run --target upload
```

4. Monitorear:

```bash
pio device monitor --baud 115200
```

---

## Comunicación con el backend

El firmware envía las lecturas en formato JSON:

```
POST http://<BACKEND_HOST>:8080/api/readings
Content-Type: application/json

{"device_id":"ESP32-AP-001","temp_interior":24.1,"temp_exterior":18.5,"humidity":68.0,"soil_moisture":52.7}
```

Si WiFi no está disponible, los datos se envían por Serial USB (fallback automático).

---

## Comandos de control (enviados desde el backend o monitor Serial)

| Comando | Acción |
|---------|--------|
| `PUMP:ON` / `PUMP:OFF` | Control manual de la bomba |
| `FAN:ON` / `FAN:OFF` | Control manual del ventilador |
| `HEAT:ON` / `HEAT:OFF` | Control del calefactor |
| `DOOR:ON` / `DOOR:OFF` | Apertura/cierre de puerta |
| `AUTO:ON` / `AUTO:OFF` | Activar/desactivar control automático |
| `PUMP_ON:30` | Cambiar umbral ON de la bomba (en %) |
| `FAN_ON:28` | Cambiar umbral ON del ventilador (en °C) |
| `STATUS` | Ver estado actual |
| `RESET` | Apagar todos los actuadores |

---

## Arquitectura — Principios aplicados

**Separación de responsabilidades (SRP):** cada archivo `.cpp` tiene una única tarea.  
**Abstracción:** `main.cpp` solo orquesta — no conoce los detalles de hardware.  
**Fallback:** si WiFi falla, la comunicación cae automáticamente a Serial USB.  
**Configuración centralizada:** todos los pines y umbrales en `config.h`.

---

*SISCAN — Universidad Cooperativa de Colombia, Pasto, Nariño*
