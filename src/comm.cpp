#include "comm.h"
#include "display.h"
#include "gps.h"
#include "actuators.h"
#include "energy.h"
#include "control.h"
#include "../include/siscan_ca.h"   // anclas de confianza TLS
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <time.h>
#include <esp_system.h>   // esp_reset_reason() — detectar brownout/WDT

static CommStatus         s_status;
static WiFiClientSecure   s_cliente;
static Preferences        s_prefs;
static bool               s_sensorsRegistered = false;
// Mutex: protege s_cliente ante acceso simultáneo desde Core 0 (httpTask) y Core 1 (menú)
static SemaphoreHandle_t  s_httpMutex = nullptr;

static String s_nombreSecador = "SISCAN";
static String s_codigoVinculacion = "";

// ── Accesores públicos ─────────────────────────────────────────
const String& commGetNombre() { return s_nombreSecador; }
const String& commGetCodigo() { return s_codigoVinculacion; }
int           commGetGhId()   { return s_status.secadorId; }
const String& commGetUrl()    { return s_status.backendUrl; }

// ── NVS — configuración general (URL, ghId, nombre) ───────────
static void cargarConfig() {
    s_prefs.begin("siscan", false);   // lectura/escritura (posible migración)
    s_nombreSecador   = s_prefs.getString("nombre", "SISCAN");
    s_status.backendUrl   = s_prefs.getString("url",    "");
    s_codigoVinculacion   = s_prefs.getString("codigo", "");
    s_status.secadorId = s_prefs.getInt("ghId",      0);
    int cfgVer            = s_prefs.getInt("cfg_ver",   0);

    // Migración automática al backend WordPress CISNA: reemplaza la URL del
    // backend viejo (Render/onrender.com) y fija el código + ghId del secador
    // en el servidor institucional. Evita tener que teclear 'url:...' por serial.
    bool esBackendViejo = s_status.backendUrl.indexOf("onrender.com") >= 0;
    if (cfgVer < COMM_CFG_VER || s_status.backendUrl.isEmpty() || esBackendViejo) {
        s_status.backendUrl   = BACKEND_URL_DEFAULT;
        s_codigoVinculacion   = BACKEND_CODE_DEFAULT;
        s_status.secadorId = BACKEND_GHID_DEFAULT;
        // Actualizar nombres de marca anteriores → SISCAN
        if (s_nombreSecador == "Mi Invernadero" || s_nombreSecador == "Secador de Cafe")
            s_nombreSecador = "SISCAN";
        s_prefs.putString("nombre", s_nombreSecador);
        s_prefs.putString("url",    s_status.backendUrl);
        s_prefs.putString("codigo", s_codigoVinculacion);
        s_prefs.putInt("ghId",      s_status.secadorId);
        s_prefs.putInt("cfg_ver",   COMM_CFG_VER);
        Serial.println("[Config] Migrado automaticamente a backend WordPress CISNA (ghId=1).");
    }
    s_prefs.end();
    Serial.printf("[Config] Nombre:%s | Backend:%s | GH ID:%d\n",
        s_nombreSecador.c_str(), s_status.backendUrl.c_str(),
        s_status.secadorId);
}

static void guardarConfig() {
    s_prefs.begin("siscan", false);
    s_prefs.putString("nombre", s_nombreSecador);
    s_prefs.putString("url",    s_status.backendUrl);
    s_prefs.putString("codigo", s_codigoVinculacion);
    s_prefs.putInt("ghId",      s_status.secadorId);
    s_prefs.end();
    Serial.println("[Config] Guardado en NVS.");
}

// ── commInit() ────────────────────────────────────────────────
void commInit() {
    cargarConfig();
    // Antes: setInsecure(). Se aceptaba cualquier certificado, así que quien
    // estuviera en la misma red podía leer la telemetría, alterarla al vuelo y
    // —lo grave— quedarse con la clave de dispositivo que viaja en cada
    // escritura. Ahora se valida contra las raíces ancladas en siscan_ca.h.
    // Si la validación falla NO se cae a modo inseguro: falla el envío, se
    // registra y se reintenta (los datos siguen llegando cuando se arregle la
    // causa; los datos falsos no entran nunca).
    s_cliente.setCACert(SISCAN_ROOT_CA);
    s_httpMutex = xSemaphoreCreateMutex();
    Serial.println("[Comm] Modulo inicializado (TLS verificado).");
}

/* ── Reloj válido: REQUISITO para validar certificados TLS ───────────
 *
 * configTime() no pone la hora: solo arranca la consulta NTP y vuelve al
 * instante. Con setInsecure() eso daba igual, pero al validar el certificado
 * mbedTLS comprueba sus fechas de validez, y un ESP32 recién arrancado marca
 * 1970 → el certificado se rechaza por "todavía no es válido" y TODA petición
 * HTTPS falla hasta que llegue la hora.
 *
 * Sin esto, el equipo quedaba mudo justo después de arrancar, con un error de
 * TLS que no dice nada del reloj. Latch: una vez la hora es buena, no se
 * vuelve a esperar. Si aún no llegó, se reintenta brevemente en cada llamada,
 * así se recupera solo cuando NTP responda. */
static bool s_clockReady = false;
static bool clockReady(uint32_t esperaMs) {
    if (s_clockReady) return true;
    const time_t MIN_VALIDO = 1767225600;   // 2026-01-01: cualquier valor menor es el reloj sin sincronizar
    uint32_t t0 = millis();
    do {
        if (time(nullptr) >= MIN_VALIDO) {
            s_clockReady = true;
            Serial.println("[Comm] Hora NTP sincronizada — TLS puede validar certificados.");
            return true;
        }
        delay(100);
    } while ((millis() - t0) < esperaMs);
    return false;
}

/** Guarda de entrada de las operaciones HTTPS: sin hora no se intenta. */
static bool tlsListo() {
    if (clockReady(250)) return true;
    Serial.println("[Comm] Sin hora NTP todavia — se pospone el envio (TLS no puede validar el certificado).");
    return false;
}

// ── Macro interna: toma mutex antes de HTTP, libera al salir ──
// Timeout 8 s: suficiente para un request HTTPS lento, nunca bloquea
// el scheduler indefinidamente.
#define HTTP_LOCK()   if (!s_httpMutex || xSemaphoreTake(s_httpMutex, pdMS_TO_TICKS(8000)) != pdTRUE) { return false; }
#define HTTP_UNLOCK() xSemaphoreGive(s_httpMutex)

// ── commConnectWifi() — WiFiManager no bloqueante ─────────────
bool commConnectWifi() {
    // ── Reconexión silenciosa tras brownout/WDT ───────────────────────
    // El relay genera back-EMF que dispara el brownout detector del ESP32.
    // En ese caso el dispositivo YA estaba configurado (ghId > 0) y solo
    // necesita reconectarse — abrir el portal es innecesario y molesto.
    esp_reset_reason_t resetReason = esp_reset_reason();
    bool isCrashReset = (resetReason == ESP_RST_BROWNOUT ||
                         resetReason == ESP_RST_PANIC    ||
                         resetReason == ESP_RST_WDT);

    if (isCrashReset && s_status.secadorId > 0) {
        const char* reasonStr = (resetReason == ESP_RST_BROWNOUT) ? "BROWNOUT"
                              : (resetReason == ESP_RST_PANIC)    ? "PANIC"
                              :                                      "WDT";
        Serial.printf("[WiFi] Reset por %s (GH#%d) — reconexion silenciosa...\n",
                      reasonStr, s_status.secadorId);

        // Esperar 2 s para que la fuente se estabilice tras el spike del relay
        delay(2000);

        WiFi.mode(WIFI_STA);
        WiFi.reconnect();   // Usa las credenciales que WiFiManager guardó en flash

        unsigned long tStart = millis();
        while (!WiFi.isConnected() && (millis() - tStart) < 20000UL) {
            delay(500);
            Serial.print(".");
        }
        Serial.println();

        if (WiFi.isConnected()) {
            s_status.wifiConnected = true;
            configTime(NTP_GMT_OFF, NTP_DST_OFF, NTP_SERVIDOR);
            clockReady(8000);   // TLS no valida certificados sin hora correcta
            Serial.printf("[WiFi] Reconectado silenciosamente. IP: %s\n",
                          WiFi.localIP().toString().c_str());
            return true;
        }
        // Si la reconexión silenciosa falla, cae al flujo normal de WiFiManager
        Serial.println("[WiFi] Reconexion silenciosa fallo — iniciando WiFiManager...");
    }

    // Desconectar solo en boot normal (no en crash reset para no perder estado)
    if (!isCrashReset) {
        WiFi.disconnect(false);
        delay(100);
    }

    WiFiManager wm;
    wm.setConnectTimeout(20);          // más tiempo para reconectar tras brownout
    wm.setConnectRetries(3);           // un intento más ante ruido de relay

    // ── Estilo del portal de conexión (mismo lenguaje visual del panel web:
    // espresso oscuro + ámbar café + acento dorado Nariño) ──
    wm.setTitle("SISCAN - Secado de Cafe");
    wm.setCustomHeadElement(
        "<style>"
        ":root{--bg:#140b06;--card:#241509;--amb:#E8993D;--dor:#FFD100;--txt:#F3E9D8;}"
        "body{background:radial-gradient(circle at 20% -10%,#3a2410 0%,var(--bg) 55%);"
        "color:var(--txt);font-family:Georgia,serif;}"
        ".wrap{background:var(--card);border:1px solid rgba(232,153,61,.35);"
        "border-radius:18px;padding:22px;box-shadow:0 10px 40px rgba(0,0,0,.5);}"
        "h1,h2,h3{color:var(--dor);font-family:Georgia,serif;}"
        "button{background:linear-gradient(140deg,var(--amb),#C97A3D);color:#fff;"
        "border:none;border-radius:12px;padding:12px;font-weight:700;font-size:1em;}"
        "button:hover{filter:brightness(1.12);}"
        "input,select{background:#1a0f07;color:var(--txt);border:1px solid rgba(232,153,61,.4);"
        "border-radius:10px;padding:10px;}"
        "input:focus{border-color:var(--dor);outline:none;}"
        "a{color:var(--amb);}"
        "</style>");

    wm.setConfigPortalBlocking(false);
    wm.setConfigPortalTimeout(120);    // portal se apaga solo en 2 min si nadie conecta
    wm.setBreakAfterConfig(true);      // cierra el portal tras guardar credenciales

    // Si es crash reset con dispositivo configurado: portal se cierra en 10 s
    // para no bloquear al usuario que solo quiere seguir usando el menú.
    if (isCrashReset && s_status.secadorId > 0) {
        wm.setConfigPortalTimeout(10);
    }

    WiFiManagerParameter paramUrl("url", "URL Backend Secador",
                                   s_status.backendUrl.c_str(), 80);
    WiFiManagerParameter paramCodigo("codigo", "ID Secador (opcional)",
                                      s_codigoVinculacion.c_str(), 10);
    wm.addParameter(&paramUrl);
    wm.addParameter(&paramCodigo);

    bool ok = wm.autoConnect("SISCAN-Setup", "secadorcafe");

    if (!ok) {
        displayMensaje("Portal WiFi activo", "Red: SISCAN-Setup", "Pass: secadorcafe", "BTN BACK = omitir");
        Serial.println("[WiFi] Portal activo. Presiona BTN_BACK para omitir.");
        unsigned long portalInicio = millis();
        while (!WiFi.isConnected()) {
            wm.process();
            // setBreakAfterConfig(true) cerrará el portal tras guardar credenciales;
            // este timeout es el respaldo si el portal queda abierto sin actividad.
            if (millis() - portalInicio > 120000UL) {
                wm.stopConfigPortal();
                Serial.println("[WiFi] Portal timeout — modo offline.");
                break;
            }
            if (digitalRead(PIN_BTN_BACK) == LOW) {
                delay(DEBOUNCE_MS);
                if (digitalRead(PIN_BTN_BACK) == LOW) {
                    wm.stopConfigPortal();
                    Serial.println("[WiFi] Portal omitido — modo offline.");
                    break;
                }
            }
            delay(10);
        }
        ok = WiFi.isConnected();

        // Feedback visual inmediato: el usuario sabe si conectó o quedó offline
        if (ok) {
            displayMensaje("WiFi Conectado!", WiFi.SSID().c_str(),
                           WiFi.localIP().toString().c_str(), "");
            delay(1500);
        } else {
            displayMensaje("Sin WiFi", "Modo offline", "Usa BTN BACK", "para omitir");
            delay(1200);
        }
    }

    if (ok) {
        s_status.wifiConnected = true;
        String urlP    = String(paramUrl.getValue());
        String codigoP = String(paramCodigo.getValue());
        if (urlP.length() > 4)    { s_status.backendUrl   = urlP;    guardarConfig(); }
        if (codigoP.length() > 0) { s_codigoVinculacion   = codigoP; guardarConfig(); }
        configTime(NTP_GMT_OFF, NTP_DST_OFF, NTP_SERVIDOR);
        clockReady(8000);   // TLS no valida certificados sin hora correcta
        Serial.printf("[WiFi] Conectado. IP: %s\n", WiFi.localIP().toString().c_str());
    } else {
        s_status.wifiConnected = false;
        Serial.println("[WiFi] Sin conexion — modo offline.");
    }
    return ok;
}

// ── commSendReadings() — POST /api/readings por sensor ────────
bool commSendReadings() {
    if (!tlsListo()) return false;
    if (!s_status.wifiConnected || s_status.backendUrl.isEmpty() ||
        s_status.secadorId <= 0) {
        for (int i = 0; i < NUM_SENSORES; i++) {
            if (!sensores[i].conectado) continue;
            Serial.printf("[Serial] %s: %.1f %s\n",
                sensores[i].nombre, sensores[i].valor, sensores[i].unidad);
        }
        return false;
    }

    HTTP_LOCK();
    bool allOk = true;
    Serial.println("[HTTP] Enviando lecturas...");
    for (int i = 0; i < NUM_SENSORES; i++) {
        if (!sensores[i].conectado) continue;

        StaticJsonDocument<256> doc;
        doc["sensorId"]     = sensores[i].backendId > 0 ? sensores[i].backendId : (i + 1);
        doc["secadorId"] = s_status.secadorId;
        doc["value"]        = round(sensores[i].valor * 10.0f) / 10.0f;
        doc["sensorType"]   = sensores[i].tipo;
        doc["source"]       = DEVICE_ID;

        String payload;
        serializeJson(doc, payload);

        HTTPClient http;
        http.begin(s_cliente, s_status.backendUrl + "/api/readings");
        http.addHeader("Content-Type", "application/json");
        http.addHeader("X-SISCAN-Key", DEVICE_API_KEY);
        http.setTimeout(TIMEOUT_HTTP_MS);
        int code = http.POST(payload);
        Serial.printf("  %s (id=%d) -> HTTP %d\n",
            sensores[i].nombre, sensores[i].backendId, code);
        http.end();
        if (code != 200 && code != 201) { allOk = false; s_status.failedAttempts++; }
    }
    /* ── Enviar potencia y energía ─────────────────────────────────────
     *
     * Con el PZEM instalado hay MEDIDA, no estimación. Se envían las dos, y
     * eso es deliberado: la diferencia entre lo medido y la estimación por
     * potencia nominal × tiempo es un resultado de la tesis, porque valida
     * hacia atrás el método usado en el piloto A/B, donde ya no se puede medir.
     *
     * ⚠ POWER_TOTAL_W sale del PZEM cuando responde. NO se le suma el consumo
     * DC del controlador: ese ya está dentro del total, medido del otro lado
     * de la fuente AC-DC. Sumarlo lo contaría dos veces. */
    const PzemReading acTotal  = energyGetTotal();
    const PzemReading acHeater = energyGetHeater();
    const DcReading   dc       = energyGetDc();

    float pActu  = actuatorsGetPowerW();                 // estimación nominal
    float pCtrl  = dc.valid ? dc.power : 0.0f;           // consumo real del PCB
    float pTotal = acTotal.valid ? acTotal.power : (pCtrl + pActu);

    /* Los nombres NO son libres: POWER_AC_W y ENERGY_AC_KWH —y sus variantes
     * _HEATER— son exactamente los que el backend lista en
     * ENERGY_METERED_TYPES para decidir si la energía de un lote se reporta
     * como MEDIDA o como ESTIMADA. Un nombre distinto no da error en ningún
     * lado: el dato entra, se grafica, y el lote sigue diciendo «energía
     * estimada» con el medidor puesto. Si se renombra aquí, hay que renombrar
     * allí. */
    struct { const char* type; float val; bool send; } pw[] = {
        {"POWER_CONTROLLER_W",   pCtrl,               dc.valid},
        {"POWER_ACTUADORES_W",   pActu,               true},
        {"POWER_TOTAL_W",        pTotal,              true},
        {"POWER_AC_W",           acTotal.power,       acTotal.valid},
        {"POWER_FACTOR",         acTotal.powerFactor, acTotal.valid},
        {"VOLTAGE_AC",           acTotal.voltage,     acTotal.valid},
        {"ENERGY_AC_KWH",        acTotal.energy,      acTotal.valid},
        {"ENERGY_AC_KWH_HEATER", acHeater.energy,     acHeater.valid},
        {"POWER_AC_W_HEATER",    acHeater.power,      acHeater.valid},
        {"ENERGY_WH_DC",         dc.energyWh,         dc.valid},
    };
    for (auto& p : pw) {
        if (!p.send) continue;
        StaticJsonDocument<192> doc;
        doc["secadorId"] = s_status.secadorId;
        doc["sensorType"]   = p.type;
        // 3 decimales: los kWh de un lote se mueven en centésimas y
        // redondear a 0,1 los aplastaría a cero.
        doc["value"]        = round(p.val * 1000.0f) / 1000.0f;
        doc["source"]       = DEVICE_ID;
        String payload; serializeJson(doc, payload);
        HTTPClient http;
        http.begin(s_cliente, s_status.backendUrl + "/api/readings");
        http.addHeader("Content-Type", "application/json");
        http.addHeader("X-SISCAN-Key", DEVICE_API_KEY);
        http.setTimeout(TIMEOUT_HTTP_MS);
        http.POST(payload);
        http.end();
    }
    Serial.printf("[HTTP] Potencia: ctrl=%.1fW actu=%.1fW total=%.1fW\n", pCtrl, pActu, pTotal);

    HTTP_UNLOCK();
    if (allOk) { s_status.lastSuccessfulSend = millis(); s_status.failedAttempts = 0; }
    return allOk;
}

// ── commSyncActuators() — GET /api/actuators?gh=X → aplica ───
bool commSyncActuators() {
    if (!tlsListo()) return false;
    if (!s_status.wifiConnected || s_status.backendUrl.isEmpty() ||
        s_status.secadorId <= 0) return false;

    HTTP_LOCK();
    HTTPClient http;
    String url = s_status.backendUrl + "/api/actuators?secadorId=" +
                 String(s_status.secadorId);
    http.begin(s_cliente, url);
    http.setTimeout(TIMEOUT_HTTP_MS);
    int code = http.GET();

    if (code == 200) {
        String resp = http.getString();
        // 4 KB: /api/actuators devuelve ~100 B por actuador. Con 2 KB una lista
        // que se hubiera vuelto a llenar de duplicados se truncaría en silencio.
        DynamicJsonDocument doc(4096);
        if (!deserializeJson(doc, resp)) {
            /* GET /api/actuators devuelve un ARRAY PELADO ([{...},{...}]), no un
             * objeto {"actuators":[...]}. Esto decía doc["actuators"], copiado de
             * commFetchConfig() —donde la respuesta SÍ es un objeto—, así que
             * `lista` salía nula, el bucle no se ejecutaba nunca y el equipo
             * JAMÁS obedecía los encender/apagar del panel: la web guardaba ON,
             * el relé no se movía y el registro quedaba pegado en ON inflando el
             * consumo. Se aceptan las dos formas por si el backend cambia. */
            JsonArray lista = doc.is<JsonArray>() ? doc.as<JsonArray>()
                                                  : doc["actuators"].as<JsonArray>();
            for (JsonObject obj : lista) {
                int    objId  = obj["id"] | 0;
                String nombre = obj["name"] | "";
                bool   nuevo  = (String(obj["status"] | "OFF") == "ON");
                for (int i = 0; i < NUM_ACTUADORES; i++) {
                    // Preferencia: match por backendId; fallback por nombre
                    bool match = (objId > 0 && actuadores[i].backendId == objId) ||
                                 (actuadores[i].backendId == 0 && nombre == actuadores[i].nombre);
                    if (match && actuadores[i].estado != nuevo) {
                        // Skip if user manually toggled in the last 8 s.
                        // Prevents commSyncActuators (Core 0) from reversing a
                        // user action (Core 1) before the HTTP report reaches the
                        // backend, which caused a double relay click → double EMI
                        // → power-supply instability → brownout reset.
                        // Cooldown = sync interval + 5 s: cubre el ciclo completo de
                        // 30 s para que el PUT llegue al backend antes de que el sync
                        // pueda revertir el estado (bug "se apaga solo").
                        if ((millis() - actuadores[i].lastManualToggleMs) < (INTERVALO_ENVIO_MS + 5000UL)) {
                            break;
                        }
                        actuadores[i].estado = nuevo;
                        actuatorsApply(i);
                        break;
                    }
                }
            }
        }
    }
    http.end();
    HTTP_UNLOCK();
    return (code == 200);
}

// ── commReportActuator() — PUT si tiene id, POST si es nuevo ──
bool commReportActuator(int idx) {
    if (!s_status.wifiConnected || s_status.backendUrl.isEmpty() ||
        s_status.secadorId <= 0 || idx < 0 || idx >= NUM_ACTUADORES)
        return false;

    Actuador& a = actuadores[idx];
    // Un canal del módulo sin cablear no se registra: crearía un actuador
    // fantasma en el panel que además el protocolo podría exigir asignar.
    if (!a.conectado) return false;

    StaticJsonDocument<256> doc;
    doc["name"]         = a.nombre;
    doc["status"]       = a.estado ? "ON" : "OFF";
    doc["type"]         = a.tipo;
    doc["secadorId"] = s_status.secadorId;
    doc["active"]       = true;
    doc["gpioPin"]      = a.pin;
    doc["activeLow"]    = a.activeLow;

    String payload;
    serializeJson(doc, payload);

    HTTP_LOCK();
    HTTPClient http;
    int code;
    if (a.backendId > 0) {
        http.begin(s_cliente, s_status.backendUrl + "/api/actuators/" + String(a.backendId));
        http.addHeader("Content-Type", "application/json");
        http.addHeader("X-SISCAN-Key", DEVICE_API_KEY);
        http.setTimeout(TIMEOUT_HTTP_MS);
        code = http.PUT(payload);
    } else {
        http.begin(s_cliente, s_status.backendUrl + "/api/actuators");
        http.addHeader("Content-Type", "application/json");
        http.addHeader("X-SISCAN-Key", DEVICE_API_KEY);
        http.setTimeout(TIMEOUT_HTTP_MS);
        code = http.POST(payload);
        if (code == 200 || code == 201) {
            String resp = http.getString();
            StaticJsonDocument<256> rdoc;
            if (!deserializeJson(rdoc, resp)) {
                int newId = rdoc["id"] | 0;
                if (newId > 0) {
                    a.backendId = newId;
                    Preferences p;
                    p.begin("dryer_a", false);
                    char k[8];
                    sprintf(k, "id_%d", idx);
                    p.putInt(k, newId);
                    p.end();
                    Serial.printf("[Actuator] BackendId guardado: %s -> id=%d\n", a.nombre, newId);
                }
            }
        }
    }
    Serial.printf("[HTTP] Actuador %s (id=%d) -> HTTP %d\n", a.nombre, a.backendId, code);
    http.end();
    HTTP_UNLOCK();
    return (code == 200 || code == 201);
}

// ── commReportSensor() — POST si nuevo, PUT si ya existe ──────
bool commReportSensor(int idx) {
    if (!s_status.wifiConnected || s_status.backendUrl.isEmpty() ||
        s_status.secadorId <= 0 || idx < 0 || idx >= NUM_SENSORES)
        return false;

    Sensor& s = sensores[idx];
    StaticJsonDocument<256> doc;
    doc["name"]         = s.nombre;
    doc["type"]         = s.tipo;
    doc["protocol"]     = s.protocol;
    doc["gpioPin"]      = s.gpioPin;
    doc["secadorId"] = s_status.secadorId;
    doc["active"]       = true;
    doc["deviceSource"] = DEVICE_ID;

    String payload;
    serializeJson(doc, payload);

    HTTP_LOCK();
    HTTPClient http;
    int code;
    if (s.backendId > 0) {
        http.begin(s_cliente, s_status.backendUrl + "/api/sensors/" + String(s.backendId));
        http.addHeader("Content-Type", "application/json");
        http.addHeader("X-SISCAN-Key", DEVICE_API_KEY);
        http.setTimeout(TIMEOUT_HTTP_MS);
        code = http.PUT(payload);
    } else {
        http.begin(s_cliente, s_status.backendUrl + "/api/sensors");
        http.addHeader("Content-Type", "application/json");
        http.addHeader("X-SISCAN-Key", DEVICE_API_KEY);
        http.setTimeout(TIMEOUT_HTTP_MS);
        code = http.POST(payload);
        if (code == 200 || code == 201) {
            String resp = http.getString();
            StaticJsonDocument<256> rdoc;
            if (!deserializeJson(rdoc, resp)) {
                int newId = rdoc["id"] | 0;
                if (newId > 0) {
                    s.backendId = newId;
                    Preferences p;
                    p.begin("dryer_s", false);
                    char k[8];
                    sprintf(k, "id_%d", idx);
                    p.putInt(k, newId);
                    p.end();
                    Serial.printf("[Sensor] BackendId guardado: %s -> id=%d\n", s.nombre, newId);
                }
            }
        }
    }
    Serial.printf("[HTTP] Sensor %s (id=%d) -> HTTP %d\n", s.nombre, s.backendId, code);
    http.end();
    HTTP_UNLOCK();
    return (code == 200 || code == 201);
}

// ── commDownloadConfig() — GET /api/device/config/{ghId} ─────
// Descarga la config del backend y mapea backendIds a los actuadores/sensores
// del hardware real (por tipo+gpio / tipo+protocolo). Nunca sobrescribe con
// duplicados ni fuerza activeLow — el hardware sabe lo que necesita.
bool commDownloadConfig() {
    if (!s_status.wifiConnected || s_status.backendUrl.isEmpty() ||
        s_status.secadorId <= 0) {
        Serial.println("[Config] No se puede descargar: sin WiFi o sin GH ID.");
        return false;
    }

    HTTP_LOCK();
    HTTPClient http;
    String url = s_status.backendUrl + "/api/device/config/" +
                 String(s_status.secadorId);
    http.begin(s_cliente, url);
    http.setTimeout(TIMEOUT_HTTP_MS * 2);
    int code = http.GET();

    if (code != 200) {
        Serial.printf("[Config] Error descargando config: HTTP %d\n", code);
        http.end();
        HTTP_UNLOCK();
        return false;
    }

    String resp = http.getString();
    http.end();
    HTTP_UNLOCK();

    Serial.println("[Config] JSON recibido:");
    Serial.println(resp.substring(0, min((int)resp.length(), 600)));

    // 24 KB: suficiente para 130 actuadores duplicados del backend
    DynamicJsonDocument doc(24576);
    if (deserializeJson(doc, resp)) {
        Serial.println("[Config] Error parseando JSON de config.");
        return false;
    }

    JsonArray sensArr = doc["sensors"].as<JsonArray>();
    JsonArray actArr  = doc["actuators"].as<JsonArray>();

    // ── Cargar defaults del hardware (cnt=0 → defaults) ──────
    // Esto resetea a los 5 sensores y 4 actuadores reales del ESP32,
    // independientemente de cuántos duplicados tenga el backend.
    {
        Preferences p;
        p.begin("dryer_s", false); p.putInt("cnt", 0); p.end();
        p.begin("dryer_a", false); p.putInt("cnt", 0); p.end();
    }
    sensorsLoadDynamic();   // carga 5 sensores del hardware (backendId=0)
    actuatorsLoadDynamic(); // carga 4 actuadores del hardware (backendId=0)

    // ── Mapear backendIds de sensores (match por tipo+protocol) ─
    for (int i = 0; i < NUM_SENSORES; i++) {
        for (JsonObject s : sensArr) {
            String tipo = s["type"] | "";
            String prot = s["protocol"] | "";
            if (tipo == sensores[i].tipo && prot == sensores[i].protocol) {
                sensores[i].backendId = s["id"] | 0;
                break;
            }
        }
        Serial.printf("  [Config] Sensor[%d] %s/%s -> id=%d\n",
            i, sensores[i].tipo, sensores[i].protocol, sensores[i].backendId);
    }
    {
        Preferences p;
        p.begin("dryer_s", false);
        p.putInt("cnt", NUM_SENSORES);
        for (int i = 0; i < NUM_SENSORES; i++) {
            char k[8];
            sprintf(k, "id_%d", i); p.putInt(k,    sensores[i].backendId);
            sprintf(k, "nm_%d", i); p.putString(k, sensores[i].nombre);
            sprintf(k, "ty_%d", i); p.putString(k, sensores[i].tipo);
            sprintf(k, "pr_%d", i); p.putString(k, sensores[i].protocol);
            sprintf(k, "gp_%d", i); p.putInt(k,    sensores[i].gpioPin);
            sprintf(k, "mx_%d", i); p.putInt(k,    sensores[i].muxCh);
        }
        p.end();
    }

    // ── Mapear backendIds de actuadores (match por tipo+gpio) ────
    // Ignora duplicados: solo guarda el primer match por tipo+gpio.
    // activeLow se toma del hardware (actuatorsLoadDefaults), no del backend.
    for (int i = 0; i < NUM_ACTUADORES; i++) {
        for (JsonObject a : actArr) {
            String tipo = a["type"] | "";
            if (tipo.isEmpty()) tipo = a["actuatorType"] | "";
            if (tipo.isEmpty() || tipo == "RELAY") {
                String nomLow = String(a["name"] | ""); nomLow.toLowerCase();
                if      (nomLow.indexOf("calef") >= 0 || nomLow.indexOf("heat") >= 0)  tipo = "HEATER";
                else if (nomLow.indexOf("luc") >= 0 || nomLow.indexOf("light") >= 0)   tipo = "LIGHT";
                else if (nomLow.indexOf("fan") >= 0 || nomLow.indexOf("ventil") >= 0)  tipo = "FAN";
            }
            int gpio = a["gpioPin"] | (a["gpio"] | (a["pin"] | 0));
            // El GPIO manda: es la identidad física del relé. El tipo puede
            // haber quedado mal escrito en el backend por registros viejos.
            if (gpio > 0 && gpio == actuadores[i].pin) {
                actuadores[i].backendId = a["id"] | 0;
                break;
            }
            if (tipo == actuadores[i].tipo && gpio == actuadores[i].pin) {
                actuadores[i].backendId = a["id"] | 0;
                break;
            }
        }
        Serial.printf("  [Config] Act[%d] %s gpio=%d -> id=%d (aLow=%d)\n",
            i, actuadores[i].tipo, actuadores[i].pin,
            actuadores[i].backendId, actuadores[i].activeLow);
    }
    {
        Preferences p;
        p.begin("dryer_a", false);
        p.putInt("cnt", NUM_ACTUADORES);
        for (int i = 0; i < NUM_ACTUADORES; i++) {
            char k[8];
            sprintf(k, "id_%d", i); p.putInt(k,    actuadores[i].backendId);
            sprintf(k, "nm_%d", i); p.putString(k, actuadores[i].nombre);
            sprintf(k, "ty_%d", i); p.putString(k, actuadores[i].tipo);
            sprintf(k, "gp_%d", i); p.putInt(k,    actuadores[i].pin);
            sprintf(k, "al_%d", i); p.putBool(k,   actuadores[i].activeLow);
            sprintf(k, "cn_%d", i); p.putBool(k,   actuadores[i].conectado);
        }
        p.end();
    }

    Serial.printf("[Config] Mapeados: %d sensores, %d actuadores\n",
        NUM_SENSORES, NUM_ACTUADORES);

    s_sensorsRegistered = false;  // re-registrar sensores con ids actualizados
    actuatorsSetupGPIO();
    return true;
}

// ── commFetchDryingStatus() — GET /api/device/status/{id} ─────
// Trae del backend si el café ya llegó al punto de retiro del método Gravimet
// y las alertas importantes sin leer. Se guarda en s_drying para que la tarea
// de pantalla (Core 0) lo pinte sin hacer HTTP.
static DryingStatus s_drying;

bool commFetchDryingStatus() {
    if (!s_status.wifiConnected || s_status.backendUrl.isEmpty() || s_status.secadorId <= 0)
        return false;

    HTTP_LOCK();
    HTTPClient http;
    http.begin(s_cliente, s_status.backendUrl + "/api/device/status/" + String(s_status.secadorId));
    http.setTimeout(TIMEOUT_HTTP_MS);
    int code = http.GET();
    String body = (code == 200) ? http.getString() : String();
    http.end();
    HTTP_UNLOCK();
    if (code != 200) {
        Serial.printf("[Status] GET device/status -> HTTP %d\n", code);
        return false;
    }

    StaticJsonDocument<1536> doc;
    if (deserializeJson(doc, body)) {
        Serial.println("[Status] JSON inválido en device/status");
        return false;
    }

    DryingStatus d;
    d.valido        = true;
    d.actualizadoMs = millis();
    d.alertCount    = doc["alertCount"] | 0;

    JsonObject b = doc["batch"];
    if (!b.isNull()) {
        d.hayLote = true;
        strncpy(d.loteNombre, b["name"] | "", sizeof(d.loteNombre) - 1);
        d.humedadPct     = b["moisturePct"].isNull()           ? -1.0f : (float)(b["moisturePct"]           | 0.0f);
        d.pesoActualG    = b["lastSampleWeightGrams"].isNull() ? -1.0f : (float)(b["lastSampleWeightGrams"] | 0.0f);
        d.pesoRetiroMinG = b["targetWeightMinGrams"] | 0.0f;
        d.pesoRetiroMaxG = b["targetWeightMaxGrams"] | 0.0f;
        d.horasCorriendo = b["hoursRunning"] | 0.0f;
        d.listo          = b["ready"]     | false;
        d.sobreSecado    = b["overDried"] | false;
    }

    JsonArray al = doc["alerts"].as<JsonArray>();
    if (!al.isNull() && al.size() > 0) {
        JsonObject a = al[0];
        strncpy(d.alertNivel, a["level"]   | "", sizeof(d.alertNivel) - 1);
        strncpy(d.alertMsg,   a["message"] | "", sizeof(d.alertMsg)   - 1);
    }

    // Avisos por Serial solo cuando el estado CAMBIA, para no repetir cada minuto.
    static bool prevListo = false, prevSobre = false;
    if (d.listo && !prevListo)
        Serial.printf("\n*** CAFE LISTO *** %s — muestra %.0f g (retiro %.0f-%.0f g)\n\n",
                      d.loteNombre, d.pesoActualG, d.pesoRetiroMinG, d.pesoRetiroMaxG);
    if (d.sobreSecado && !prevSobre)
        Serial.printf("\n*** CAFE SOBRE-SECADO *** %s — %.0f g, por debajo de %.0f g\n\n",
                      d.loteNombre, d.pesoActualG, d.pesoRetiroMinG);
    prevListo = d.listo; prevSobre = d.sobreSecado;

    s_drying = d;
    return true;
}

DryingStatus commGetDryingStatus() { return s_drying; }

// ── commVincular() — GET /api/secadores/{codigo} ────────────
bool commVincular() {
    if (s_status.backendUrl.isEmpty()) {
        Serial.println("[Vincular] Falta la URL del backend.");
        return false;
    }
    if (s_codigoVinculacion.isEmpty()) {
        Serial.println("[Vincular] Falta el codigo del secador.");
        return false;
    }

    HTTP_LOCK();
    HTTPClient http;
    String url = s_status.backendUrl + "/api/secadores/" + s_codigoVinculacion;
    http.begin(s_cliente, url);
    http.setTimeout(TIMEOUT_HTTP_MS);
    int code = http.GET();

    if (code == 200) {
        String resp = http.getString();
        StaticJsonDocument<512> doc;
        deserializeJson(doc, resp);
        int id = doc["id"];
        if (id > 0) {
            s_status.secadorId = id;
            s_nombreSecador   = doc["name"].as<String>();
            guardarConfig();
            Serial.printf("[Vincular] OK — GH ID: %d, Nombre: %s\n",
                s_status.secadorId, s_nombreSecador.c_str());
            http.end();
            HTTP_UNLOCK();
            // Descargar configuración inmediatamente tras vincular
            commDownloadConfig();
            // Reportar ubicación GPS tras vincular
            displayMensaje("Buscando GPS...", "Espera max 10s", "", "");
            double lat, lng;
            if (gpsReadBlocking(lat, lng)) {
                commSendLocation(lat, lng);
            }
            return true;
        }
    }
    Serial.printf("[Vincular] Error HTTP %d. Verifica el ID.\n", code);
    http.end();
    HTTP_UNLOCK();
    return false;
}

// ── Busca actuador por tipo (para comandos serial) ────────────
static int findActByType(const char* tipo) {
    for (int i = 0; i < NUM_ACTUADORES; i++)
        if (strcmp(actuadores[i].tipo, tipo) == 0) return i;
    return -1;
}

// ── commProcessSerialCommand() ────────────────────────────────
void commProcessSerialCommand(const String& rawCmd,
                              bool& autoMode) {
    String cmd = rawCmd;
    cmd.trim();
    String cmdLow = cmd;
    cmdLow.toLowerCase();

    if (cmdLow == "status") {
        Serial.println("=== STATUS ===");
        Serial.printf("  Nombre:  %s\n", s_nombreSecador.c_str());
        Serial.printf("  Backend: %s\n", s_status.backendUrl.isEmpty() ? "(sin configurar)" : s_status.backendUrl.c_str());
        Serial.printf("  GH ID:   %d\n", s_status.secadorId);
        Serial.printf("  WiFi:    %s\n", WiFi.isConnected() ? WiFi.SSID().c_str() : "Sin conexion");
        if (WiFi.isConnected()) Serial.printf("  IP:      %s\n", WiFi.localIP().toString().c_str());
        Serial.printf("  Modo:    %s\n", autoMode ? "AUTO" : "MANUAL");
        Serial.printf("  Sensores: %d  Actuadores: %d\n", NUM_SENSORES, NUM_ACTUADORES);
        actuatorsPrintStatus();

    } else if (cmdLow.startsWith("url:")) {
        s_status.backendUrl = cmd.substring(4); s_status.backendUrl.trim();
        guardarConfig();
        Serial.println("[Config] URL: " + s_status.backendUrl);

    } else if (cmdLow.startsWith("codigo:")) {
        s_codigoVinculacion = cmd.substring(7); s_codigoVinculacion.trim();
        guardarConfig();
        Serial.println("[Config] Codigo: " + s_codigoVinculacion);

    } else if (cmdLow.startsWith("nombre:")) {
        s_nombreSecador = cmd.substring(7); s_nombreSecador.trim();
        guardarConfig();
        Serial.println("[Config] Nombre: " + s_nombreSecador);

    } else if (cmdLow == "vincular") {
        commVincular();

    } else if (cmdLow == "config") {
        commDownloadConfig();

    } else if (cmdLow.startsWith("fan:") || cmdLow.startsWith("ventiladores:")) {
        int i = findActByType("FAN");
        if (i >= 0) { actuadores[i].estado = cmdLow.endsWith("on"); actuatorsApply(i); }

    } else if (cmdLow.startsWith("calefactor:") || cmdLow.startsWith("heater:")) {
        int i = findActByType("HEATER");
        if (i >= 0) { actuadores[i].estado = cmdLow.endsWith("on"); actuatorsApply(i); }

    } else if (cmdLow.startsWith("luces:") || cmdLow.startsWith("light:")) {
        int i = findActByType("LIGHT");
        if (i >= 0) { actuadores[i].estado = cmdLow.endsWith("on"); actuatorsApply(i); }
        else Serial.println("[Cmd] No hay actuador de tipo LIGHT configurado.");

    // ── Calibración del sensor de humedad del café ──────────────
    // Con la sonda puesta en el café y el medidor de grano en la mano:
    //   cal:cafe 32.5   → guarda "el raw de ahora equivale a 32,5 %"
    // Repetir en varias humedades a lo largo del secado arma la curva.
    } else if (cmdLow == "cal:cafe:list") {
        moistureCafePrintCal();

    } else if (cmdLow == "cal:cafe:reset") {
        moistureCafeResetCal();

    } else if (cmdLow.startsWith("cal:cafe")) {
        String arg = cmd.substring(8); arg.trim();
        if (arg.isEmpty()) {
            Serial.println("[Cmd] Uso: cal:cafe <humedad real %>   (ej. cal:cafe 32.5)");
            Serial.println("     cal:cafe:list  — ver la curva     cal:cafe:reset — borrarla");
        } else {
            moistureCafeAddPoint(arg.toFloat());
        }

    } else if (cmdLow == "auto:on")  { autoMode = true;  Serial.println("[Cmd] Modo AUTO ON");
    } else if (cmdLow == "auto:off") { autoMode = false; Serial.println("[Cmd] Modo AUTO OFF");

    // ── Estrategia de control: On-Off vs PID ────────────────────
    // Es la comparación que la propuesta compromete. Cambiar de estrategia NO
    // cambia el setpoint: ese lo sigue fijando la tabla de protocolos.
    // ── Medición de energía ─────────────────────────────────────
    } else if (cmdLow == "energia" || cmdLow == "energy") {
        energyPrintStatus();

    } else if (cmdLow == "energia:reset") {
        // Se llama al ABRIR un lote, para que los kWh queden atribuidos a ese
        // lote y no al histórico acumulado del módulo.
        energyResetAccumulators();

    } else if (cmdLow.startsWith("pzem:addr")) {
        // ⚠ Con UN SOLO módulo conectado. De fábrica los dos vienen en 0xF8
        // y la orden va en broadcast: con los dos en el bus, ambos la obedecen.
        int esp = cmdLow.indexOf(' ');
        long a = (esp > 0) ? cmdLow.substring(esp + 1).toInt() : 0;
        if (a != 1 && a != 2) {
            Serial.println("[Cmd] Uso: pzem:addr <1|2>   (1=linea total, 2=calefactor)");
            Serial.println("      Conecta UN SOLO modulo antes de ejecutarlo.");
        } else {
            energySetPzemAddress((uint8_t)a);
        }

    } else if (cmdLow == "ctrl") {
        controlPrintStatus();

    } else if (cmdLow == "ctrl:onoff") {
        controlSetStrategy(ControlStrategy::ONOFF);

    } else if (cmdLow == "ctrl:pid") {
        controlSetGains(controlGetGains().kp, controlGetGains().ki,
                        controlGetGains().kd, controlGetGains().sintonizado);
        controlSetStrategy(ControlStrategy::PID);
        if (!controlGetGains().sintonizado)
            Serial.println("[Cmd] AVISO: ganancias PROVISIONALES. Corre 'step:' con el "
                           "secador VACIO y carga las ganancias con 'pid:' antes de secar cafe.");

    } else if (cmdLow.startsWith("pid:")) {
        // pid:<kp> <ki> <kd>   — ganancias obtenidas del ensayo de escalón
        String arg = cmd.substring(4); arg.trim();
        float kp = 0, ki = 0, kd = 0;
        if (sscanf(arg.c_str(), "%f %f %f", &kp, &ki, &kd) == 3) {
            controlSetGains(kp, ki, kd, true);
        } else {
            Serial.println("[Cmd] Uso: pid:<Kp> <Ki> <Kd>   (ej. pid:0.42 0.0011 12.5)");
        }

    // ── Ensayo de escalón para identificar la planta térmica ────
    } else if (cmdLow == "step:abort") {
        controlAbortStep();

    } else if (cmdLow.startsWith("step:")) {
        // step:<duty %> <minutos>
        String arg = cmd.substring(5); arg.trim();
        float duty = 0; int minutos = 0;
        if (sscanf(arg.c_str(), "%f %d", &duty, &minutos) == 2) {
            controlStartStep(duty / 100.0f, (uint16_t)minutos);
        } else {
            Serial.println("[Cmd] Uso: step:<ciclo %> <minutos>   (ej. step:50 90)");
            Serial.println("     Requiere protocolo C o D activo y 'auto:on'.");
            Serial.println("     SOLO con el secador VACIO: con cafe dentro la evaporacion");
            Serial.println("     es una carga variable y el modelo identificado no sirve.");
        }

    // Nota: los umbrales de calefactor/ventilador ya no se editan manualmente
    // aquí — protocol.cpp los recalcula cada ciclo según el protocolo A/B/C/D
    // activo (ver menú OLED: Configuración → Protocolo secado).

    } else if (cmdLow == "resets") {
        Preferences p;
        p.begin("dryer_s", false); p.clear(); p.end();
        Serial.println("[Config] Config sensores borrada. Recargando defaults...");
        sensorsLoadDynamic();  // carga 5 defaults con tipos correctos
        s_sensorsRegistered = false;

    } else if (cmdLow == "resetact") {
        Preferences p;
        p.begin("dryer_a", false); p.clear(); p.end();
        Serial.println("[Config] Config actuadores borrada. Recargando defaults...");
        actuatorsLoadDynamic();
        actuatorsSetupGPIO();
        actuatorsPrintStatus();

    } else if (cmdLow == "reset") {
        // Borra config general + config de sensores/actuadores
        Preferences p;
        p.begin("siscan", false); p.clear(); p.end();
        p.begin("dryer_s",    false); p.clear(); p.end();
        p.begin("dryer_a",    false); p.clear(); p.end();
        Serial.println("[Config] NVS borrado. Reiniciando...");
        delay(500);
        ESP.restart();

    } else if (cmdLow == "help") {
        Serial.println("Comandos:");
        Serial.println("  status | vincular | config | reset | resetact | resets | auto:on/off");
        Serial.println("  url:URL | codigo:X | nombre:TEXTO");
        Serial.println("  bomba:on/off | motor:on/off | servo:90 | led1:on/off");
        Serial.println("  pump_on:X | pump_off:X | fan_on:X");
        Serial.println("  resetact — borra actuadores y carga defaults");
        Serial.println("  resets   — borra sensores y carga defaults");
        Serial.println("  ctrl | ctrl:onoff | ctrl:pid — estrategia de control");
        Serial.println("  pid:<Kp> <Ki> <Kd>           — ganancias del ensayo de escalon");
        Serial.println("  step:<ciclo %> <minutos>     — ensayo de escalon (SECADOR VACIO)");
        Serial.println("  step:abort                   — aborta el ensayo");
        Serial.println("  energia                      — lecturas de PZEM e INA219");
        Serial.println("  energia:reset                — kWh a cero al abrir un lote");
        Serial.println("  pzem:addr <1|2>              — graba direccion (UN modulo)");

    } else if (cmd.length() > 0) {
        Serial.printf("[Cmd] Desconocido: '%s' — escribe 'help'\n", cmd.c_str());
    }
}

CommStatus commGetStatus() { return s_status; }

// ── Tarea HTTP en Core 0 ──────────────────────────────────────
// Mueve TODAS las peticiones HTTP fuera del loop principal.
// El loop() queda libre para botones/display/sensores sin bloqueos.

static QueueHandle_t s_reportQueue = nullptr;

static void httpTask(void*) {
    unsigned long lastSend = 0;
    for (;;) {
        // 1. Registrar sensores en el backend UNA VEZ por sesión.
        //    Si todos los sensores ya tienen backendId (asignado por commDownloadConfig)
        //    se salta el bucle: evita llamadas PUT a /api/sensors/{id} sin JWT que
        //    devuelven 403 porque el endpoint requiere autenticación de usuario.
        if (!s_sensorsRegistered &&
            s_status.wifiConnected && !s_status.backendUrl.isEmpty() &&
            s_status.secadorId > 0) {
            bool allHaveId = true;
            for (int i = 0; i < NUM_SENSORES; i++) {
                if (sensores[i].backendId <= 0) { allHaveId = false; break; }
            }
            if (!allHaveId) {
                for (int i = 0; i < NUM_SENSORES; i++) {
                    commReportSensor(i);
                    vTaskDelay(pdMS_TO_TICKS(300));
                }
            }
            s_sensorsRegistered = true;
        }
        // 2. Procesar reportes de actuadores encolados (baja latencia)
        int idx;
        while (s_reportQueue && xQueueReceive(s_reportQueue, &idx, 0) == pdTRUE) {
            commReportActuator(idx);
        }
        // 3. Envío periódico de lecturas + sincronización
        unsigned long now = (unsigned long)(esp_timer_get_time() / 1000ULL);
        if (now - lastSend >= INTERVALO_ENVIO_MS) {
            commSendReadings();
            commSyncActuators();
            // Punto de retiro del Gravimet + alertas, para la OLED.
            commFetchDryingStatus();
            lastSend = now;
        }
        vTaskDelay(pdMS_TO_TICKS(50));  // cede al scheduler; no bloquea Core 1
    }
}

void commStartTask() {
    s_reportQueue = xQueueCreate(8, sizeof(int));
    // 12 KB: mbedTLS handshake needs ~6-8 KB; 8 KB was too tight for HTTPS PUT
    // triggered by rapid actuator reports stacking on the queue.
    xTaskCreatePinnedToCore(httpTask, "http_task", 12288, NULL, 1, NULL, 0);
    Serial.println("[Comm] Tarea HTTP iniciada en Core 0.");
}

void commQueueReport(int idx) {
    if (s_reportQueue) xQueueSend(s_reportQueue, &idx, 0);
}

// ── commSetGhId() — guarda ID directamente (sin HTTP) ─────────
void commSetGhId(int id) {
    s_status.secadorId = id;
    s_codigoVinculacion   = String(id);  // sync so commVincular() uses the updated ID
    guardarConfig();
    Serial.printf("[Config] GH ID actualizado a %d\n", id);
}

// ── commReiniciarWifi() — borra credenciales y reinicia ────────
void commReiniciarWifi() {
    Serial.println("[WiFi] Borrando credenciales y reiniciando...");
    WiFiManager wm;
    wm.resetSettings();   // borra SSID/password guardados en flash
    delay(300);
    ESP.restart();        // en el siguiente boot el portal se abre
}

// ── commSendLocation() — PATCH /api/secadores/{ghId}/location ──────
// Usa endpoint dedicado para dispositivos: no requiere JWT ni X-User-Id.
bool commSendLocation(double lat, double lng) {
    if (!s_status.wifiConnected || s_status.backendUrl.isEmpty() || s_status.secadorId <= 0) {
        Serial.println("[GPS] Sin WiFi/URL/GH ID — ubicacion no enviada.");
        return false;
    }

    StaticJsonDocument<128> doc;
    doc["latitude"]  = lat;
    doc["longitude"] = lng;
    String payload;
    serializeJson(doc, payload);

    HTTP_LOCK();
    HTTPClient http;
    String url = s_status.backendUrl + "/api/secadores/" +
                 String(s_status.secadorId) + "/location";
    http.begin(s_cliente, url);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("X-Device-Source", DEVICE_ID);
    http.addHeader("X-SISCAN-Key", DEVICE_API_KEY);
    http.setTimeout(TIMEOUT_HTTP_MS);
    int code = http.PATCH(payload);
    http.end();
    HTTP_UNLOCK();

    if (code == 200 || code == 201) {
        Serial.printf("[GPS] Ubicacion enviada: lat=%.6f lng=%.6f (HTTP %d)\n", lat, lng, code);
        return true;
    }
    Serial.printf("[GPS] Error enviando ubicacion: HTTP %d\n", code);
    return false;
}
