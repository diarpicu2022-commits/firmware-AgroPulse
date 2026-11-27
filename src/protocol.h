#ifndef DRYER_PROTOCOL_H
#define DRYER_PROTOCOL_H

/*
 * protocol.h — Máquina de estados de protocolos de secado
 *
 * Implementa los 4 protocolos comparados en la propuesta de tesis:
 *   A — Tradicional (control): secado al aire libre, sin equipos. El ESP32
 *       solo registra el ambiente exterior; no hay nada que accionar.
 *   B — Solar: dentro del secador, SIN calefacción. La variable frente a A es
 *       el recinto (efecto invernadero), no el aporte de calor.
 *   C — Continuo templado: 40°C, operación 24/7 (calefactor nocturno).
 *   D — Continuo rápido: 48°C, operación 24/7, flujo de aire máximo.
 *
 * El calefactor y el ventilador se habilitan por protocolo de forma EXPLÍCITA
 * (allowsHeater / allowsFan). Antes se deducían del setpoint, y por eso B
 * arrastraba los 40 °C de C y encendía la resistencia: un "solar" que calienta
 * con resistencia no es solar, y la comparación de tiempo y consumo queda
 * inservible.
 *
 * SRP: este módulo solo decide QUÉ setpoint y modo aplican. La ejecución
 * (encender relés) sigue siendo responsabilidad de actuators.cpp.
 */

#include <Arduino.h>
#include "sensors.h"
#include "actuators.h"
#include "../include/config.h"

enum class DryingProtocol : uint8_t {
    A_TRADITIONAL = 0,   // patio/invernadero simple — línea base, sin control automático
    B_SOLAR_DAYTIME,     // solar diurno controlado — 40°C, solo de día
    C_CONTINUOUS_WARM,   // continuo día-noche — 40°C
    D_CONTINUOUS_FAST,   // continuo día-noche — 48°C, flujo máximo
};

struct ProtocolSettings {
    const char* label;        // etiqueta corta para el HMI OLED (max ~14 chars)
    float       targetTempC;  // setpoint de la cama de café (solo si allowsHeater)
    bool        automated;    // false = sin control automático, solo registro
    bool        daytimeOnly;  // true = se apaga fuera de la ventana solar
    bool        allowsHeater; // false = el calefactor NUNCA se enciende en este protocolo
    bool        allowsFan;    // false = el ventilador NUNCA se enciende en este protocolo
};

// Umbral de temperatura exterior usado como heurística de "ventana diurna"
// para el protocolo B (documento: apagado automático bajo ~25°C ambiente).
#define PROTOCOL_DAYTIME_TEMP_THRESHOLD_C 25.0f

ProtocolSettings   protocolGetSettings(DryingProtocol p);
DryingProtocol      protocolNext(DryingProtocol p);       // ciclo A→B→C→D→A (menú OLED)
const char*          protocolLabel(DryingProtocol p);
bool                 protocolIsDaytimeWindow(float tempExteriorC);

// Persistencia en NVS: sobrevive a reinicios/cortes de energía durante un
// secado de varios días. Namespace propio ("dryer_p"), independiente del
// de sensores/actuadores.
void            protocolSaveActive(DryingProtocol p);
DryingProtocol  protocolLoadActive();  // devuelve A_TRADITIONAL si no hay nada guardado

// Resuelve los umbrales de histéresis para actuatorsAutoControl() según el
// protocolo activo y la lectura actual. autoModeOut indica si el loop debe
// invocar actuatorsAutoControl() en absoluto (false para protocolo A o
// cuando B está fuera de la ventana diurna).
ActuatorThresholds protocolResolveThresholds(DryingProtocol p,
                                              const SensorReadings& r,
                                              bool& autoModeOut);

#endif // DRYER_PROTOCOL_H
