#ifndef DRYER_SENSORS_H
#define DRYER_SENSORS_H

#include <Arduino.h>
#include <DHT.h>
#include "../include/config.h"

// PCB rev. C: 4x DHT22 en cámara (8) + 1x DHT11 exterior (2) + humedad de
// grano (1) = 11. La corriente ya no es un "sensor": la miden el PZEM y el
// INA219 desde energy.{h,cpp}. Margen extra para lo que agregue el backend.
#define MAX_SENSORES 16

// Campos mutables: se cargan desde NVS o fallback hardcodeado
struct Sensor {
    char  nombre[32];
    char  tipo[24];      // TEMPERATURE_* | HUMIDITY_*
    char  protocol[16];  // DHT22 | DHT11 | ADC_MOISTURE
    int   gpioPin;
    // Canal del 74HC4051 para los DHT (0-7). -1 = el sensor no pasa por el mux.
    // Los seis DHT comparten gpioPin = PIN_DHT_BUS y solo se distinguen por
    // este canal: es lo que hay que conmutar ANTES de cada pulso de inicio.
    int   muxCh;
    int   backendId;     // ID asignado por el backend (0 = sin configurar)
    bool  conectado;
    float valor;
    char  unidad[8];
    char  icono[8];      // TEMP | GOTA | RAYO
};

extern Sensor sensores[MAX_SENSORES];
extern int    NUM_SENSORES;          // cantidad activa en tiempo de ejecución

// Lectura consolidada para el algoritmo de control del secador.
// tempCamaInferior/tempCamaSuperior permiten calcular el gradiente de
// humedad dentro de la cama de café (objetivo específico 2 de la tesis).
struct SensorReadings {
    float tempExterior;
    float tempTope;
    float tempCamaInferior;
    float tempCamaSuperior;
    float tempSalidaAire;
    float tempAmbiente;     // DHT11
    float humExterior;
    float humTope;
    float humCamaInferior;
    float humCamaSuperior;
    float humSalidaAire;
    float humAmbiente;      // DHT11
    float humCafeGrano;     // sensor capacitivo/resistivo de humedad del grano
    bool  valid;
    unsigned long timestamp;

    SensorReadings() :
        tempExterior(0), tempTope(0), tempCamaInferior(0), tempCamaSuperior(0),
        tempSalidaAire(0), tempAmbiente(0),
        humExterior(0), humTope(0), humCamaInferior(0),
        humCamaSuperior(0), humSalidaAire(0), humAmbiente(0),
        humCafeGrano(0),
        valid(false), timestamp(0) {}

    // Temperatura de referencia para el algoritmo de control.
    // Usa el promedio de las camas cuando estén disponibles (expansión futura);
    // con un solo DHT22 interior cae al valor de tempTope.
    float tempControl() const {
        if (tempCamaInferior > 0.0f && tempCamaSuperior > 0.0f)
            return (tempCamaInferior + tempCamaSuperior) / 2.0f;
        if (tempCamaInferior > 0.0f) return tempCamaInferior;
        if (tempCamaSuperior > 0.0f) return tempCamaSuperior;
        return tempTope;  // fase 1: un solo DHT22 interior
    }

    /* ¿Hay una temperatura de control CREÍBLE?
     *
     * `valid` no sirve para esto: lo pone en true CUALQUIER temperatura, la
     * exterior incluida (sensors.cpp:488). Si la sonda interior fallaba,
     * tempControl() devolvía 0.0 —el valor del constructor— y el control
     * automático lo leía como "hace muchísimo frío": 0 < 38.5 encendía el
     * calefactor y lo dejaba encendido. Un sensor caído no puede ser una
     * orden de calentar.
     *
     * Rango: el secador está a ~1700 m en Nariño. Por debajo de 0 °C o por
     * encima de 90 °C la lectura es un fallo de la sonda, no del café.
     * Se excluye el 0.0 exacto porque es el valor centinela del constructor. */
    static constexpr float CTRL_TEMP_MIN_C = 0.5f;
    static constexpr float CTRL_TEMP_MAX_C = 90.0f;
    bool hasControlTemperature() const {
        float t = tempControl();
        if (isnan(t)) return false;
        return t >= CTRL_TEMP_MIN_C && t <= CTRL_TEMP_MAX_C;
    }
};

void           sensorsInit();
void           sensorsLoadDynamic(); // carga NVS → array (fallback a defaults si vacío)
SensorReadings sensorsRead();
void           sensorsPrintSerial(const SensorReadings& r);
// Conmuta el canal del 74HC4051 y espera su asentamiento. Público porque el
// autodiagnóstico y el modo de fábrica también lo necesitan.
void           sensorsMuxSelect(int channel);

// ── Humedad del grano de café (sonda resistiva de suelo) ──────
// La respuesta de la sonda no es lineal, así que se calibra con una curva de
// hasta 6 puntos (raw, %) tomados contra el medidor de humedad de grano.
// Ver el bloque de comentarios en sensors.cpp para el detalle y los límites.
void  moistureCalLoad();                  // carga la curva desde NVS (llamar en sensorsInit)
int   moistureCafeReadRaw(int pin);       // mediana de 31 muestras + suavizado
float moistureCafePct(int raw);           // raw → % por la curva (o la recta si no hay)
int   moistureCafeLastRaw();
bool  moistureCafeCalibrated();
bool  moistureCafeLowRes(float pct);      // true donde la sonda ya casi no resuelve
bool  moistureCafeAddPoint(float pctReal);// 'cal:cafe <%>' — captura raw y lo asocia
void  moistureCafeResetCal();             // 'cal:cafe:reset'
void  moistureCafePrintCal();             // 'cal:cafe:list'

// Auto-chequeo al arranque: lee cada sensor varias veces y marca cuáles
// responden. Devuelve la cantidad de sensores SIN respuesta (0 = todo OK).
// El detalle queda en sensores[].conectado para que display lo muestre.
int            sensorsSelfTest();

#endif // DRYER_SENSORS_H
