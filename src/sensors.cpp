#include "sensors.h"
#include <Preferences.h>

// ── Globals ────────────────────────────────────────────────────
Sensor sensores[MAX_SENSORES];
int    NUM_SENSORES = 0;

// ── Soporte multi-DHT22 ─────────────────────────────────────────
// A diferencia del SISCAN original (1 sola instancia DHT22 física),
// el secador tiene HASTA 5 unidades DHT22 físicas en pines distintos.
// Se mantiene una instancia DHT por cada GPIO único encontrado en la
// config de sensores (protocol == "DHT22").
// Un objeto DHT por CANAL del mux, no por GPIO: los seis comparten GPIO4.
//
// ⚠ Y tiene que ser uno por canal. La librería de Adafruit cachea la última
// lectura y la reutiliza si se la llama antes de 2 s. Con un solo objeto
// multiplexado, eso devuelve el valor del sensor ANTERIOR sin lanzar error:
// las cinco zonas reportan temperaturas plausibles y equivocadas. Es el bug
// más fácil de introducir aquí y el más difícil de detectar.
#define MAX_DHT_UNITS 8               // los 8 canales del 74HC4051
static DHT*  s_dhtObj[MAX_DHT_UNITS]  = { nullptr };
static int   s_dhtType[MAX_DHT_UNITS];
static float s_dhtTemp[MAX_DHT_UNITS];
static float s_dhtHum[MAX_DHT_UNITS];
static bool  s_dhtUsed[MAX_DHT_UNITS];
static int   s_muxActual = -1;

// El ACS712 salió del diseño (PCB rev. C). La corriente AC la mide el PZEM y
// la del riel DC el INA219, ambos desde energy.{h,cpp}.

// ── Helpers ────────────────────────────────────────────────────
/* ══════════════ Humedad del grano de café ══════════════════════
 *
 * El sensor es una sonda RESISTIVA de humedad de suelo (tipo FC-28): mide la
 * conductividad entre dos electrodos. Eso obliga a dos cosas.
 *
 * 1) LA RESPUESTA NO ES LINEAL. La conductividad del grano cae de forma
 *    aproximadamente exponencial al secarse, así que un `map()` de dos puntos
 *    —lo que había— reparte el error por toda la escala. Aquí se usa una CURVA
 *    de hasta 6 puntos (raw, %) interpolada por tramos, que se llena con
 *    lecturas reales contra el medidor de humedad de grano.
 *
 * 2) LA SENSIBILIDAD SE ACABA EN SECO. Por debajo de ~15 % de humedad el café
 *    pergamino es prácticamente un aislante y el ADC casi no se mueve: en el
 *    rango comercial (10-12 %) la sonda distingue muy poco. Por eso este valor
 *    NO reemplaza al método Gravimet para decidir cuándo retirar el café —
 *    sirve para seguir la tendencia del secado. El firmware avisa cuando la
 *    lectura entra en esa zona de baja resolución.
 *
 * Para exprimir toda la sensibilidad disponible:
 *   · atenuación ADC de 11 dB → aprovecha el rango completo 0-3,3 V;
 *   · 31 muestras y se toma la MEDIANA → descarta los picos que meten el WiFi
 *     y el chasquido de los relés (la media anterior sí se los tragaba);
 *   · suavizado exponencial entre lecturas → la curva no salta.
 */
#define MOIST_CAL_MAX     6
#define MOIST_SAMPLES    31      // impar: la mediana cae en una muestra real
#define MOIST_EMA_ALPHA 0.35f    // 0 = muy suave, 1 = sin suavizar
#define MOIST_LOW_RES_PCT 15.0f  // por debajo de esto la sonda casi no resuelve

struct MoistureCal {
    int   raw[MOIST_CAL_MAX];
    float pct[MOIST_CAL_MAX];
    int   n;
};
static MoistureCal s_moistCal = { {0}, {0}, 0 };
static int   s_moistureLastRaw = -1;
static float s_moistEma        = NAN;

/** Ordena la curva por raw ascendente — la interpolación lo exige. */
static void moistureCalSort() {
    for (int a = 1; a < s_moistCal.n; a++) {
        int   r = s_moistCal.raw[a]; float p = s_moistCal.pct[a];
        int   b = a - 1;
        while (b >= 0 && s_moistCal.raw[b] > r) {
            s_moistCal.raw[b+1] = s_moistCal.raw[b];
            s_moistCal.pct[b+1] = s_moistCal.pct[b];
            b--;
        }
        s_moistCal.raw[b+1] = r; s_moistCal.pct[b+1] = p;
    }
}

void moistureCalLoad() {
    Preferences p;
    p.begin("dryer_m", true);
    s_moistCal.n = p.getInt("n", 0);
    if (s_moistCal.n > MOIST_CAL_MAX) s_moistCal.n = MOIST_CAL_MAX;
    for (int i = 0; i < s_moistCal.n; i++) {
        char k[8];
        sprintf(k, "r_%d", i); s_moistCal.raw[i] = p.getInt(k, 0);
        sprintf(k, "p_%d", i); s_moistCal.pct[i] = p.getFloat(k, 0.0f);
    }
    p.end();
    moistureCalSort();
    if (s_moistCal.n >= 2)
        Serial.printf("[Hum Cafe] Curva de calibración: %d puntos\n", s_moistCal.n);
    else
        Serial.println("[Hum Cafe] Sin curva calibrada — se usa la recta de config.h. "
                       "Usa 'cal:cafe <humedad>' con el medidor de grano en la mano.");
}

static void moistureCalSave() {
    Preferences p;
    p.begin("dryer_m", false);
    p.putInt("n", s_moistCal.n);
    for (int i = 0; i < s_moistCal.n; i++) {
        char k[8];
        sprintf(k, "r_%d", i); p.putInt(k,   s_moistCal.raw[i]);
        sprintf(k, "p_%d", i); p.putFloat(k, s_moistCal.pct[i]);
    }
    p.end();
}

/** Lee el ADC: mediana de MOIST_SAMPLES muestras + suavizado exponencial. */
int moistureCafeReadRaw(int pin) {
    static bool attenSet = false;
    if (!attenSet) {
        // 11 dB = fondo de escala ~3,3 V. Sin esto el ADC satura cerca de 1,1 V
        // y se pierde la mayor parte del recorrido útil de la sonda.
        analogSetPinAttenuation(pin, ADC_11db);
        analogReadResolution(12);
        attenSet = true;
    }
    int m[MOIST_SAMPLES];
    for (int s = 0; s < MOIST_SAMPLES; s++) {
        m[s] = analogRead(pin);
        delayMicroseconds(300);
    }
    for (int a = 1; a < MOIST_SAMPLES; a++) {          // inserción: n pequeño
        int v = m[a], b = a - 1;
        while (b >= 0 && m[b] > v) { m[b+1] = m[b]; b--; }
        m[b+1] = v;
    }
    int mediana = m[MOIST_SAMPLES / 2];

    if (isnan(s_moistEma)) s_moistEma = (float)mediana;
    else s_moistEma += MOIST_EMA_ALPHA * ((float)mediana - s_moistEma);
    return (int)lroundf(s_moistEma);
}

/** raw → % de humedad. Curva por tramos si está calibrada; si no, la recta. */
float moistureCafePct(int raw) {
    float pct;
    if (s_moistCal.n >= 2) {
        if (raw <= s_moistCal.raw[0])                   pct = s_moistCal.pct[0];
        else if (raw >= s_moistCal.raw[s_moistCal.n-1]) pct = s_moistCal.pct[s_moistCal.n-1];
        else {
            pct = s_moistCal.pct[0];
            for (int i = 1; i < s_moistCal.n; i++) {
                if (raw > s_moistCal.raw[i]) continue;
                int   r0 = s_moistCal.raw[i-1], r1 = s_moistCal.raw[i];
                float p0 = s_moistCal.pct[i-1], p1 = s_moistCal.pct[i];
                float t  = (r1 == r0) ? 0.0f : (float)(raw - r0) / (float)(r1 - r0);
                pct = p0 + t * (p1 - p0);
                break;
            }
        }
    } else {
        // Sensor resistivo: seco = raw bajo, húmedo = raw alto.
        pct = 100.0f * (float)(raw - MOISTURE_CAFE_RAW_DRY) /
                       (float)(MOISTURE_CAFE_RAW_WET - MOISTURE_CAFE_RAW_DRY);
    }
    if (pct < 0.0f)   pct = 0.0f;
    if (pct > 100.0f) pct = 100.0f;
    return pct;
}

int   moistureCafeLastRaw()  { return s_moistureLastRaw; }
bool  moistureCafeCalibrated(){ return s_moistCal.n >= 2; }
/** true si la lectura cayó donde la sonda ya casi no distingue. */
bool  moistureCafeLowRes(float pct) { return pct < MOIST_LOW_RES_PCT; }

/** Captura el raw actual y lo asocia a la humedad real del medidor de grano. */
bool moistureCafeAddPoint(float pctReal) {
    if (pctReal < 0.0f || pctReal > 100.0f) return false;
    int raw = moistureCafeReadRaw(PIN_HUMEDAD_CAFE);

    // Si ya hay un punto con un raw casi igual, se reemplaza en vez de duplicar.
    for (int i = 0; i < s_moistCal.n; i++) {
        if (abs(s_moistCal.raw[i] - raw) < 25) {
            s_moistCal.pct[i] = pctReal; s_moistCal.raw[i] = raw;
            moistureCalSort(); moistureCalSave();
            Serial.printf("[Hum Cafe] Punto actualizado: raw=%d → %.1f%%\n", raw, pctReal);
            return true;
        }
    }
    if (s_moistCal.n >= MOIST_CAL_MAX) {
        Serial.printf("[Hum Cafe] Curva llena (%d puntos). Usa 'cal:cafe:reset' primero.\n", MOIST_CAL_MAX);
        return false;
    }
    s_moistCal.raw[s_moistCal.n] = raw;
    s_moistCal.pct[s_moistCal.n] = pctReal;
    s_moistCal.n++;
    moistureCalSort(); moistureCalSave();
    Serial.printf("[Hum Cafe] Punto %d guardado: raw=%d → %.1f%%\n", s_moistCal.n, raw, pctReal);
    if (s_moistCal.n == 1)
        Serial.println("[Hum Cafe] Falta al menos otro punto (con el grano en otra humedad) para que la curva sirva.");
    return true;
}

void moistureCafeResetCal() {
    s_moistCal.n = 0;
    moistureCalSave();
    s_moistEma = NAN;
    Serial.println("[Hum Cafe] Curva borrada — vuelve a la recta de config.h.");
}

void moistureCafePrintCal() {
    Serial.println("[Hum Cafe] ── Curva de calibración ──────────────");
    if (s_moistCal.n < 2)
        Serial.printf("  Sin curva (%d punto/s). Recta de respaldo: raw %d=0%% .. %d=100%%\n",
                      s_moistCal.n, MOISTURE_CAFE_RAW_DRY, MOISTURE_CAFE_RAW_WET);
    for (int i = 0; i < s_moistCal.n; i++)
        Serial.printf("  [%d] raw=%-5d → %.1f %%\n", i, s_moistCal.raw[i], s_moistCal.pct[i]);
    Serial.printf("  Lectura actual: raw=%d → %.1f %%\n",
                  s_moistureLastRaw, moistureCafePct(s_moistureLastRaw));
    Serial.println("  Cómo calibrar: pon la sonda en el café, mide con el medidor de grano");
    Serial.println("  y escribe 'cal:cafe <humedad>'. Repite en varias humedades del secado.");
    Serial.println("[Hum Cafe] ──────────────────────────────────────");
}

static void setSensorMeta(int i) {
    const char* t = sensores[i].tipo;
    bool isTemp = (strncmp(t, "TEMPERATURE", 11) == 0);
    bool isHum  = (strncmp(t, "HUMIDITY", 8) == 0);
    if      (isTemp)                    { strcpy(sensores[i].unidad, "C");   strcpy(sensores[i].icono, "TEMP"); }
    else if (isHum)                     { strcpy(sensores[i].unidad, "%");   strcpy(sensores[i].icono, "GOTA"); }
    else if (strcmp(t, "CURRENT") == 0) { strcpy(sensores[i].unidad, "A");   strcpy(sensores[i].icono, "RAYO"); }
    else                                 { strcpy(sensores[i].unidad, "");    strcpy(sensores[i].icono, "TEMP"); }
}

// ── sensorsMuxSelect() ────────────────────────────────────────
// Conmuta el 74HC4051 y espera su asentamiento. Hay que llamarla ANTES del
// pulso de inicio del DHT, nunca en medio de una trama.
void sensorsMuxSelect(int channel) {
    if (channel < 0 || channel > 7) return;
    if (channel == s_muxActual) return;
    digitalWrite(PIN_MUX_S0, (channel     ) & 1);
    digitalWrite(PIN_MUX_S1, (channel >> 1) & 1);
    digitalWrite(PIN_MUX_S2, (channel >> 2) & 1);
    s_muxActual = channel;
    delay(MUX_SETTLE_MS);
}

// Crea un objeto DHT por canal del mux declarado en la config.
static void initDHTObjects() {
    for (int i = 0; i < MAX_DHT_UNITS; i++) {
        delete s_dhtObj[i];
        s_dhtObj[i]  = nullptr;
        s_dhtUsed[i] = false;
        s_dhtTemp[i] = NAN;
        s_dhtHum[i]  = NAN;
        s_dhtType[i] = DHT22;
    }
    for (int i = 0; i < NUM_SENSORES; i++) {
        const char* pr = sensores[i].protocol;
        bool es22 = (strcmp(pr, "DHT22") == 0);
        bool es11 = (strcmp(pr, "DHT11") == 0);
        if (!es22 && !es11) continue;
        int ch = sensores[i].muxCh;
        if (ch < 0 || ch >= MAX_DHT_UNITS) continue;
        if (s_dhtUsed[ch]) continue;
        s_dhtUsed[ch] = true;
        s_dhtType[ch] = es22 ? DHT22 : DHT11;
        s_dhtObj[ch]  = new DHT(PIN_DHT_BUS, s_dhtType[ch]);
        s_dhtObj[ch]->begin();
        Serial.printf("[Sensors] DHT%d en canal Y%d del mux (GPIO%d)\n",
                      s_dhtType[ch], ch, PIN_DHT_BUS);
    }
}

// ── Config por defecto: PCB rev. C ────────────────────────────
// Cuatro DHT22 dentro de la cámara y un DHT11 exterior, todos por el mux, más
// la sonda de humedad de grano. Los canales siguen la tabla de la sección 6 de
// `Pcb/secador_cafe_pcb/CLAUDE.md`.
//
// El canal Y4 (J_DHT5) queda LIBRE a propósito: la propuesta aprobada
// compromete cinco puntos de medida —exterior, tope, dos en la cama y salida
// de aire—, que son exactamente los declarados aquí. J_DHT5 y los canales Y6-Y7
// quedan para expansión sin tocar el contrato del backend.
static void sensorsLoadDefaults() {
    NUM_SENSORES = 0;

    // DHT11 — exterior (temperatura y humedad fuera del secador)
    auto addDHT = [&](const char* nameT, const char* nameH,
                      const char* tyT, const char* tyH,
                      const char* proto, int ch) {
        int t = NUM_SENSORES++;
        strncpy(sensores[t].nombre, nameT, 31);
        strncpy(sensores[t].tipo,   tyT,   23);
        strncpy(sensores[t].protocol, proto, 15);
        sensores[t].gpioPin = PIN_DHT_BUS; sensores[t].muxCh = ch;
        sensores[t].backendId = 0;
        sensores[t].conectado = false; sensores[t].valor = 0.0f;
        setSensorMeta(t);

        int h = NUM_SENSORES++;
        strncpy(sensores[h].nombre, nameH, 31);
        strncpy(sensores[h].tipo,   tyH,   23);
        strncpy(sensores[h].protocol, proto, 15);
        sensores[h].gpioPin = PIN_DHT_BUS; sensores[h].muxCh = ch;
        sensores[h].backendId = 0;
        sensores[h].conectado = false; sensores[h].valor = 0.0f;
        setSensorMeta(h);
    };

    addDHT("T Cama Inf", "H Cama Inf",
           "TEMPERATURE_CAMA_INFERIOR", "HUMIDITY_CAMA_INFERIOR",
           "DHT22", MUX_CH_CAMARA_1);   // J_DHT1 — entrada de aire, bajo la cama

    addDHT("T Cama Sup", "H Cama Sup",
           "TEMPERATURE_CAMA_SUPERIOR", "HUMIDITY_CAMA_SUPERIOR",
           "DHT22", MUX_CH_CAMARA_2);   // J_DHT2 — capa superior de la cama

    addDHT("T Tope", "H Tope",
           "TEMPERATURE_TOPE", "HUMIDITY_TOPE",
           "DHT22", MUX_CH_CAMARA_3);   // J_DHT3 — centro, parte alta del recinto

    addDHT("T Salida", "H Salida",
           "TEMPERATURE_SALIDA_AIRE", "HUMIDITY_SALIDA_AIRE",
           "DHT22", MUX_CH_CAMARA_4);   // J_DHT4 — salida de aire

    addDHT("T Exterior", "H Exterior",
           "TEMPERATURE_EXTERIOR", "HUMIDITY_EXTERIOR",
           "DHT11", MUX_CH_EXTERIOR);   // J_DHT6 — ambiente, fuera del secador

    // Humedad del grano de café — salida analógica A0 → ADC GPIO 34
    // Lectura: seco=valor alto (~3200), húmedo=valor bajo (~1200). Calibrar en config.h.
    {
        int m = NUM_SENSORES++;
        strncpy(sensores[m].nombre,   "Hum Cafe",           31);
        strncpy(sensores[m].tipo,     "HUMIDITY_CAFE_GRANO", 23);
        strncpy(sensores[m].protocol, "ADC_MOISTURE",        15);
        sensores[m].gpioPin = PIN_HUMEDAD_CAFE;
        sensores[m].muxCh = -1;
        sensores[m].backendId = 0;
        sensores[m].conectado = false; sensores[m].valor = 0.0f;
        setSensorMeta(m);
    }

    Serial.printf("[Sensors] Defaults cargados: %d sensores "
                  "(4x DHT22 + 1x DHT11 por mux en GPIO%d + HumCafe GPIO%d)\n",
                  NUM_SENSORES, PIN_DHT_BUS, PIN_HUMEDAD_CAFE);
}

// ── sensorsLoadDynamic() ───────────────────────────────────────
// cfg_ver 2 = DHT11 exterior (GPIO5) + DHT22 interior (GPIO4) + DIGITAL_MOISTURE
// Si la versión guardada es anterior, borra y recarga defaults automáticamente.
#define SENSOR_CFG_VER 8   // v8: vuelta al DevKitC — mux en 4/5/14/15

void sensorsLoadDynamic() {
    Preferences p;
    p.begin("dryer_s", false);
    int ver = p.getInt("cfg_ver", 0);
    int cnt = p.getInt("cnt", 0);

    if (cnt <= 0 || ver < SENSOR_CFG_VER) {
        if (ver < SENSOR_CFG_VER && cnt > 0)
            Serial.printf("[Sensors] Config v%d obsoleta → reseteando a v%d\n", ver, SENSOR_CFG_VER);
        p.clear();
        p.putInt("cfg_ver", SENSOR_CFG_VER);
        p.end();
        sensorsLoadDefaults();
        initDHTObjects();
        return;
    }

    p.putInt("cfg_ver", SENSOR_CFG_VER);  // actualiza versión al cargar desde backend
    NUM_SENSORES = min(cnt, (int)MAX_SENSORES);
    for (int i = 0; i < NUM_SENSORES; i++) {
        char k[8];
        sprintf(k, "id_%d", i); sensores[i].backendId = p.getInt(k, 0);
        sprintf(k, "nm_%d", i); strncpy(sensores[i].nombre,   p.getString(k, "Sensor").c_str(),                31);
        sprintf(k, "ty_%d", i); strncpy(sensores[i].tipo,     p.getString(k, "TEMPERATURE_EXTERIOR").c_str(), 23);
        sprintf(k, "pr_%d", i); strncpy(sensores[i].protocol, p.getString(k, "DHT22").c_str(),                 15);
        sprintf(k, "gp_%d", i); sensores[i].gpioPin = p.getInt(k, 0);
        // -1 = el sensor no pasa por el mux. Una config vieja sin este campo
        // devuelve -1 y sus DHT simplemente no se instancian, que es el fallo
        // seguro: mejor sin lectura que con la lectura del vecino.
        sprintf(k, "mx_%d", i); sensores[i].muxCh = p.getInt(k, -1);
        sensores[i].conectado = false;
        sensores[i].valor     = 0.0f;
        setSensorMeta(i);
    }
    p.end();

    Serial.printf("[Sensors] Config cargada desde backend: %d sensores\n", NUM_SENSORES);
    initDHTObjects();
}

// ── sensorsInit() ─────────────────────────────────────────────
void sensorsInit() {
    // Primero los pines de selección del mux: si quedan flotantes, el
    // 74HC4051 conmuta solo y las zonas se mezclan sin dar error.
    pinMode(PIN_MUX_S0, OUTPUT);
    pinMode(PIN_MUX_S1, OUTPUT);
    pinMode(PIN_MUX_S2, OUTPUT);
    digitalWrite(PIN_MUX_S0, LOW);
    digitalWrite(PIN_MUX_S1, LOW);
    digitalWrite(PIN_MUX_S2, LOW);

    sensorsLoadDynamic();

    // GPIO 34 (A0 humedad café) es ADC input-only — no necesita pinMode.
    moistureCalLoad();

    Serial.printf("[Sensors] Modulo inicializado. Mux 74HC4051 en S0=%d S1=%d S2=%d, bus=%d.\n",
                  PIN_MUX_S0, PIN_MUX_S1, PIN_MUX_S2, PIN_DHT_BUS);
}

// ── sensorsRead() ─────────────────────────────────────────────
// Refresca la caché de cada unidad DHT22 física. Solo actualiza en
// lectura válida; una lectura fallida conserva el último valor bueno
// (el frontend sigue mostrando datos reales en vez de quedar en blanco).
static void refreshDHTCache() {
    for (int ch = 0; ch < MAX_DHT_UNITS; ch++) {
        if (!s_dhtObj[ch]) continue;
        sensorsMuxSelect(ch);
        // force=true en la temperatura obliga la transacción de 40 bits; la
        // humedad que va detrás reutiliza esa misma trama, no lanza otra.
        float t = s_dhtObj[ch]->readTemperature(false, true);
        float h = s_dhtObj[ch]->readHumidity(false);
        if (!isnan(t) && t > -40.0f && t < 80.0f)   s_dhtTemp[ch] = t;
        if (!isnan(h) && h >= 0.0f  && h <= 100.0f) s_dhtHum[ch]  = h;
    }
}

SensorReadings sensorsRead() {
    SensorReadings result;
    result.timestamp = millis();
    refreshDHTCache();

    for (int i = 0; i < NUM_SENSORES; i++) {
        const char* pr = sensores[i].protocol;
        const char* ty = sensores[i].tipo;
        float val = NAN;
        bool  ok  = false;

        if (strcmp(pr, "DHT22") == 0 || strcmp(pr, "DHT11") == 0) {
            int idx = sensores[i].muxCh;
            if (idx >= 0 && idx < MAX_DHT_UNITS && s_dhtObj[idx]) {
                bool isTemp = (strncmp(ty, "TEMPERATURE", 11) == 0);
                val = isTemp ? s_dhtTemp[idx] : s_dhtHum[idx];
                if (!isnan(val))
                    ok = isTemp ? (val > -40.0f && val < 80.0f) : (val >= 0.0f && val <= 100.0f);
            }
        } else if (strcmp(pr, "ADC_MOISTURE") == 0) {
            int raw = moistureCafeReadRaw(sensores[i].gpioPin);
            val = moistureCafePct(raw);
            ok  = (raw > 20 && raw < 4080);
            s_moistureLastRaw = raw;
            Serial.printf("[Hum Cafe] raw=%d → %.1f%%  (%s)\n",
                          raw, val, s_moistCal.n >= 2 ? "curva calibrada" : "sin calibrar");
        }

        sensores[i].conectado = ok;
        sensores[i].valor     = ok ? val : 0.0f;
    }

    // Consolidar por tipo en la estructura de control
    for (int i = 0; i < NUM_SENSORES; i++) {
        if (!sensores[i].conectado) continue;
        const char* ty = sensores[i].tipo;
        float v = sensores[i].valor;

        if      (strcmp(ty, "TEMPERATURE_EXTERIOR")      == 0) { result.tempExterior      = v; result.valid = true; }
        else if (strcmp(ty, "TEMPERATURE_TOPE")          == 0) { result.tempTope          = v; result.valid = true; }
        else if (strcmp(ty, "TEMPERATURE_CAMA_INFERIOR") == 0) { result.tempCamaInferior  = v; result.valid = true; }
        else if (strcmp(ty, "TEMPERATURE_CAMA_SUPERIOR") == 0) { result.tempCamaSuperior  = v; result.valid = true; }
        else if (strcmp(ty, "TEMPERATURE_SALIDA_AIRE")   == 0) { result.tempSalidaAire    = v; result.valid = true; }
        else if (strcmp(ty, "TEMPERATURE_AMBIENTE")      == 0) { result.tempAmbiente      = v; result.valid = true; }
        else if (strcmp(ty, "HUMIDITY_EXTERIOR")         == 0) result.humExterior      = v;
        else if (strcmp(ty, "HUMIDITY_TOPE")             == 0) result.humTope          = v;
        else if (strcmp(ty, "HUMIDITY_CAMA_INFERIOR")    == 0) result.humCamaInferior  = v;
        else if (strcmp(ty, "HUMIDITY_CAMA_SUPERIOR")    == 0) result.humCamaSuperior  = v;
        else if (strcmp(ty, "HUMIDITY_SALIDA_AIRE")      == 0) result.humSalidaAire    = v;
        else if (strcmp(ty, "HUMIDITY_AMBIENTE")         == 0) result.humAmbiente      = v;
        else if (strcmp(ty, "HUMIDITY_CAFE_GRANO")       == 0) result.humCafeGrano     = v;
    }
    return result;
}

void sensorsPrintSerial(const SensorReadings& r) {
    Serial.println("[Sensores] ─────────────────────────────");
    for (int i = 0; i < NUM_SENSORES; i++) {
        if (strcmp(sensores[i].protocol, "DIGITAL_MOISTURE") == 0) {
            int raw = digitalRead(sensores[i].gpioPin);
            Serial.printf("  %-14s: %s  D0=%d (%s)  gpio=%d\n",
                sensores[i].nombre,
                sensores[i].conectado ? "OK " : "---",
                raw, raw == LOW ? "HUMEDO" : "SECO",
                sensores[i].gpioPin);
        } else {
            Serial.printf("  %-14s: %s  %.2f %s  (id=%d, gpio=%d)\n",
                sensores[i].nombre,
                sensores[i].conectado ? "OK " : "---",
                sensores[i].valor,
                sensores[i].unidad,
                sensores[i].backendId,
                sensores[i].gpioPin);
        }
    }
    Serial.printf("[Sensors] CamaInf:%.1fC CamaSup:%.1fC Tope:%.1fC Salida:%.1fC Control:%.1fC | %s\n",
        r.tempCamaInferior, r.tempCamaSuperior, r.tempTope, r.tempSalidaAire,
        r.tempControl(), r.valid ? "OK" : "ERROR");
}

// ── sensorsSelfTest() ─────────────────────────────────────────
// Chequeo de arranque: el DHT22 necesita ~2 s entre lecturas, así que se
// hacen 3 pasadas espaciadas para dar oportunidad a sensores lentos de
// responder antes de declararlos desconectados. Un sensor se considera OK
// si respondió en CUALQUIERA de las pasadas.
int sensorsSelfTest() {
    Serial.println("[SelfTest] Verificando sensores (3 pasadas, ~6 s)...");
    bool ok[MAX_SENSORES] = { false };

    for (int pass = 0; pass < 3; pass++) {
        sensorsRead();
        for (int i = 0; i < NUM_SENSORES; i++) {
            if (sensores[i].conectado) ok[i] = true;
        }
        if (pass < 2) delay(2100);   // respeta el intervalo mínimo del DHT22
    }

    int fallas = 0;
    Serial.println("[SelfTest] ── Resultado ─────────────────────");
    for (int i = 0; i < NUM_SENSORES; i++) {
        sensores[i].conectado = ok[i];
        if (!ok[i]) fallas++;
        Serial.printf("  %-14s gpio=%-2d  %s\n",
            sensores[i].nombre, sensores[i].gpioPin,
            ok[i] ? "OK" : ">>> SIN RESPUESTA — revisar cableado <<<");
    }
    Serial.printf("[SelfTest] %d de %d sensores sin respuesta.\n", fallas, NUM_SENSORES);
    return fallas;
}
