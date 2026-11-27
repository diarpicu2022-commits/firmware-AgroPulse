#ifndef DRYER_ACTUATORS_H
#define DRYER_ACTUATORS_H

#include <Arduino.h>
#include "../include/config.h"
#include "sensors.h"

// PCB rev. C: 3 canales de potencia —ventiladores, calefactor y luces
// incandescentes— conmutados por módulos SSR externos, excitados desde un
// ULN2803A (U2). El cuarto canal desapareció al reasignar GPIO17 al TX del
// PZEM; el firmware nunca lo usó.
//
// ⚠ POLARIDAD: el ULN2803A es un driver Darlington de colector abierto. Un
// HIGH en su entrada satura el transistor y hunde la corriente del LED del
// SSR, así que **HIGH enciende**. El montaje anterior, con módulo de relés
// mecánicos, era al revés. Invertir esto deja los tres canales encendidos en
// reposo, con el calefactor de 1500 W entre ellos.
#define ACT_ACTIVE_LOW false
#define MAX_ACTUADORES 3

struct Actuador {
    char  nombre[32];
    char  tipo[16];    // FAN | HEATER | LIGHT
    int   pin;
    bool  estado;
    bool  activeLow;          // true = LOW activa el relé
    bool  conectado;          // false = canal del módulo sin cablear todavía
    int   backendId;          // ID asignado por el backend (0 = sin configurar)
    unsigned long lastManualToggleMs; // millis() del último toggle manual (Core 1)
};

extern Actuador actuadores[MAX_ACTUADORES];
extern int      NUM_ACTUADORES;      // cantidad activa en tiempo de ejecución

struct ActuatorState {
    bool fan;
    bool heater;
    bool light;
    ActuatorState() : fan(false), heater(false), light(false) {}
};

struct ActuatorThresholds {
    float fanOnThreshold;
    float fanOffThreshold;
    float heaterOnThreshold;
    float heaterOffThreshold;

    /* Permisos por protocolo. Van explícitos y NO se deducen del setpoint,
     * porque deducirlos fue justo el error: el protocolo B (solar) llevaba
     * setpoint de 40 °C "heredado" de C, y la histéresis común encendía el
     * calefactor en cuanto la cama bajaba de 38,5 °C. Un protocolo solar que
     * calienta con resistencia deja de ser solar y arruina la comparación.
     *
     * Por defecto DENEGADO: si alguien añade un protocolo y olvida rellenar
     * esto, el fallo es "no calienta", no "calienta cuando no debe". */
    bool allowHeater;
    bool allowFan;

    ActuatorThresholds() :
        fanOnThreshold(DEFAULT_FAN_ON_THRESHOLD),
        fanOffThreshold(DEFAULT_FAN_OFF_THRESHOLD),
        heaterOnThreshold(DEFAULT_HEATER_ON_THRESHOLD),
        heaterOffThreshold(DEFAULT_HEATER_OFF_THRESHOLD),
        allowHeater(false),
        allowFan(false) {}
};

// Pone los 3 canales SSR en reposo. Llamar de PRIMERO en setup(), antes
// de WiFi/OLED/NVS: hasta que un pin no se declara OUTPUT queda flotante y el
// relé puede engancharse solo.
void          actuatorsSafeBoot();
void          actuatorsInit();
void          actuatorsLoadDynamic();  // carga NVS → array
void          actuatorsSetupGPIO();    // aplica pinMode según array actual
void          actuatorsApply(int idx);
// Control automático de temperatura. thresholds normalmente los recalcula
// protocol.cpp según el protocolo activo (A/B/C/D) antes de llamar aquí.
void          actuatorsAutoControl(const SensorReadings& readings,
                                   const ActuatorThresholds& thresholds,
                                   ActuatorState& state);
// Refresco del PWM por tiempo del calefactor (estrategia PID y ensayo de
// escalón). Se llama en CADA vuelta de loop(); en On-Off no hace nada.
// Solo puede encender si actuatorsAutoControl() concedió permiso en su
// último ciclo: la seguridad se evalúa allí y aquí solo se obedece.
void          actuatorsHeaterTick();
void          actuatorsReset();
ActuatorState actuatorsGetState();
void          actuatorsPrintStatus();
// Suma la potencia nominal (W) de todos los actuadores que están ON ahora mismo.
// FAN = FAN_NOMINAL_POWER_W, HEATER = HEATER_NOMINAL_POWER_W (config.h)
float         actuatorsGetPowerW();

#endif // DRYER_ACTUATORS_H
