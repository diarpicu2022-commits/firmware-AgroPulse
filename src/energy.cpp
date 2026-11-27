#include "energy.h"
#include <Wire.h>

// ── Estado ────────────────────────────────────────────────────
static HardwareSerial s_pzemSerial(2);      // UART2, remapeado a 17/35
static PzemReading    s_total, s_heater;
static DcReading      s_dc;
static bool           s_pzemOk = false;
static bool           s_inaOk  = false;
static unsigned long  s_lastDcMs = 0;

// ── Modbus-RTU: CRC16 ─────────────────────────────────────────
static uint16_t crc16(const uint8_t* buf, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : (crc >> 1);
    }
    return crc;
}

// Envía una trama y espera `expect` bytes. Devuelve los recibidos.
static int pzemTx(const uint8_t* req, size_t len, uint8_t* resp, size_t expect) {
    while (s_pzemSerial.available()) s_pzemSerial.read();   // limpia residuos
    s_pzemSerial.write(req, len);
    s_pzemSerial.flush();

    size_t got = 0;
    unsigned long t0 = millis();
    while (got < expect && millis() - t0 < PZEM_TIMEOUT_MS) {
        if (s_pzemSerial.available()) resp[got++] = s_pzemSerial.read();
    }
    if (got != expect) return got;

    uint16_t crc = crc16(resp, expect - 2);
    if ((crc & 0xFF) != resp[expect - 2] || (crc >> 8) != resp[expect - 1])
        return -1;                                          // CRC malo
    return got;
}

/* Lee los 10 registros de medida de un PZEM (función 0x04, desde 0x0000).
 *
 * Mapa del PZEM-004T v3.0:
 *   0x0000 tensión      ×0.1  V
 *   0x0001 corriente    ×0.001 A  (32 bits, 0x0001 bajo + 0x0002 alto)
 *   0x0003 potencia     ×0.1  W   (32 bits)
 *   0x0005 energía      ×1    Wh  (32 bits)
 *   0x0007 frecuencia   ×0.1  Hz
 *   0x0008 factor de potencia ×0.01
 */
static bool pzemRead(uint8_t addr, PzemReading& out) {
    uint8_t req[8] = { addr, 0x04, 0x00, 0x00, 0x00, 0x0A, 0, 0 };
    uint16_t c = crc16(req, 6);
    req[6] = c & 0xFF;
    req[7] = c >> 8;

    uint8_t resp[25];
    if (pzemTx(req, 8, resp, 25) != 25) return false;
    if (resp[0] != addr || resp[1] != 0x04) return false;

    auto u16 = [&](int i) -> uint32_t {
        return ((uint32_t)resp[3 + i * 2] << 8) | resp[4 + i * 2];
    };
    // Los de 32 bits llegan con la palabra BAJA primero.
    auto u32 = [&](int lo, int hi) -> uint32_t {
        return ((uint32_t)u16(hi) << 16) | u16(lo);
    };

    float v = u16(0) * 0.1f;
    if (v < PZEM_VOLTAGE_MIN_V || v > PZEM_VOLTAGE_MAX_V) return false;

    out.voltage     = v;
    out.current     = u32(1, 2) * 0.001f;
    out.power       = u32(3, 4) * 0.1f;
    out.energy      = u32(5, 6) * 0.001f;      // Wh → kWh
    out.frequency   = u16(7) * 0.1f;
    out.powerFactor = u16(8) * 0.01f;
    out.valid       = true;
    return true;
}

// Reset del acumulador de energía del módulo (función propietaria 0x42).
static bool pzemResetEnergy(uint8_t addr) {
    uint8_t req[4] = { addr, 0x42, 0, 0 };
    uint16_t c = crc16(req, 2);
    req[2] = c & 0xFF;
    req[3] = c >> 8;
    uint8_t resp[4];
    return pzemTx(req, 4, resp, 4) == 4;
}

// ── INA219 ────────────────────────────────────────────────────
static bool inaWrite(uint8_t reg, uint16_t val) {
    Wire.beginTransmission(INA219_ADDR);
    Wire.write(reg);
    Wire.write(val >> 8);
    Wire.write(val & 0xFF);
    return Wire.endTransmission() == 0;
}

static bool inaRead(uint8_t reg, uint16_t& val) {
    Wire.beginTransmission(INA219_ADDR);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom((uint8_t)INA219_ADDR, (uint8_t)2) != 2) return false;
    val = ((uint16_t)Wire.read() << 8) | Wire.read();
    return true;
}

/* Configuración del INA219 — registro 0x00 = 0x0EEF:
 *
 *   bit13    BRNG = 0  → fondo de escala de bus 16 V. El riel es de 5 V, y el
 *                        LSB son 4 mV en cualquiera de los dos rangos.
 *   bit12-11 PGA  = 01 → ±80 mV. Con el shunt de 0,1 Ω son ±0,8 A.
 *                        NO se usa el rango de ±40 mV: daría ±0,4 A y los
 *                        picos de transmisión WiFi rozan ese techo, así que
 *                        recortaría justo en lo que interesa medir.
 *   bit10-7  BADC = 1101 → 12 bits, 32 muestras promediadas (17 ms)
 *   bit6-3   SADC = 1101 → ídem en el shunt. El promediado importa: la señal
 *                          es de pocos milivoltios.
 *   bit2-0   MODE = 111  → continuo, shunt y bus
 *
 * No se usa el registro de calibración del chip: la corriente se calcula aquí
 * desde la caída en el shunt, que es más transparente y no depende de un LSB
 * elegido a ojo. */
static bool inaConfigure() {
    return inaWrite(0x00, 0x0EEF);
}

static bool inaReadValues(DcReading& out, float dtSeconds) {
    uint16_t rawShunt = 0, rawBus = 0;
    if (!inaRead(0x01, rawShunt)) return false;
    if (!inaRead(0x02, rawBus))   return false;

    int16_t shunt = (int16_t)rawShunt;              // LSB = 10 µV, con signo
    float shuntV  = shunt * 10e-6f;
    float busV    = (float)(rawBus >> 3) * 0.004f;  // LSB = 4 mV, alineado a 3

    if (busV * 1000.0f < INA219_PRESENT_MIN_MV) return false;

    out.busVoltage = busV;
    out.current    = shuntV / INA219_SHUNT_OHMS;
    if (out.current < 0.0f) out.current = 0.0f;     // sentido único de consumo
    out.power      = out.busVoltage * out.current;
    if (dtSeconds > 0.0f && dtSeconds < 600.0f)
        out.energyWh += out.power * dtSeconds / 3600.0f;
    out.valid = true;
    return true;
}

// ── API ───────────────────────────────────────────────────────
void energyInit() {
    s_pzemSerial.begin(PZEM_BAUD, SERIAL_8N1, PIN_PZEM_RX, PIN_PZEM_TX);
    s_pzemSerial.setTimeout(PZEM_TIMEOUT_MS);

    // El bus I2C ya lo abre el display; aquí solo se configura el INA219.
    s_inaOk = inaConfigure();
    Serial.printf("[Energy] INA219 en 0x%02X: %s\n",
                  INA219_ADDR, s_inaOk ? "presente" : "SIN RESPUESTA");

    PzemReading tmp;
    bool a = pzemRead(PZEM_ADDR_TOTAL, tmp);
    bool b = pzemRead(PZEM_ADDR_HEATER, tmp);
    s_pzemOk = a || b;
    Serial.printf("[Energy] PZEM total(0x%02X)=%s  calefactor(0x%02X)=%s\n",
                  PZEM_ADDR_TOTAL, a ? "OK" : "--",
                  PZEM_ADDR_HEATER, b ? "OK" : "--");
    if (!s_pzemOk) {
        Serial.println("[Energy] Ningun PZEM responde. Si son nuevos, vienen en "
                       "0xF8: grabales la direccion de UNO EN UNO con 'pzem:addr'.");
    }
    s_lastDcMs = millis();
}

void energyTick() {
    PzemReading t, h;
    if (pzemRead(PZEM_ADDR_TOTAL, t))  { s_total  = t; s_pzemOk = true; }
    else                                 s_total.valid = false;
    if (pzemRead(PZEM_ADDR_HEATER, h)) { s_heater = h; }
    else                                 s_heater.valid = false;

    unsigned long now = millis();
    float dt = (now - s_lastDcMs) / 1000.0f;
    s_lastDcMs = now;
    DcReading d = s_dc;                 // conserva la energía acumulada
    if (inaReadValues(d, dt)) { s_dc = d; s_inaOk = true; }
    else                        s_dc.valid = false;
}

PzemReading energyGetTotal()  { return s_total; }
PzemReading energyGetHeater() { return s_heater; }
DcReading   energyGetDc()     { return s_dc; }
bool        energyPzemPresent() { return s_pzemOk; }
bool        energyInaPresent()  { return s_inaOk; }

void energyResetAccumulators() {
    bool a = pzemResetEnergy(PZEM_ADDR_TOTAL);
    bool b = pzemResetEnergy(PZEM_ADDR_HEATER);
    s_dc.energyWh = 0.0f;
    Serial.printf("[Energy] Acumuladores a cero — PZEM total:%s calefactor:%s, DC:OK\n",
                  a ? "OK" : "--", b ? "OK" : "--");
}

bool energySetPzemAddress(uint8_t nueva) {
    if (nueva < 0x01 || nueva > 0xF7) {
        Serial.println("[Energy] Direccion fuera de rango (0x01-0xF7).");
        return false;
    }
    // 0x06 = escribir un registro; 0x0002 es el registro de dirección.
    // Se envía a 0xF8 (broadcast), así que SOLO puede haber un modulo en el bus.
    uint8_t req[8] = { 0xF8, 0x06, 0x00, 0x02, 0x00, nueva, 0, 0 };
    uint16_t c = crc16(req, 6);
    req[6] = c & 0xFF;
    req[7] = c >> 8;
    uint8_t resp[8];
    bool ok = pzemTx(req, 8, resp, 8) == 8;
    Serial.printf("[Energy] Grabar direccion 0x%02X: %s\n",
                  nueva, ok ? "OK" : "sin respuesta");
    return ok;
}

void energyPrintStatus() {
    Serial.println("[Energy] ─────────────────────────────");
    auto pr = [](const char* n, const PzemReading& r) {
        if (!r.valid) { Serial.printf("  %-12s: sin respuesta\n", n); return; }
        Serial.printf("  %-12s: %.1f V  %.3f A  %.1f W  FP %.2f  %.1f Hz  %.3f kWh\n",
                      n, r.voltage, r.current, r.power, r.powerFactor,
                      r.frequency, r.energy);
    };
    pr("AC total", s_total);
    pr("AC calefac", s_heater);
    if (s_dc.valid)
        Serial.printf("  %-12s: %.2f V  %.3f A  %.2f W  %.2f Wh\n",
                      "DC placa", s_dc.busVoltage, s_dc.current,
                      s_dc.power, s_dc.energyWh);
    else
        Serial.printf("  %-12s: sin respuesta\n", "DC placa");
    Serial.println("  (el consumo DC ya esta DENTRO del total AC: no sumar)");
}
