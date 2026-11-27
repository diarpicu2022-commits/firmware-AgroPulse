#include "actuators.h"
#include "control.h"
#include <Preferences.h>

// ── Globals ────────────────────────────────────────────────────
Actuador actuadores[MAX_ACTUADORES];
int      NUM_ACTUADORES = 0;

static ActuatorState s_autoState;

/* Permiso latcheado para actuatorsHeaterTick().
 *
 * El tick corre en cada vuelta de loop() para darle resolución al PWM del PID,
 * pero NO reevalúa la seguridad: solo obedece este flag, que únicamente
 * actuatorsAutoControl() escribe, a cadencia de sensor (10 s). Así la cadena de
 * seguridad —sonda creíble, corte de 50 °C, permisos del protocolo— sigue
 * teniendo un único punto de decisión, y una estrategia de control nueva no
 * puede saltárselo por mucho ciclo de trabajo que pida. */
static bool s_heaterPermitido = false;

// ── Fallback: los 3 canales SSR del PCB rev. C ───────────────────
// Los tres están conectados. El cuarto canal que existía con el módulo de relés
// desapareció al reasignar GPIO17 al TX del PZEM; el firmware lo declaraba como
// «reservado, sin conectar» y nunca lo accionó.

static void actuatorsLoadDefaults() {
    NUM_ACTUADORES = 3;
    const struct { const char* nm; const char* ty; int pin; bool con; } D[3] = {
        {"Ventiladores",        "FAN",    PIN_RELE_VENTILADORES, true },
        {"Calefactor",          "HEATER", PIN_RELE_CALEFACTOR,   true },
        {"Luces incandescentes","LIGHT",  PIN_RELE_LUCES,        true },
    };
    for (int i = 0; i < 3; i++) {
        strncpy(actuadores[i].nombre, D[i].nm, 31);
        strncpy(actuadores[i].tipo,   D[i].ty, 15);
        actuadores[i].pin       = D[i].pin;
        actuadores[i].activeLow = ACT_ACTIVE_LOW;
        actuadores[i].estado    = false;
        actuadores[i].backendId = 0;
        actuadores[i].conectado = D[i].con;
    }
    Serial.printf("[Actuators] Config por defecto (PCB rev. C): Ventiladores(%d) + Calefactor(%d) + Luces(%d). ULN2803: HIGH = ON.\n",
                  PIN_RELE_VENTILADORES, PIN_RELE_CALEFACTOR, PIN_RELE_LUCES);
}

// ── actuatorsLoadDynamic() ────────────────────────────────────
// Al subir ACT_CFG_VER se borra la config guardada en NVS y se recarga la de
// fábrica. v4 es OBLIGATORIA: la v3 tenía 3 calefactores en GPIO 16/17 que no
// existen en este montaje, y dejaba el relé de luces (GPIO 13) sin declarar.
#define ACT_CFG_VER 7   // v7: vuelta al DevKitC — FAN(26) + HEATER(27) + LIGHT(16).
                        // Se SUBE aunque el mapa vuelva al de v5: bajarlo dejaria
                        // sin resetear a un equipo grabado con v6 (T-Call) — FAN(26) + HEATER(27) + LIGHT(16),
                        // 3 canales, ULN2803 activo en HIGH.
                        // SUBIRLO ES OBLIGATORIO: un equipo ya grabado tiene
                        // en NVS el mapa viejo, con las luces en GPIO13. Ese
                        // pin ahora es el boton "abajo", y el firmware lo
                        // conduciria como salida contra un pulsador a masa.

void actuatorsLoadDynamic() {
    Preferences p;
    p.begin("dryer_a", false);
    int ver = p.getInt("cfg_ver", 0);
    int cnt = p.getInt("cnt", 0);

    if (cnt <= 0 || ver < ACT_CFG_VER) {
        if (ver < ACT_CFG_VER && cnt > 0)
            Serial.printf("[Actuators] Config v%d obsoleta → reseteando a v%d\n", ver, ACT_CFG_VER);
        p.clear();
        p.putInt("cfg_ver", ACT_CFG_VER);
        p.end();
        actuatorsLoadDefaults();
        return;
    }

    NUM_ACTUADORES = min(cnt, (int)MAX_ACTUADORES);
    for (int i = 0; i < NUM_ACTUADORES; i++) {
        char k[8];
        sprintf(k, "id_%d", i); actuadores[i].backendId = p.getInt(k, 0);
        sprintf(k, "nm_%d", i); strncpy(actuadores[i].nombre, p.getString(k, "Actuador").c_str(), 31);
        sprintf(k, "ty_%d", i);
        String tipo = p.getString(k, "");
        if (tipo.isEmpty()) {
            String nomLow = String(actuadores[i].nombre); nomLow.toLowerCase();
            if      (nomLow.indexOf("calef") >= 0 || nomLow.indexOf("heat") >= 0) tipo = "HEATER";
            else if (nomLow.indexOf("luc")   >= 0 || nomLow.indexOf("light") >= 0
                  || nomLow.indexOf("bombill") >= 0)                              tipo = "LIGHT";
            else                                                                  tipo = "FAN";
        }
        strncpy(actuadores[i].tipo, tipo.c_str(), 15);

        sprintf(k, "gp_%d", i); actuadores[i].pin = p.getInt(k, 0);
        if (actuadores[i].pin <= 0) {
            if      (strcmp(actuadores[i].tipo, "HEATER") == 0) actuadores[i].pin = PIN_RELE_CALEFACTOR;
            else if (strcmp(actuadores[i].tipo, "LIGHT")  == 0) actuadores[i].pin = PIN_RELE_LUCES;
            else                                                actuadores[i].pin = PIN_RELE_VENTILADORES;
            Serial.printf("  [Config] Act[%d] pin=0 -> fallback GPIO %d por tipo %s\n",
                          i, actuadores[i].pin, actuadores[i].tipo);
        }
        actuadores[i].activeLow = ACT_ACTIVE_LOW;  // ULN2803A del PCB: HIGH = ON
        actuadores[i].estado    = false;
        sprintf(k, "cn_%d", i); actuadores[i].conectado = p.getBool(k, true);
    }
    p.end();
    Serial.printf("[Actuators] Config cargada: %d actuadores\n", NUM_ACTUADORES);
}

/* Pines que ningún actuador puede tocar.
 *
 * Importa porque el pin de un actuador puede venir del backend por NVS: basta
 * un dedo torcido en el panel para que el firmware conduzca como salida un pin
 * cableado a un pulsador contra masa, o para que pise el bus I2C. */
static bool esPinReservado(int pin) {
    if (pin == PIN_BTN_UP     || pin == PIN_BTN_DOWN ||
        pin == PIN_BTN_SELECT || pin == PIN_BTN_BACK) return true;
    switch (pin) {
        case 1:  case 3:                      // consola USB
        case 21: case 22:                     // I2C: OLED e INA219
        case 34: case 35:                     // solo entrada: no pueden ser salida
            return true;
        default:
            return false;
    }
}

// ── actuatorsSetupGPIO() ──────────────────────────────────────
// Deja cada canal del módulo en reposo y, sobre todo, MANEJADO. Un pin que
// nunca recibe pinMode(OUTPUT) queda como entrada de alta impedancia: el opto
// del módulo de relés recibe una corriente de fuga que enciende su LED en rojo
// tenue pero jamás dispara el relé. Eso era exactamente lo que le pasaba al
// canal 3.
//
// El orden importa: digitalWrite() ANTES de pinMode(). Así el latch de salida
// ya vale HIGH (= relé en reposo, porque son activos en LOW) en el instante en
// que el pin pasa a ser salida, y no hay un pulso a 0 V que haga clic al relé
// en cada arranque.
void actuatorsSetupGPIO() {
    for (int i = 0; i < NUM_ACTUADORES; i++) {
        if (actuadores[i].pin <= 0) continue;
        if (esPinReservado(actuadores[i].pin)) {
            Serial.printf("[Actuators] WARN: GPIO %d esta reservado — actuador '%s' deshabilitado\n",
                          actuadores[i].pin, actuadores[i].nombre);
            actuadores[i].pin = 0;
            continue;
        }
        const int reposo = actuadores[i].activeLow ? HIGH : LOW;
        digitalWrite(actuadores[i].pin, reposo);   // precarga el latch...
        pinMode(actuadores[i].pin, OUTPUT);        // ...y recién ahí es salida
        digitalWrite(actuadores[i].pin, reposo);   // reafirma tras el cambio de modo
        actuadores[i].estado = false;
    }

    pinMode(PIN_BTN_UP,     INPUT_PULLUP);
    pinMode(PIN_BTN_DOWN,   INPUT_PULLUP);
    pinMode(PIN_BTN_SELECT, INPUT_PULLUP);
    pinMode(PIN_BTN_BACK,   INPUT_PULLUP);
}

// ── actuatorsSafeBoot() ───────────────────────────────────────
// Se llama de PRIMERO en setup(), antes de WiFi, OLED y NVS. Solo pone los
// cuatro GPIO del módulo en reposo, sin depender de la config guardada: entre
// el reset del ESP32 y actuatorsInit() pasan varios segundos, y durante ese
// rato los pines flotantes pueden dejar relés enganchados.
void actuatorsSafeBoot() {
    const int pines[3] = { PIN_RELE_VENTILADORES, PIN_RELE_CALEFACTOR,
                           PIN_RELE_LUCES };
    const int reposo = ACT_ACTIVE_LOW ? HIGH : LOW;
    for (int i = 0; i < 3; i++) {
        digitalWrite(pines[i], reposo);   // ULN2803 en reposo = SSR apagado
        pinMode(pines[i], OUTPUT);
        digitalWrite(pines[i], reposo);
    }
    Serial.printf("[Actuators] Arranque seguro: 3 canales SSR en reposo (nivel %s).\n",
                  reposo ? "HIGH" : "LOW");
}

// ── actuatorsInit() ───────────────────────────────────────────
void actuatorsInit() {
    actuatorsLoadDynamic();
    actuatorsSetupGPIO();
    Serial.println("[Actuators] ── Config de hardware ──────────────────");
    for (int i = 0; i < NUM_ACTUADORES; i++) {
        Serial.printf("  [%d] %-12s tipo=%-6s  GPIO%-2d  activeLow=%d  (ULN2803+SSR: HIGH=ON)\n",
            i, actuadores[i].nombre, actuadores[i].tipo,
            actuadores[i].pin, actuadores[i].activeLow);
    }
    Serial.println("[Actuators] ────────────────────────────────────────");
}

// ── actuatorsApply() ─────────────────────────────────────────
void actuatorsApply(int idx) {
    if (idx < 0 || idx >= NUM_ACTUADORES) return;
    Actuador& a = actuadores[idx];
    if (a.pin <= 0) return;

    bool gpioLevel = (a.activeLow ? !a.estado : a.estado);
    digitalWrite(a.pin, gpioLevel ? HIGH : LOW);
    Serial.printf("[Actuator] %-12s GPIO%-2d -> %-9s  [activeLow=%d  gpio=%s]\n",
        a.nombre, a.pin, a.estado ? "ON" : "OFF", a.activeLow, gpioLevel ? "HIGH" : "LOW");

    if (strcmp(a.tipo, "FAN")    == 0) s_autoState.fan    = a.estado;
    if (strcmp(a.tipo, "HEATER") == 0) s_autoState.heater = a.estado;
    if (strcmp(a.tipo, "LIGHT")  == 0) s_autoState.light  = a.estado;
}

// ── actuatorsAutoControl() ────────────────────────────────────
// thresholds se recalcula cada ciclo en protocol.cpp según el protocolo
// activo (A/B/C/D) y se pasa aquí ya resuelto — este módulo no conoce
// protocolos, solo aplica histéresis simple sobre la temperatura de la
// cama de café (readings.tempControl()).
void actuatorsAutoControl(const SensorReadings& readings,
                          const ActuatorThresholds& thresholds,
                          ActuatorState& state) {
    if (!readings.valid) return;

    /* FAIL-SAFE: sin temperatura de control creíble no se calienta.
     *
     * Antes bastaba con `valid`, que lo activa cualquier temperatura —incluida
     * la exterior sola—. Con la sonda interior caída, tempControl() devolvía
     * 0.0 y la histéresis lo leía como frío extremo: calefactor ENCENDIDO de
     * forma indefinida, con el grano dentro y sin nadie mirando.
     *
     * Ahora, si no hay lectura creíble: calefactor OFF a la fuerza y el
     * ventilador se deja como esté (mover aire nunca daña el grano; calentar
     * a ciegas sí). Se avisa una sola vez por episodio para no inundar el log. */
    if (!readings.hasControlTemperature()) {
        static bool avisado = false;
        if (state.heater || !avisado) {
            Serial.printf("[Auto] SIN TEMPERATURA DE CONTROL VALIDA (%.1f°C) — "
                          "calefactor forzado a OFF.\n", readings.tempControl());
            avisado = true;
        }
        state.heater      = false;
        s_heaterPermitido = false;   // el tick del PWM queda mudo hasta nueva orden
        for (int i = 0; i < NUM_ACTUADORES; i++) {
            if (!actuadores[i].conectado || actuadores[i].pin <= 0) continue;
            if (strcmp(actuadores[i].tipo, "HEATER") != 0) continue;
            if (!actuadores[i].estado) continue;
            actuadores[i].estado = false;
            actuatorsApply(i);
        }
        return;
    }

    float tCtrl = readings.tempControl();

    // Corte de seguridad absoluto: por encima de TEMP_SEGURIDAD_MAX_C el
    // calefactor se apaga sin importar protocolo o histéresis (Cenicafé:
    // >50°C daña el grano irreversiblemente).
    bool emergencia = tCtrl >= TEMP_SEGURIDAD_MAX_C;

    // La decisión se toma UNA vez por tipo, a partir de la temperatura y del
    // estado agregado, y después se aplica a todos los actuadores de ese tipo.
    //
    // Antes la histéresis se evaluaba dentro del bucle contra el mismo flag
    // compartido (state.heater), así que el primer calefactor lo ponía en true
    // y los demás ya no cumplían la condición de encendido: nunca arrancaban.
    // Con un solo calefactor no se notaba; con dos o más, los canales extra
    // quedaban muertos.
    bool quiereFan = state.fan;

    if (!state.fan && tCtrl > thresholds.fanOnThreshold)       quiereFan = true;
    else if (state.fan && tCtrl < thresholds.fanOffThreshold)  quiereFan = false;

    /* El calefactor lo decide control.cpp, que implementa las dos estrategias
     * que la propuesta compromete comparar (On-Off y PID). En modo On-Off la
     * histéresis es la misma de siempre, movida sin retocar; en modo PID lo que
     * vuelve es el estado instantáneo de la ventana PWM.
     *
     * El setpoint que necesita el PID es el centro de la banda de histéresis
     * que ya resolvió protocol.cpp — así hay UNA sola fuente para la
     * temperatura objetivo (la tabla de protocolos) y cambiar de estrategia no
     * cambia a qué temperatura se seca. */
    const float setpoint = (thresholds.heaterOnThreshold + thresholds.heaterOffThreshold) * 0.5f;
    bool quiereHeater = controlHeaterDemand(tCtrl, setpoint,
                                            thresholds.heaterOnThreshold,
                                            thresholds.heaterOffThreshold,
                                            state.heater);

    // El corte de seguridad va DESPUÉS y gana siempre. Se le deja ver la
    // medida al controlador antes de vetarlo para que su integrador se
    // descargue en vez de quedar cargado esperando el próximo permiso.
    if (emergencia) quiereHeater = false;

    /* Permisos del protocolo: se aplican DESPUÉS de la histéresis y mandan
     * sobre ella. Es la última palabra del firmware, para que ningún setpoint
     * mal puesto —ni un protocolo nuevo mal rellenado— pueda encender algo que
     * el diseño experimental prohíbe. Solo pueden APAGAR, nunca encender. */
    if (!thresholds.allowHeater) quiereHeater = false;
    if (!thresholds.allowFan)    quiereFan    = false;

    if (quiereFan != state.fan)
        Serial.printf("[Auto] Ventiladores %s — %.1f°C\n", quiereFan ? "ACTIVADOS" : "DESACTIVADOS", tCtrl);
    if (quiereHeater != state.heater)
        Serial.printf("[Auto] Calefactor %s — %.1f°C%s\n",
                      quiereHeater ? "ACTIVADO" : "DESACTIVADO", tCtrl,
                      (emergencia && !quiereHeater) ? "  ¡CORTE DE SEGURIDAD 50°C!" : "");

    for (int i = 0; i < NUM_ACTUADORES; i++) {
        if (!actuadores[i].conectado || actuadores[i].pin <= 0) continue;
        const char* t = actuadores[i].tipo;
        bool destino;
        if      (strcmp(t, "FAN")    == 0) destino = quiereFan;
        else if (strcmp(t, "HEATER") == 0) destino = quiereHeater;
        else continue;   // LIGHT no se controla por temperatura: es manual/por protocolo
        if (actuadores[i].estado == destino) continue;
        actuadores[i].estado = destino;
        actuatorsApply(i);
    }

    state.fan    = quiereFan;
    state.heater = quiereHeater;

    /* Permiso para el tick del PWM. Solo se concede si TODA la cadena de
     * seguridad dio paso en este ciclo. Nótese que no basta con `quiereHeater`:
     * en PID esa variable es el estado instantáneo de la ventana, y valdrá
     * false durante la parte apagada de un ciclo de trabajo perfectamente
     * legítimo. Lo que se latchea es el permiso, no la orden. */
    s_heaterPermitido = !emergencia && thresholds.allowHeater;
}

// ── actuatorsHeaterTick() ─────────────────────────────────────
// Refresco rápido del PWM por tiempo. Se llama en CADA vuelta de loop(), no
// cada 10 s: con la ventana de 60 s de config.h, llamarlo solo a cadencia de
// sensor daría escalones de ciclo de trabajo del 16 %, que es demasiado grueso
// para sostener un setpoint.
//
// En On-Off retorna de inmediato: ahí no hay nada que modular y el estado del
// relé ya lo fijó actuatorsAutoControl(). Es lo que garantiza que activar el
// PID no cambie el comportamiento del On-Off con el que se va a comparar.
void actuatorsHeaterTick() {
    if (controlGetStrategy() == ControlStrategy::ONOFF && !controlStepRunning()) return;

    const bool destino = s_heaterPermitido ? controlHeaterWindowNow() : false;

    for (int i = 0; i < NUM_ACTUADORES; i++) {
        if (!actuadores[i].conectado || actuadores[i].pin <= 0) continue;
        if (strcmp(actuadores[i].tipo, "HEATER") != 0) continue;
        if (actuadores[i].estado == destino) continue;
        actuadores[i].estado = destino;
        actuatorsApply(i);
    }
}

// ── actuatorsReset() ─────────────────────────────────────────
void actuatorsReset() {
    for (int i = 0; i < NUM_ACTUADORES; i++) {
        actuadores[i].estado = false;
        if (actuadores[i].pin <= 0) continue;
        digitalWrite(actuadores[i].pin, actuadores[i].activeLow ? HIGH : LOW);
    }
    s_autoState = ActuatorState();
    Serial.println("[Actuators] Reset completo.");
}

ActuatorState actuatorsGetState() { return s_autoState; }

void actuatorsPrintStatus() {
    Serial.println("[Actuators] ─────────────────────────");
    for (int i = 0; i < NUM_ACTUADORES; i++) {
        Serial.printf("  %-12s: %s  gpio=%d  aLow=%d  (id=%d)\n",
            actuadores[i].nombre, actuadores[i].estado ? "ON " : "OFF",
            actuadores[i].pin, actuadores[i].activeLow, actuadores[i].backendId);
    }
}

float actuatorsGetPowerW() {
    float watts = 0.0f;
    for (int i = 0; i < NUM_ACTUADORES; i++) {
        if (!actuadores[i].estado || !actuadores[i].conectado) continue;
        if (strcmp(actuadores[i].tipo, "FAN")    == 0) watts += FAN_NOMINAL_POWER_W;
        if (strcmp(actuadores[i].tipo, "HEATER") == 0) watts += HEATER_NOMINAL_POWER_W;
        if (strcmp(actuadores[i].tipo, "LIGHT")  == 0) watts += LIGHT_NOMINAL_POWER_W;
    }
    return watts;
}
