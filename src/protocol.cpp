#include "protocol.h"
#include <Preferences.h>

// Banda de histéresis alrededor del setpoint para el calefactor.
// +/-1.5°C evita ciclos de encendido/apagado demasiado frecuentes en el SSR.
#define HEATER_HYSTERESIS_C 1.5f

/* ⚠ Esta tabla ES el diseño experimental. Cambiarla cambia la tesis:
 * cualquier ajuste debe aprobarlo el investigador y replicarse en la API, en
 * el panel y en el documento de la propuesta.
 *
 * A y B se corren AMBOS sin calefacción y sin ventilación forzada: la única
 * variable entre ellos es DÓNDE se seca el café — A al aire libre, B dentro
 * del secador solar. Por eso los dos van con allowsHeater/allowsFan en false.
 *
 * Antes B tenía targetTempC = 40.0f y heredaba la histéresis del calefactor,
 * igual que C: la ventana "diurna" se abrió el 26,8 % del tiempo en el lote
 * real (59 h de 221) y, con la cama a 22,6 °C de media contra un umbral de
 * 38,5 °C, la resistencia habría estado encendida prácticamente todas esas
 * horas. No ocurrió únicamente porque el equipo se operó sin actuadores. */
static const ProtocolSettings PROTOCOLS[4] = {
    // label            targetTempC  automated  daytimeOnly  allowsHeater  allowsFan
    { "A Tradicional",   0.0f,        false,     false,       false,        false },  // al aire libre: no hay nada que accionar
    { "B Solar",         0.0f,        false,     false,       false,        false },  // dentro del secador, pasivo
    { "C Continuo 40C",  40.0f,       true,      false,       true,         true  },
    { "D Continuo 48C",  48.0f,       true,      false,       true,         true  },
};

ProtocolSettings protocolGetSettings(DryingProtocol p) {
    return PROTOCOLS[static_cast<uint8_t>(p)];
}

const char* protocolLabel(DryingProtocol p) {
    return PROTOCOLS[static_cast<uint8_t>(p)].label;
}

DryingProtocol protocolNext(DryingProtocol p) {
    uint8_t next = (static_cast<uint8_t>(p) + 1) % 4;
    return static_cast<DryingProtocol>(next);
}

bool protocolIsDaytimeWindow(float tempExteriorC) {
    return tempExteriorC >= PROTOCOL_DAYTIME_TEMP_THRESHOLD_C;
}

ActuatorThresholds protocolResolveThresholds(DryingProtocol p,
                                              const SensorReadings& r,
                                              bool& autoModeOut) {
    ProtocolSettings s = protocolGetSettings(p);
    ActuatorThresholds t;

    bool activeNow = s.automated;
    if (activeNow && s.daytimeOnly) {
        activeNow = protocolIsDaytimeWindow(r.tempExterior);
    }
    autoModeOut = activeNow;

    if (!activeNow) {
        // Sin control: deja los umbrales en un estado inerte. main.cpp no
        // llamará actuatorsAutoControl() cuando autoModeOut es false, pero
        // se devuelven valores seguros por si se consulta de todas formas
        // (allowHeater/allowFan quedan en false por el constructor).
        return t;
    }

    // Permisos explícitos del protocolo. actuatorsAutoControl() no enciende
    // nada cuyo permiso sea false, pase lo que pase con las temperaturas.
    t.allowHeater = s.allowsHeater;
    t.allowFan    = s.allowsFan;

    // Calefactor: histéresis simétrica alrededor del setpoint del protocolo.
    t.heaterOnThreshold  = s.targetTempC - HEATER_HYSTERESIS_C;
    t.heaterOffThreshold = s.targetTempC + HEATER_HYSTERESIS_C;

    // Ventiladores: "flujo de aire forzado" para TODOS los protocolos
    // automatizados mientras están activos (documento: encendido/apagado
    // según protocolo, no según temperatura). Se logra fijando el umbral de
    // encendido muy por debajo de cualquier lectura real, de modo que
    // actuatorsAutoControl() los mantiene encendidos todo el tiempo que
    // autoModeOut sea true.
    t.fanOnThreshold  = -100.0f;
    t.fanOffThreshold = -100.0f;

    return t;
}

// ── Persistencia ────────────────────────────────────────────────
void protocolSaveActive(DryingProtocol p) {
    Preferences prefs;
    prefs.begin("dryer_p", false);
    prefs.putUChar("active", static_cast<uint8_t>(p));
    prefs.end();
    Serial.printf("[Protocol] Guardado en NVS: %s\n", protocolLabel(p));
}

DryingProtocol protocolLoadActive() {
    Preferences prefs;
    prefs.begin("dryer_p", true);
    uint8_t raw = prefs.getUChar("active", static_cast<uint8_t>(DryingProtocol::A_TRADITIONAL));
    prefs.end();
    if (raw > 3) raw = 0;  // valor corrupto -> fallback seguro (protocolo A)
    return static_cast<DryingProtocol>(raw);
}
