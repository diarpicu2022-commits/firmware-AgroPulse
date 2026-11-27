#ifndef DRYER_ENERGY_H
#define DRYER_ENERGY_H

#include <Arduino.h>
#include "../include/config.h"

/* Medición de energía del secador — PCB rev. C.
 *
 * Sustituye al ACS712, que nunca pudo medir: estaba sobre el riel DC leyendo
 * ~0,15 A con un sensor de 66 mV/A, o sea 10 mV de señal contra una ventana de
 * descarte de ±50 mV en el propio firmware. Y nada medía la línea AC, que es
 * donde está el 99 % de la energía. Ver PROGRESO_SESION.md, sesión 13.
 *
 * Dos instrumentos, dos dominios:
 *
 *   PZEM-004T v3.0  línea AC. Dos módulos en el MISMO par TX/RX, en bus
 *                   Modbus-RTU con direcciones distintas: 0x01 la línea total
 *                   y 0x02 la rama del calefactor. Miden potencia ACTIVA y
 *                   acumulan kWh en registro no volátil.
 *   INA219          riel DC del PCB, por el bus I2C que ya usa el OLED.
 *
 * ⚠ LOS DOS NÚMEROS NO SE SUMAN. El consumo DC ya está dentro del total que
 * mide el PZEM, medido del otro lado de la fuente AC-DC. El INA219 desglosa,
 * no agrega. Sumarlos cuenta dos veces el mismo consumo, y encima mal, porque
 * el PZEM lo ve inflado por el rendimiento de la fuente.
 *
 * Los drivers van escritos aquí a mano, sin librería externa: Modbus-RTU sobre
 * serie e I2C directo son pocas líneas, y el firmware va al 91 % de flash.
 */

// Lectura de un PZEM. `valid` en false = el módulo no respondió o devolvió una
// tensión fuera del rango creíble; en ese caso los demás campos no se tocan.
struct PzemReading {
    float voltage;      // V
    float current;      // A
    float power;        // W — potencia ACTIVA, ya con el factor de potencia
    float energy;       // kWh acumulados en el módulo
    float frequency;    // Hz
    float powerFactor;  // 0..1
    bool  valid;

    PzemReading() : voltage(0), current(0), power(0), energy(0),
                    frequency(0), powerFactor(0), valid(false) {}
};

// Lectura del riel DC. El INA219 no acumula: la energía se integra aquí.
struct DcReading {
    float busVoltage;   // V
    float current;      // A
    float power;        // W
    float energyWh;     // Wh integrados por firmware desde el último reset
    bool  valid;

    DcReading() : busVoltage(0), current(0), power(0), energyWh(0),
                  valid(false) {}
};

void energyInit();

/* Refresca las lecturas. Llamar desde el bucle de sensores (cada 10 s).
 *
 * Del lado DC no hay trampa de muestreo: la señal es continua y varía lento,
 * así que integrar cada 10 s alcanza. Los picos de WiFi (~0,8 W durante
 * ~200 ms cada 60 s) pesan ~3 mW en el promedio, frente a ~2 W de base.
 * Del lado AC la integración la hace el propio PZEM en su registro de kWh. */
void energyTick();

PzemReading energyGetTotal();    // PZEM 0x01 — línea AC completa
PzemReading energyGetHeater();   // PZEM 0x02 — rama del calefactor
DcReading   energyGetDc();       // INA219 — riel del PCB

bool energyPzemPresent();        // ¿respondió al menos un PZEM?
bool energyInaPresent();

/* Pone a cero los acumuladores. Es OPCIONAL: el firmware envía el kWh
 * acumulado en cada ciclo, así que el backend puede obtener la energía de un
 * lote restando el valor de cierre menos el de apertura, sin que nadie toque
 * nada y sin riesgo de perder datos por un reset a destiempo.
 *
 * Por eso NO se dispara solo al detectar un lote nuevo: un fallo de red en el
 * sondeo dejaría la energía del lote en cero, y ese dato no se recupera.
 * Comando serial: `energia:reset`. */
void energyResetAccumulators();

/* Graba la dirección Modbus de un PZEM. Hay que hacerlo con UN SOLO módulo
 * conectado: de fábrica los dos vienen en 0xF8 y se pisarían en el bus.
 * Comando serial: `pzem:addr <1|2>`. */
bool energySetPzemAddress(uint8_t nueva);

void energyPrintStatus();

#endif // DRYER_ENERGY_H
