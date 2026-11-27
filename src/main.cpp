/*
 * ════════════════════════════════════════════════════════════════
 *  SISCAN Firmware v3.0 — ESP32
 *  Plataforma: ESP32-WROOM-32D / Arduino Framework / PlatformIO
 *
 *  Arquitectura modular (SRP aplicado por módulo):
 *    sensors.h   — Lectura de los DHT por el mux 74HC4051 y de la sonda
 *                  de humedad de grano
 *    energy.h    — PZEM-004T (AC, Modbus) e INA219 (riel DC, I2C)
 *    actuators.h — Control: relés (activo LOW), servo, LEDs
 *    comm.h      — WiFiManager (sin credenciales hardcodeadas), NVS,
 *                  HTTPS + ArduinoJson al backend SISCAN
 *    display.h   — OLED U8g2 con iconos, barras de progreso y menú
 *    config.h    — Toda la configuración de hardware centralizada
 *
 *  Este archivo solo orquesta: no implementa lógica de negocio.
 *  Responsabilidades de main:
 *    - Debounce no bloqueante de 4 botones
 *    - Máquina de estados del menú interactivo (6 estados)
 *    - Loop principal no bloqueante con 3 intervalos independientes
 * ════════════════════════════════════════════════════════════════
 */

#include <Arduino.h>
#include "sensors.h"
#include "actuators.h"
#include "control.h"
#include "protocol.h"
#include "comm.h"
#include "display.h"
#include "gps.h"
#include "ota.h"
#include "energy.h"
#include "../include/config.h"

// ── Estado del menú ───────────────────────────────────────────
// Variables de estado del menú: escritas en Core 1 (loop), leídas en Core 0 (displayTask).
// En Xtensa LX6 (ESP32), lecturas/escrituras de 32 bits alineados son atómicas →
// no necesitamos mutex para estos enteros simples.
static volatile EstadoMenu estadoActual   = MENU_HOME;
static volatile int        cursorMenu     = 0;
static volatile int        cursorActuador = 0;
static volatile int        cursorAngulo   = 2;
static volatile int        g_editGhId     = 0;

// ── Estado del sistema ────────────────────────────────────────
// Auto mode ON por defecto: la seguridad real la da el protocolo A
// (automated=false), no este flag. Así el sistema queda operando 24/7 sin
// intervención en cuanto el operador selecciona B/C/D en el menú OLED.
// El comando serial 'auto:off' sigue disponible como corte manual de emergencia.
static bool              g_autoMode     = true;
static ActuatorState      g_autoState;
static unsigned long      g_tLectura    = 0;
static unsigned long      g_tUI         = 0;
static int               g_homePage     = 0;

// Protocolo de secado activo. Arranca en A (sin automatización) por
// seguridad — el operador debe seleccionar B/C/D explícitamente desde el
// menú OLED antes de que el calefactor/ventiladores se activen solos.
static DryingProtocol     g_protocol         = DryingProtocol::A_TRADITIONAL;
static int                cursorProtocolo    = 0;   // índice 0-3, refleja g_protocol
static bool               g_protocolActive   = false; // true si el protocolo actual está operando ahora mismo

// ── Debounce de botones ───────────────────────────────────────
// GPIO25 (UP) es ADC2_CH8: el radio WiFi genera spikes breves (1-5 ciclos)
// que resetean el timer clásico tCambio, haciendo UP/DOWN intermitentes.
// Solución: debounce por acumulación de muestras + timer de inicio.
//   - sampleCount se incrementa cada ciclo en que lectura != estadoFiltrado
//   - tCambio se fija SOLO en el primer ciclo de desacuerdo (sampleCount==1)
//   - spikes breves del WiFi (~10 ciclos) drenan sampleCount pero NO
//     resetean tCambio → el timer sigue acumulando hacia DEBOUNCE_MS
//   - Confirmación cuando (ahora - tCambio) >= DEBOUNCE_MS
// Auto-repeat: 600 ms inicial, 250 ms de repetición (antes 120 ms era
// demasiado rápido y el usuario perdía el item deseado).
#define BTN_REPEAT_DELAY_MS  600
#define BTN_REPEAT_RATE_MS   250

struct Boton {
    int           pin;
    bool          estadoFiltrado;
    bool          estadoAnterior;   // historial raw (backup)
    unsigned long tCambio;          // timestamp del primer ciclo de desacuerdo
    bool          disparado;        // true solo el ciclo en que se detectó la presión
    bool          conRepeat;        // true = emite disparos mientras se mantiene
    unsigned long tPrimerDisparo;
    unsigned long tUltimoRepeat;
    uint8_t       sampleCount;      // muestras acumuladas hacia el nuevo estado
};

#define BTN_UP     0
#define BTN_DOWN   1
#define BTN_SELECT 2
#define BTN_BACK   3

static Boton botones[4] = {
    {PIN_BTN_UP,     false, false, 0, false, true,  0, 0, 0},
    {PIN_BTN_DOWN,   false, false, 0, false, true,  0, 0, 0},
    {PIN_BTN_SELECT, false, false, 0, false, false, 0, 0, 0},
    {PIN_BTN_BACK,   false, false, 0, false, false, 0, 0, 0},
};

static void leerBotones() {
    unsigned long ahora = millis();
    for (int i = 0; i < 4; i++) {
        bool lectura = (digitalRead(botones[i].pin) == LOW);
        botones[i].disparado = false;

        if (lectura != botones[i].estadoFiltrado) {
            // Lectura apunta a un nuevo estado: acumular muestras
            if (botones[i].sampleCount < 255) botones[i].sampleCount++;
            // Fijar tCambio al llegar a 5 muestras consecutivas.
            // Spikes de ruido WiFi en GPIO25 (ADC2) duran 1-3 ciclos →
            // nunca alcanzan 5 → timer no se activa → botón ignorado.
            // Presión real acumula 5 en ~50 µs (invisible para el usuario).
            if (botones[i].sampleCount == 5) botones[i].tCambio = ahora;

            if ((ahora - botones[i].tCambio) >= DEBOUNCE_MS) {
                botones[i].estadoFiltrado = lectura;
                botones[i].sampleCount    = 0;
                if (lectura) {
                    botones[i].disparado      = true;
                    botones[i].tPrimerDisparo = ahora;
                    botones[i].tUltimoRepeat  = ahora;
                }
            }
        } else {
            // Lectura coincide con estado estable: drenar contador
            if (botones[i].sampleCount > 0) botones[i].sampleCount--;
            // Auto-repeat mientras se mantiene presionado (solo botones con conRepeat)
            if (botones[i].conRepeat && botones[i].estadoFiltrado && !botones[i].disparado) {
                if ((ahora - botones[i].tPrimerDisparo) >= BTN_REPEAT_DELAY_MS &&
                    (ahora - botones[i].tUltimoRepeat)  >= BTN_REPEAT_RATE_MS) {
                    botones[i].disparado     = true;
                    botones[i].tUltimoRepeat = ahora;
                }
            }
        }

        botones[i].estadoAnterior = lectura;
    }
}

// ── Máquina de estados del menú ───────────────────────────────
static void procesarMenu() {
    bool arr = botones[BTN_UP].disparado;
    bool aba = botones[BTN_DOWN].disparado;
    bool sel = botones[BTN_SELECT].disparado;
    bool atr = botones[BTN_BACK].disparado;

    switch (estadoActual) {

        case MENU_HOME: {
            int numPages = max(1, (NUM_SENSORES + 2) / 3);
            if (g_homePage >= numPages) g_homePage = numPages - 1;  // clamp on config reload
            // Navegación circular: DOWN al llegar al final vuelve a la página 1,
            // UP al llegar al inicio va a la última página.
            if (arr) g_homePage = (g_homePage <= 0)           ? numPages - 1 : g_homePage - 1;
            if (aba) g_homePage = (g_homePage >= numPages - 1) ? 0            : g_homePage + 1;
            if (sel) { estadoActual = MENU_ACTUADORES; cursorMenu = 0; }
            if (atr) { estadoActual = MENU_CONFIG;     cursorMenu = 0; }
            break;
        }

        case MENU_ACTUADORES:
            // Circular: DOWN desde el último actuador salta al primero, y viceversa.
            // Útil si el botón UP falla — con DOWN solo se puede navegar toda la lista.
            if (arr) cursorMenu = (cursorMenu <= 0)              ? NUM_ACTUADORES - 1 : cursorMenu - 1;
            if (aba) cursorMenu = (cursorMenu >= NUM_ACTUADORES - 1) ? 0              : cursorMenu + 1;
            if (sel) {
                cursorActuador = cursorMenu;
                estadoActual   = MENU_CTRL_ACTUADOR;
            }
            if (atr) { estadoActual = MENU_HOME; cursorMenu = 0; }
            break;

        case MENU_CTRL_ACTUADOR: {
            Actuador& a = actuadores[cursorActuador];
            // Solo SEL togglea el relay. UP/DOWN tienen conRepeat=true y
            // causaban parpadeo rápido (toggle cada 250 ms al mantener presionado).
            // Nota: un toggle manual mientras un protocolo automático está
            // activo será sobreescrito en el siguiente ciclo de control (10s).
            if (sel) {
                a.estado = !a.estado;
                a.lastManualToggleMs = millis();
                actuatorsApply(cursorActuador);
                commQueueReport(cursorActuador);  // no bloqueante
            }
            if (atr) { estadoActual = MENU_ACTUADORES; cursorMenu = cursorActuador; }
            break;
        }

        case MENU_CONFIG:
            // 5 opciones: 0=WiFiInfo 1=ConfigWifi 2=CambiarID 3=Vincular 4=Protocolo — circular
            if (arr) cursorMenu = (cursorMenu <= 0) ? 4 : cursorMenu - 1;
            if (aba) cursorMenu = (cursorMenu >= 4) ? 0 : cursorMenu + 1;
            if (sel) {
                if (cursorMenu == 0) {
                    estadoActual = MENU_WIFI_INFO;
                } else if (cursorMenu == 1) {
                    estadoActual = MENU_WIFI_PORTAL;
                } else if (cursorMenu == 2) {
                    g_editGhId   = commGetGhId();   // pre-carga el ID actual
                    estadoActual = MENU_SET_GHID;
                } else if (cursorMenu == 3) {
                    estadoActual = MENU_VINCULAR;
                } else if (cursorMenu == 4) {
                    cursorProtocolo = static_cast<int>(g_protocol);  // pre-carga selección actual
                    estadoActual    = MENU_PROTOCOLO;
                }
            }
            if (atr) { estadoActual = MENU_HOME; cursorMenu = 0; }
            break;

        case MENU_PROTOCOLO:
            // Ciclo circular A→B→C→D con UP/DOWN; SEL confirma y activa.
            if (arr) cursorProtocolo = (cursorProtocolo <= 0) ? 3 : cursorProtocolo - 1;
            if (aba) cursorProtocolo = (cursorProtocolo >= 3) ? 0 : cursorProtocolo + 1;
            if (sel) {
                g_protocol = static_cast<DryingProtocol>(cursorProtocolo);
                // Cambiar de protocolo resetea el estado de actuadores para
                // evitar arrastrar un ON/OFF decidido bajo el protocolo anterior.
                actuatorsReset();
                g_autoState = ActuatorState();
                protocolSaveActive(g_protocol);   // sobrevive a reinicios/cortes de luz
                Serial.printf("[Protocol] Protocolo activo -> %s\n", protocolLabel(g_protocol));
                estadoActual = MENU_CONFIG;
                cursorMenu   = 4;
            }
            if (atr) { estadoActual = MENU_CONFIG; cursorMenu = 4; }
            break;

        case MENU_WIFI_INFO:
            if (atr || sel) { estadoActual = MENU_CONFIG; cursorMenu = 0; }
            break;

        case MENU_WIFI_PORTAL:
            // SEL confirma → lanza portal (borra creds y reinicia)
            if (sel) {
                displayMensaje("Reiniciando...", "Abre WiFi:", "SISCAN-Setup", "Pass: secadorcafe");
                delay(1500);
                commReiniciarWifi();   // no retorna (ESP.restart())
            }
            if (atr) { estadoActual = MENU_CONFIG; cursorMenu = 1; }
            break;

        case MENU_SET_GHID:
            // Edición numérica: ARR +1, ABA -1 (límites 0-999)
            if (arr) g_editGhId = min(g_editGhId + 1, 999);
            if (aba) g_editGhId = max(g_editGhId - 1, 0);
            if (sel) {
                commSetGhId(g_editGhId);
                displayMensaje("ID guardado:", ("ID: " + String(g_editGhId)).c_str(),
                               "Descargando config...", "");
                delay(800);
                // Intenta descargar config inmediatamente con el nuevo ID
                if (commGetStatus().wifiConnected && g_editGhId > 0) {
                    commDownloadConfig();
                }
                estadoActual = MENU_CONFIG;
                cursorMenu   = 2;
            }
            if (atr) { estadoActual = MENU_CONFIG; cursorMenu = 2; }
            break;

        case MENU_VINCULAR:
            if (sel) {
                displayMensaje("Vinculando...", "", "", "");
                if (commVincular()) {
                    displayMensaje("Vinculado!", commGetNombre().c_str(),
                                   ("ID: " + String(commGetGhId())).c_str(), "");
                } else {
                    displayMensaje("Error", "Verifica ID", "y URL del backend", "");
                }
                delay(2000);
                estadoActual = MENU_CONFIG;
                cursorMenu   = 3;
            }
            if (atr) { estadoActual = MENU_CONFIG; cursorMenu = 3; }
            break;
    }
}

// ════════════════════════════════════════════════════════════════
//  SETUP
// ════════════════════════════════════════════════════════════════
void setup() {
    // Lo PRIMERO de todo: dejar los 4 canales del módulo de relés en reposo.
    // Antes de esto los GPIO están flotantes, y entre el reset y actuatorsInit()
    // pasan casi 10 segundos (display + autochequeo de sensores + WiFi) en los
    // que un relé podía quedar enganchado con el calefactor puesto.
    actuatorsSafeBoot();

    Serial.begin(SERIAL_BAUD_RATE);
    delay(500);
    Serial.println("\n=== SISCAN Firmware v" FIRMWARE_VERSION " ===");
    Serial.printf("Device: %s\n\n", DEVICE_ID);

    // LED de estado integrado
    pinMode(PIN_LED_STATUS, OUTPUT);
    digitalWrite(PIN_LED_STATUS, HIGH);

    // Inicializar módulos (orden: display primero para feedback visual)
    displayInit();
    sensorsInit();
    energyInit();      // PZEM por UART2 e INA219 por el I2C que abrió display
    actuatorsInit();   // puede llamar actuatorsSetupGPIO() con config de NVS
    controlInit();     // estrategia (On-Off/PID) y ganancias desde NVS

    // ── Auto-chequeo de sensores al arranque ──────────────────────
    // Verifica que los DHT del multiplexor y la sonda de grano respondan
    // antes de iniciar el secado; si alguno falla, la pantalla lo retiene
    // 8 s para que el operador revise el cableado (con todo OK, 2 s).
    displayMensaje("Chequeando", "sensores...", "(~6 segundos)");
    int sensoresFallidos = sensorsSelfTest();
    displayRenderSelfTest(sensoresFallidos);
    delay(sensoresFallidos > 0 ? 8000 : 2000);

    commInit();

    // Restaura el protocolo de secado activo desde NVS: si hubo un corte de
    // energía a mitad de un secado de días, el sistema retoma el mismo
    // protocolo en vez de caer a "A" (sin automatización) sin que el
    // operador se dé cuenta.
    g_protocol = protocolLoadActive();
    Serial.printf("[Main] Protocolo restaurado: %s\n", protocolLabel(g_protocol));

    // Botones ANTES de WiFi: sin INPUT_PULLUP, PIN_BTN_BACK flota y puede leer
    // LOW aleatoriamente dentro de commConnectWifi(), cerrando el portal antes
    // de que el usuario ingrese credenciales. Se re-aplica al final por si
    // commDownloadConfig() los toca.
    for (int i = 0; i < 4; i++) {
        pinMode(botones[i].pin, INPUT_PULLUP);
    }

    // commInit() es ligero (solo NVS + mutex) — no arranca el radio WiFi.
    // El I2C está sano aquí: borrar el splash con un clear rápido es suficiente.
    displayClear();

    // Conexión WiFi con portal de configuración (WiFiManager)
    displayMensaje("Conectando WiFi...", "", "Abre: SISCAN-Setup", "si no hay red guardada");
    commConnectWifi();
    // commConnectWifi() arranca el transceiver 2.4 GHz, que puede corromper el
    // periférico I2C del ESP32. Esperar 2 s para que el radio se estabilice
    // antes de intentar la recuperación del bus (1 s era insuficiente).
    delay(2000);
    displayReinit();
    // GPS init ANTES de commStartTask(): Serial2 debe estar listo antes
    // de que la tarea HTTP arranque en Core 0.
    gpsInit();

    // OTA: verifica si hay firmware nuevo ANTES de descargar config.
    // Si hay actualización válida, otaCheck() reinicia el ESP32 y no retorna.
    // Requiere dispositivo ya vinculado (ghId > 0) para autenticarse.
    if (commGetStatus().wifiConnected && commGetGhId() > 0) {
        displayMensaje("Verificando", "actualizacion...", "", "");
        otaCheck();
    }

    // Descarga configuración dinámica (sensores/actuadores) desde el backend.
    // Se hace ANTES de commStartTask() para que solo Core 1 use s_cliente aquí;
    // evita la carrera que causaba LoadProhibited (EXCVADDR 0x10) al arrancar.
    if (commGetStatus().wifiConnected && commGetGhId() > 0) {
        displayMensaje("Descargando", "configuracion...", "", "");
        if (commDownloadConfig()) {
            displayMensaje("Config OK!",
                (String(NUM_SENSORES)   + " sensores").c_str(),
                (String(NUM_ACTUADORES) + " actuadores").c_str(), "");
            delay(1500);
        }

        // Reportar ubicación GPS al arrancar (solo si ya vinculado)
        displayMensaje("Buscando GPS...", "Espera max 10s", "", "");
        double lat, lng;
        if (gpsReadBlocking(lat, lng)) {
            commSendLocation(lat, lng);
            displayMensaje("GPS OK!", ("Lat: " + String(lat, 4)).c_str(),
                           ("Lng: " + String(lng, 4)).c_str(), "");
            delay(1000);
        }
        // Si no hay fix, continúa normalmente sin error visible
    }

    // Recuperación final de I2C: las peticiones HTTP de OTA y descarga de config
    // pueden re-corromper el bus. Este reinit garantiza que loop() arranque
    // con el display funcionando, sin importar lo que ocurrió en setup.
    displayReinit();

    // HTTP task arranca AL FINAL: en este punto setup() ya terminó todos
    // sus requests, así que httpTask (Core 0) y loop() (Core 1) no compiten.
    // El mutex en comm.cpp protege accesos concurrentes desde el menú.
    commStartTask();

    // Re-aplicar INPUT_PULLUP en botones por si commDownloadConfig() o
    // actuatorsSetupGPIO() modificaron algún GPIO compartido.
    for (int i = 0; i < 4; i++) {
        pinMode(botones[i].pin, INPUT_PULLUP);
    }

    // Primera lectura de sensores
    SensorReadings r = sensorsRead();
    sensorsPrintSerial(r);

    Serial.println("[Main] Sistema listo.\n");
    Serial.println("Comandos: status | vincular | reset | auto:on/off");
    Serial.println("          ctrl | ctrl:onoff | ctrl:pid | pid:Kp Ki Kd | step:% min");
    Serial.println("          energia | energia:reset | pzem:addr <1|2>");
    Serial.println("  url:URL | codigo:X | nombre:TEXTO | help");
}

// ════════════════════════════════════════════════════════════════
//  LOOP — completamente no bloqueante (3 intervalos independientes)
// ════════════════════════════════════════════════════════════════

// Tiempo máximo sin actualizar el display antes de considerar I2C colgada.
// Wire.setTimeOut(30ms) hace que cada operación falle rápido, pero si falla
// silenciosamente varias veces seguidas, esta ventana dispara un displayReinit.
#define DISPLAY_HANG_MS  5000UL   // 5 s sin render exitoso → reinit I2C

static unsigned long g_tDisplayOk = 0;  // última vez que el render completó bien

/* ── Traza CSV del ensayo ──────────────────────────────────────
 *
 * Una linea por ciclo de sensores (10 s), con prefijo para poder sacarla de
 * entre todo lo demas que escupe la consola:
 *
 *     grep "^\[CSV\]" captura.log
 *
 * Existe porque el registro que ya habia no sirve para identificar la planta:
 * el backend recibe temperaturas cada 60 s pero NO recibe el ciclo de trabajo
 * ni el estado de la ventana del calefactor, y sin la entrada no hay modelo
 * que ajustar. Aqui van la entrada y la salida en la misma linea y con la
 * misma marca de tiempo, que es la unica forma de que un ajuste posterior sea
 * defendible.
 *
 * Va SIEMPRE, no solo durante el escalon: la fase 3 compara PID contra On-Off
 * y necesita exactamente los mismos campos. Son ~150 B cada 10 s.
 *
 * `epoch` es 0 mientras NTP no haya sincronizado; `ms` (millis) es monotono y
 * es el eje que se usa para ajustar. La hora de pared solo sirve para cruzar
 * la corrida con la bitacora del operador y con el clima. */
static void logCsvLinea(const SensorReadings& r) {
    static bool cabeceraPuesta = false;
    if (!cabeceraPuesta) {
        Serial.println("[CSV] ms,epoch,estrategia,setpoint,tControl,tCamaInf,"
                       "tCamaSup,tTope,tSalida,tExt,hCamaInf,hCamaSup,hTope,"
                       "hSalida,hExt,duty,ventana,conmut,segOn,acV,acW,acKWh,"
                       "acKWhCalef,dcV,dcW,dcWh");
        cabeceraPuesta = true;
    }

    ControlMetrics m  = controlGetMetrics();
    PzemReading    ac = energyGetTotal();
    PzemReading    ch = energyGetHeater();
    DcReading      dc = energyGetDc();
    time_t         ep = time(nullptr);
    if (ep < 1600000000L) ep = 0;   // NTP todavia sin sincronizar

    Serial.printf("[CSV] %lu,%ld,%s,%.1f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"
                  "%.1f,%.1f,%.1f,%.1f,%.1f,"
                  "%.4f,%d,%lu,%lu,"
                  "%.1f,%.1f,%.4f,%.4f,%.3f,%.3f,%.4f\n",
                  millis(), (long)ep,
                  controlStrategyLabel(controlGetStrategy()),
                  m.setpoint,
                  r.hasControlTemperature() ? r.tempControl() : NAN,
                  r.tempCamaInferior, r.tempCamaSuperior, r.tempTope,
                  r.tempSalidaAire, r.tempExterior,
                  r.humCamaInferior, r.humCamaSuperior, r.humTope,
                  r.humSalidaAire, r.humExterior,
                  m.duty, m.ventanaActiva ? 1 : 0,
                  (unsigned long)m.conmutaciones, (unsigned long)m.segundosOn,
                  ac.valid ? ac.voltage : NAN, ac.valid ? ac.power : NAN,
                  ac.valid ? ac.energy : NAN, ch.valid ? ch.energy : NAN,
                  dc.valid ? dc.busVoltage : NAN, dc.valid ? dc.power : NAN,
                  dc.valid ? dc.energyWh : NAN);
}

void loop() {
    unsigned long ahora = millis();

    // 1. Debounce de botones (cada ciclo)
    leerBotones();

    // 2. Máquina de estados del menú (cada ciclo)
    procesarMenu();

    // 3. Watchdog de display: si llevamos DISPLAY_HANG_MS sin renderizar,
    //    la I2C posiblemente está colgada por EMI de relays u otro ruido.
    //    displayReinit() hace bus-recovery + re-init SSD1306.
    //    Wire.setTimeOut(30) (en display.cpp) asegura que esta llamada
    //    también retorne rápido si el bus sigue inestable.
    if ((ahora - g_tDisplayOk) > DISPLAY_HANG_MS && g_tDisplayOk > 0) {
        Serial.println("[Display] Watchdog: I2C posiblemente colgada — reinit");
        displayReinit();
        g_tDisplayOk = ahora;  // reiniciar conteo
    }

    // 4. Lectura de sensores cada INTERVALO_LECTURA_MS
    if (ahora - g_tLectura >= INTERVALO_LECTURA_MS) {
        energyTick();          // antes de leer sensores: alimenta el envío
        SensorReadings r = sensorsRead();
        sensorsPrintSerial(r);
        logCsvLinea(r);

        // El protocolo activo (A/B/C/D) decide el setpoint y si el control
        // automático debe correr en este ciclo (p. ej. protocolo B se apaga
        // fuera de la ventana diurna). g_autoMode es un override manual
        // adicional expuesto por el comando serial 'auto:on/off'.
        bool protocolWantsControl = false;
        ActuatorThresholds thresholds = protocolResolveThresholds(g_protocol, r, protocolWantsControl);
        g_protocolActive = protocolWantsControl;

        if (g_autoMode && protocolWantsControl) {
            actuatorsAutoControl(r, thresholds, g_autoState);
        }
        g_tLectura = ahora;
    }

    /* 4b. Ventana PWM del calefactor.
     *
     * Va FUERA del bloque de los 10 s a propósito: el ciclo de trabajo del PID
     * necesita resolución de milisegundos sobre la ventana de 60 s, y evaluarlo
     * solo a cadencia de sensor daría escalones del 16 %.
     *
     * No reevalúa seguridad: obedece el permiso que actuatorsAutoControl()
     * latcheó en su último ciclo, y en estrategia On-Off retorna sin tocar
     * nada. Si el control automático está desactivado, tampoco puede encender:
     * sin permiso concedido el tick solo sabe apagar. */
    if (g_autoMode && g_protocolActive) actuatorsHeaterTick();

    // 5. Actualización del OLED cada INTERVALO_UI_MS
    if (ahora - g_tUI >= INTERVALO_UI_MS) {
        DryingProtocol protocoloEnPantalla = (estadoActual == MENU_PROTOCOLO)
            ? static_cast<DryingProtocol>(cursorProtocolo)
            : g_protocol;
        displayRender(estadoActual, cursorMenu, cursorActuador, cursorAngulo,
                      g_homePage, g_editGhId, protocoloEnPantalla, g_protocolActive);
        g_tUI     = ahora;
        g_tDisplayOk = ahora;  // render completó sin bloquear el loop
    }

    // 6. Comandos de configuración por Serial
    if (Serial.available()) {
        String cmd = Serial.readStringUntil('\n');
        commProcessSerialCommand(cmd, g_autoMode);
    }
}
