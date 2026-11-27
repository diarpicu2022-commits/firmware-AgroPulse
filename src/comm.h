#ifndef SISCAN_COMM_H
#define SISCAN_COMM_H

/*
 * comm.h — Módulo de comunicaciones
 *
 * Responsabilidades:
 *   - Conexión WiFi sin credenciales hardcodeadas (WiFiManager)
 *   - Persistencia de configuración en flash NVS (Preferences)
 *   - Comunicación HTTPS con el backend SISCAN (ArduinoJson)
 *   - Vinculación del dispositivo con el invernadero en el backend
 *   - Procesamiento de comandos por Serial
 *
 * Patrón Bridge (analogía): commSendReadings() abstrae el protocolo;
 * si WiFi falla, cae automáticamente a Serial (estrategia fallback).
 */

#include <Arduino.h>
#include <WiFi.h>
#include "sensors.h"
#include "actuators.h"
#include "../include/config.h"

// ── Estado de la conexión ──────────────────────────────────────
struct CommStatus {
    bool   wifiConnected;
    String backendUrl;
    int    secadorId;
    unsigned long lastSuccessfulSend;
    int    failedAttempts;

    CommStatus() :
        wifiConnected(false),
        secadorId(0),
        lastSuccessfulSend(0),
        failedAttempts(0) {}
};

// ── Estado del secado que reporta el backend ───────────────────
// El punto de retiro sale del método Gravimet, que vive en el backend; el ESP32
// no lo puede calcular solo (y el sensor de humedad del grano no tiene
// resolución en el rango comercial para decidirlo). Se consulta cada ciclo de
// envío y alimenta el aviso "CAFE LISTO" y las notificaciones de la OLED.
struct DryingStatus {
    bool  valido;              // false = todavía no se ha podido consultar
    bool  hayLote;
    char  loteNombre[24];
    float humedadPct;          // -1 = sin pesajes
    float pesoActualG;         // -1 = sin pesajes
    float pesoRetiroMinG;
    float pesoRetiroMaxG;
    float horasCorriendo;
    bool  listo;               // el pesaje entró en la ventana de retiro
    bool  sobreSecado;         // ya la pasó por debajo
    int   alertCount;
    char  alertNivel[12];      // CRITICAL | WARNING | SUCCESS | INFO
    char  alertMsg[64];
    unsigned long actualizadoMs;

    DryingStatus() : valido(false), hayLote(false), humedadPct(-1), pesoActualG(-1),
                     pesoRetiroMinG(0), pesoRetiroMaxG(0), horasCorriendo(0),
                     listo(false), sobreSecado(false), alertCount(0), actualizadoMs(0) {
        loteNombre[0] = 0; alertNivel[0] = 0; alertMsg[0] = 0;
    }
};

// ── Interfaz pública ───────────────────────────────────────────
void commInit();
void commStartTask();             // inicia tarea HTTP en Core 0 (llamar tras commInit)
void commQueueReport(int idx);    // encola reporte de actuador — no bloquea el loop
bool commConnectWifi();

bool commSendReadings();              // POST /api/readings por cada sensor conectado
bool commSyncActuators();             // GET  /api/actuators → aplica estado remoto
bool commReportActuator(int idx);     // PUT/POST /api/actuators → reporta cambio local
bool commReportSensor(int idx);       // PUT/POST /api/sensors  → registra sensor en backend
bool commVincular();                  // GET  /api/secadores/{codigo}
bool commDownloadConfig();            // GET  /api/device/config/{secadorId} → guarda en NVS
bool commFetchDryingStatus();         // GET  /api/device/status/{secadorId} → punto de retiro + alertas
DryingStatus commGetDryingStatus();   // último estado conocido (thread-safe por copia)
bool commSendLocation(double lat, double lng);
// PUT /api/secadores/{secadorId} con {"latitude": lat, "longitude": lng}
// Retorna true si HTTP 200/201. Falla silenciosamente si no hay WiFi o ghId == 0.

void commProcessSerialCommand(const String& cmd,
                              bool& autoMode);

CommStatus    commGetStatus();
const String& commGetNombre();
const String& commGetCodigo();
int           commGetGhId();
const String& commGetUrl();

void commSetGhId(int id);       // Guarda un nuevo GH ID directamente en NVS
void commReiniciarWifi();       // Borra credenciales WiFi y reinicia → abre portal

#endif // SISCAN_COMM_H
