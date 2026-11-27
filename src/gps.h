#ifndef SISCAN_GPS_H
#define SISCAN_GPS_H

/*
 * gps.h — Geolocalización por IP vía WiFi (ip-api.com)
 *
 * No requiere módulo GPS físico. Usa la IP pública del ESP32 (ya conectado
 * por WiFi) para obtener coordenadas aproximadas a nivel de ciudad.
 * Precisión: ~1–50 km dependiendo del ISP — suficiente para georreferenciar
 * la instalación fija de CISNA mientras no haya módulo GPS dedicado.
 *
 * Servicio: http://ip-api.com/json  (gratuito, sin API key, 45 req/min)
 * GPIO 16 y 17 quedan libres (Serial2 no se usa).
 *
 * Migración futura a GPS real (NEO-6M u otro por UART/Serial2): basta con
 * reimplementar gpsReadBlocking() para leer NMEA por Serial2 en vez de
 * hacer la petición HTTP — la firma de la función y su uso en main.cpp
 * (gpsInit() + gpsReadBlocking(lat, lng)) no cambian.
 */

#include <Arduino.h>

void gpsInit();
// Sin operación (no hay hardware que inicializar).

bool gpsReadBlocking(double& lat, double& lng, uint32_t timeoutMs = 10000);
// Consulta ip-api.com y escribe lat/lng si la respuesta es válida.
// timeoutMs se usa como timeout HTTP (máx 10 s).
// Retorna true y escribe lat/lng si tuvo éxito. Retorna false en error.

#endif // SISCAN_GPS_H
