#ifndef DRYER_CONTROL_H
#define DRYER_CONTROL_H

/*
 * control.h — Estrategia de control de temperatura, separada del accionamiento
 *
 * La propuesta aprobada promete explícitamente: «Implementación y prueba de
 * algoritmos de control de temperatura candidatos (PID y On-Off)» y
 * «Comparación de algoritmos de control (PID vs. On-Off) y selección del más
 * adecuado». Este módulo es esa promesa.
 *
 * ── Qué NO hace este módulo ─────────────────────────────────────────────────
 *
 * No enciende nada. Devuelve una DEMANDA (¿debería estar encendido el
 * calefactor en este instante?) y actuators.cpp decide si la obedece.
 *
 * Esa frontera es deliberada y no se debe cruzar. Toda la cadena de seguridad
 * —corte a 50 °C, fail-safe por sonda caída, permisos allowHeater/allowFan del
 * protocolo— vive en actuatorsAutoControl() y sigue teniendo la última palabra.
 * Un controlador nuevo mal sintonizado puede pedir 100 % de potencia; lo que no
 * puede es saltarse un límite de seguridad, porque no tiene acceso al relé.
 *
 * ── Las tres estrategias ────────────────────────────────────────────────────
 *
 *   ONOFF           Histéresis simétrica alrededor del setpoint. Es el
 *                   comportamiento que el equipo ya tenía; se movió aquí sin
 *                   cambiarlo para que la comparación sea contra el original y
 *                   no contra una reimplementación.
 *
 *   PID             Salida continua 0–100 % convertida a tiempo de encendido
 *                   por ventana (ver abajo).
 *
 *   CARACTERIZACION Lazo ABIERTO: mantiene un ciclo de trabajo fijo durante un
 *                   número de minutos y registra la respuesta. Es el ensayo de
 *                   escalón con el que se identifica la planta térmica y se
 *                   calculan las ganancias del PID. Se corre CON EL SECADOR
 *                   VACÍO — con café dentro no se puede, porque la evaporación
 *                   es una carga térmica variable que contamina el modelo.
 *
 * ── Por qué PWM por tiempo y no analógico ───────────────────────────────────
 *
 * La resistencia es de 1500 W en 120 V AC conmutada por SSR (PCB rev. C). Un
 * SSR de cruce por cero no tiene desgaste mecánico y no puede modular tensión:
 * la única forma de entregar una potencia fraccionaria es encender durante una
 * fracción de una ventana de tiempo. Con una ventana de 60 s y una planta
 * térmica cuya constante de tiempo son minutos, el rizado es despreciable.
 *
 * Con un relé mecánico esto habría sido inaceptable —60 conmutaciones por hora
 * lo destruyen en semanas—, y por eso el tipo de actuador condiciona el
 * algoritmo. Es la clase de detalle que conviene dejar escrito.
 */

#include <Arduino.h>

enum class ControlStrategy : uint8_t {
    ONOFF = 0,
    PID,
    CARACTERIZACION,
};

struct ControlGains {
    float kp;   // % de ciclo por °C de error
    float ki;   // % de ciclo por (°C · s)
    float kd;   // % de ciclo por (°C / s)
    bool  sintonizado;   // false = valores provisionales, sin ensayo de escalón
};

/* Instrumentación. Se llena en cada cálculo y es lo que hace posible COMPARAR
 * las dos estrategias con números en vez de con impresiones: sin registrar
 * error, ciclo de trabajo y conmutaciones, «el PID va mejor» no es un
 * resultado. */
struct ControlMetrics {
    float  setpoint;         // °C
    float  medida;           // °C — temperatura de control usada
    float  error;            // °C — setpoint − medida
    float  duty;             // 0..1 — ciclo de trabajo pedido
    float  termP, termI, termD;   // aportes de cada término (solo PID)
    uint32_t conmutaciones;  // encendidos del calefactor desde el último reset
    uint32_t segundosOn;     // tiempo acumulado con el calefactor encendido
    bool   ventanaActiva;    // estado instantáneo del PWM por tiempo
};

void            controlInit();                       // carga estrategia y ganancias de NVS
ControlStrategy controlGetStrategy();
void            controlSetStrategy(ControlStrategy s, bool persistir = true);
const char*     controlStrategyLabel(ControlStrategy s);

ControlGains    controlGetGains();
void            controlSetGains(float kp, float ki, float kd, bool sintonizado);

/* Demanda de calefactor. La llama actuatorsAutoControl() a cadencia de sensor
 * (10 s). `estadoActual` es el estado real del relé, necesario para la
 * histéresis del On-Off y para la transferencia sin salto al cambiar de
 * estrategia. Devuelve si el calefactor DEBERÍA estar encendido ahora. */
bool controlHeaterDemand(float tempControl, float setpoint,
                         float onThreshold, float offThreshold,
                         bool estadoActual);

/* Refresco rápido de la ventana PWM. Se llama en cada vuelta de loop(), no
 * cada 10 s: es lo que le da resolución al ciclo de trabajo. Devuelve el
 * estado que debería tener el calefactor en este milisegundo.
 * En ONOFF devuelve siempre la última demanda, sin modular. */
bool controlHeaterWindowNow();

/* Ensayo de escalón para identificar la planta. duty en 0..1, duración en
 * minutos. Al terminar vuelve solo a la estrategia anterior y deja el
 * calefactor apagado. */
void controlStartStep(float duty, uint16_t minutos);
bool controlStepRunning();
void controlAbortStep();

ControlMetrics controlGetMetrics();
void           controlResetMetrics();
void           controlPrintStatus();

#endif // DRYER_CONTROL_H
