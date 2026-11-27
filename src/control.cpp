#include "control.h"
#include "../include/config.h"
#include <Preferences.h>

// ── Estado del módulo ──────────────────────────────────────────
static ControlStrategy s_strategy = ControlStrategy::ONOFF;
static ControlGains    s_gains    = { CONTROL_PID_KP_DEFAULT,
                                      CONTROL_PID_KI_DEFAULT,
                                      CONTROL_PID_KD_DEFAULT,
                                      false };
static ControlMetrics  s_met      = {};

static float         s_integral      = 0.0f;   // término integral acumulado (en unidades de duty)
static float         s_medidaPrevia  = NAN;    // para la derivada sobre la medida
static float         s_derivFiltrada = 0.0f;
static uint32_t      s_tPrevCalculo  = 0;      // millis() del último controlCompute
static float         s_duty          = 0.0f;   // 0..1 — lo que pide la estrategia
static bool          s_demandaOnOff  = false;  // última decisión de la histéresis

// Ventana del PWM por tiempo
static uint32_t s_tVentana     = 0;       // millis() del inicio de la ventana actual
static bool     s_ventanaOn    = false;
static uint32_t s_tUltimoOn    = 0;       // para contar segundosOn

// Ensayo de escalón
static bool           s_stepRunning = false;
static float          s_stepDuty    = 0.0f;
static uint32_t       s_stepHastaMs = 0;
static ControlStrategy s_stepPrevia  = ControlStrategy::ONOFF;

static const char* NVS_NS = "dryer_c";


// ── Persistencia ───────────────────────────────────────────────
void controlInit() {
    Preferences p;
    p.begin(NVS_NS, true);
    uint8_t raw = p.getUChar("strat", static_cast<uint8_t>(ControlStrategy::ONOFF));
    s_gains.kp = p.getFloat("kp", CONTROL_PID_KP_DEFAULT);
    s_gains.ki = p.getFloat("ki", CONTROL_PID_KI_DEFAULT);
    s_gains.kd = p.getFloat("kd", CONTROL_PID_KD_DEFAULT);
    s_gains.sintonizado = p.getBool("tuned", false);
    p.end();

    // Valor corrupto o CARACTERIZACION guardada por un reinicio a mitad de
    // ensayo: se cae a ONOFF. El lazo abierto nunca debe sobrevivir a un
    // reset — nadie está mirando cuando el equipo rearranca solo.
    if (raw > static_cast<uint8_t>(ControlStrategy::PID)) raw = 0;
    s_strategy = static_cast<ControlStrategy>(raw);

    s_tVentana     = millis();
    s_tPrevCalculo = millis();
    controlResetMetrics();

    Serial.printf("[Control] Estrategia: %s | Kp=%.4f Ki=%.6f Kd=%.4f %s\n",
                  controlStrategyLabel(s_strategy),
                  s_gains.kp, s_gains.ki, s_gains.kd,
                  s_gains.sintonizado ? "(sintonizado)"
                                      : "(PROVISIONAL - falta ensayo de escalon)");
}

ControlStrategy controlGetStrategy() { return s_strategy; }

const char* controlStrategyLabel(ControlStrategy s) {
    switch (s) {
        case ControlStrategy::ONOFF:           return "On-Off";
        case ControlStrategy::PID:             return "PID";
        case ControlStrategy::CARACTERIZACION: return "Caracterizacion";
    }
    return "?";
}

void controlSetStrategy(ControlStrategy s, bool persistir) {
    if (s == s_strategy) return;

    /* Transferencia sin salto. Al pasar a PID se precarga el integrador con el
     * ciclo de trabajo que el On-Off estaba entregando de facto (0 o 1), en vez
     * de arrancar en cero: si no, el primer ciclo del PID apaga un calefactor
     * que venía encendido y la temperatura cae en escalón. */
    if (s == ControlStrategy::PID) {
        s_integral      = s_demandaOnOff ? 1.0f : 0.0f;
        s_medidaPrevia  = NAN;      // fuerza derivada nula en el primer cálculo
        s_derivFiltrada = 0.0f;
        s_tPrevCalculo  = millis();
    }

    s_strategy = s;
    if (persistir && s != ControlStrategy::CARACTERIZACION) {
        Preferences p;
        p.begin(NVS_NS, false);
        p.putUChar("strat", static_cast<uint8_t>(s));
        p.end();
    }
    Serial.printf("[Control] Estrategia -> %s\n", controlStrategyLabel(s));
}

ControlGains controlGetGains() { return s_gains; }

void controlSetGains(float kp, float ki, float kd, bool sintonizado) {
    s_gains = { kp, ki, kd, sintonizado };
    s_integral = 0.0f;          // las ganancias viejas dejaron basura en el integrador
    Preferences p;
    p.begin(NVS_NS, false);
    p.putFloat("kp", kp); p.putFloat("ki", ki); p.putFloat("kd", kd);
    p.putBool("tuned", sintonizado);
    p.end();
    Serial.printf("[Control] Ganancias: Kp=%.4f Ki=%.6f Kd=%.4f %s\n",
                  kp, ki, kd, sintonizado ? "(sintonizado)" : "(provisional)");
}


// ── PID ────────────────────────────────────────────────────────
static float pidCompute(float medida, float setpoint, float dt_s) {
    const float error = setpoint - medida;

    const float P = s_gains.kp * error;

    /* Derivada SOBRE LA MEDIDA, no sobre el error, y con signo cambiado.
     * Con derivada del error, cambiar el setpoint (de 40 °C a 48 °C al pasar de
     * protocolo C a D) produce un impulso enorme —el "derivative kick"— que
     * satura la salida por un ciclo sin que la planta haya cambiado nada. */
    float D = 0.0f;
    if (!isnan(s_medidaPrevia) && dt_s > 0.0f) {
        const float dMedida = (medida - s_medidaPrevia) / dt_s;
        // Filtro de primer orden: la derivada amplifica el ruido del DHT22, que
        // resuelve 0,1 °C. Sin filtro, ±0,1 °C sobre 10 s son ±0,01 °C/s de
        // ruido que Kd multiplica directamente.
        s_derivFiltrada += (dMedida - s_derivFiltrada) * CONTROL_PID_D_FILTRO;
        D = -s_gains.kd * s_derivFiltrada;
    }
    s_medidaPrevia = medida;

    /* Integral con anti-windup por retención condicional: solo se acumula si la
     * salida resultante NO queda saturada, o si el error empuja de vuelta hacia
     * la banda lineal. Sin esto, un arranque en frío acumula horas de error y
     * el calefactor se queda al 100 % mucho después de haber alcanzado el
     * setpoint — el sobrepico clásico de un PID sin protección. */
    const float integralTentativa = s_integral + s_gains.ki * error * dt_s;
    const float salidaTentativa   = P + integralTentativa + D;
    if ((salidaTentativa > 0.0f && salidaTentativa < 1.0f) ||
        (salidaTentativa >= 1.0f && error < 0.0f) ||
        (salidaTentativa <= 0.0f && error > 0.0f)) {
        s_integral = integralTentativa;
    }
    // Cinturón además del tirante: el integrador jamás vale más que el rango útil.
    if (s_integral >  1.0f) s_integral =  1.0f;
    if (s_integral < -1.0f) s_integral = -1.0f;

    const float salida = P + s_integral + D;

    s_met.termP = P;
    s_met.termI = s_integral;
    s_met.termD = D;

    return constrain(salida, 0.0f, 1.0f);
}


// ── Demanda de calefactor (cadencia de sensor, 10 s) ───────────
bool controlHeaterDemand(float tempControl, float setpoint,
                         float onThreshold, float offThreshold,
                         bool estadoActual) {
    const uint32_t ahora = millis();
    const float dt_s = (s_tPrevCalculo == 0) ? 0.0f : (ahora - s_tPrevCalculo) / 1000.0f;
    s_tPrevCalculo = ahora;

    s_met.setpoint = setpoint;
    s_met.medida   = tempControl;
    s_met.error    = setpoint - tempControl;

    // El ensayo de escalón manda sobre la estrategia mientras corre.
    if (s_stepRunning) {
        if ((int32_t)(ahora - s_stepHastaMs) >= 0) {
            Serial.println("[Control] Ensayo de escalon TERMINADO — calefactor a OFF.");
            s_stepRunning = false;
            s_duty        = 0.0f;
            controlSetStrategy(s_stepPrevia, false);
        } else {
            s_duty = s_stepDuty;
            s_met.duty = s_duty;
            return controlHeaterWindowNow();
        }
    }

    switch (s_strategy) {
        case ControlStrategy::ONOFF: {
            /* Histéresis idéntica a la que tenía actuators.cpp. Se movió tal
             * cual, sin "mejorarla": la comparación de la tesis es contra el
             * control que realmente operó el equipo, no contra una versión
             * retocada que nadie ejecutó. */
            if      (!estadoActual && tempControl < onThreshold)  s_demandaOnOff = true;
            else if (estadoActual  && tempControl > offThreshold) s_demandaOnOff = false;
            else                                                   s_demandaOnOff = estadoActual;
            s_duty     = s_demandaOnOff ? 1.0f : 0.0f;
            s_met.duty = s_duty;
            s_met.termP = s_met.termI = s_met.termD = 0.0f;
            return s_demandaOnOff;
        }

        case ControlStrategy::PID: {
            s_duty     = pidCompute(tempControl, setpoint, dt_s);
            s_met.duty = s_duty;
            return controlHeaterWindowNow();
        }

        case ControlStrategy::CARACTERIZACION: {
            // Sin ensayo activo, lazo abierto en reposo: no calienta.
            s_duty     = 0.0f;
            s_met.duty = 0.0f;
            return false;
        }
    }
    return false;
}


// ── Ventana PWM (cadencia de loop, milisegundos) ───────────────
bool controlHeaterWindowNow() {
    if (s_strategy == ControlStrategy::ONOFF && !s_stepRunning) {
        s_met.ventanaActiva = s_demandaOnOff;
        return s_demandaOnOff;
    }

    const uint32_t ahora = millis();
    if (ahora - s_tVentana >= CONTROL_PWM_VENTANA_MS) {
        s_tVentana += CONTROL_PWM_VENTANA_MS;
        // Si se perdieron ventanas enteras (WiFi bloqueante, OTA), se
        // resincroniza en vez de disparar un tren de encendidos para "ponerse
        // al día".
        if (ahora - s_tVentana >= CONTROL_PWM_VENTANA_MS) s_tVentana = ahora;
    }

    const uint32_t transcurrido = ahora - s_tVentana;
    const uint32_t msEncendido  = (uint32_t)(s_duty * CONTROL_PWM_VENTANA_MS);

    /* Zonas muertas en los extremos. Un pulso de 300 ms no calienta nada
     * medible pero sí cuenta como una conmutación, y el SSR se calienta en cada
     * transición. Por debajo del mínimo se considera 0 %; por encima del máximo,
     * 100 % continuo. */
    bool on;
    if      (msEncendido < CONTROL_PWM_MIN_MS)                              on = false;
    else if (msEncendido > CONTROL_PWM_VENTANA_MS - CONTROL_PWM_MIN_MS)     on = true;
    else                                                                     on = (transcurrido < msEncendido);

    if (on && !s_met.ventanaActiva) {
        s_met.conmutaciones++;
        s_tUltimoOn = ahora;
    } else if (!on && s_met.ventanaActiva && s_tUltimoOn) {
        s_met.segundosOn += (ahora - s_tUltimoOn) / 1000;
    }
    s_met.ventanaActiva = on;
    return on;
}


// ── Ensayo de escalón ──────────────────────────────────────────
void controlStartStep(float duty, uint16_t minutos) {
    if (minutos == 0 || minutos > CONTROL_STEP_MAX_MIN) {
        Serial.printf("[Control] Duracion invalida (1..%d min).\n", CONTROL_STEP_MAX_MIN);
        return;
    }
    s_stepDuty    = constrain(duty, 0.0f, 1.0f);
    s_stepHastaMs = millis() + (uint32_t)minutos * 60000UL;
    s_stepPrevia  = s_strategy;
    s_stepRunning = true;
    s_strategy    = ControlStrategy::CARACTERIZACION;   // sin persistir: no sobrevive a un reset
    s_tVentana    = millis();
    controlResetMetrics();
    Serial.printf("[Control] ENSAYO DE ESCALON: duty=%.0f%% durante %u min.\n"
                  "          El corte de seguridad de %.0f C y los permisos del protocolo\n"
                  "          siguen activos. Correr SOLO con el secador vacio.\n",
                  s_stepDuty * 100.0f, minutos, (double)TEMP_SEGURIDAD_MAX_C);
}

bool controlStepRunning() { return s_stepRunning; }

void controlAbortStep() {
    if (!s_stepRunning) return;
    s_stepRunning = false;
    s_duty        = 0.0f;
    controlSetStrategy(s_stepPrevia, false);
    Serial.println("[Control] Ensayo de escalon ABORTADO.");
}


// ── Instrumentación ────────────────────────────────────────────
ControlMetrics controlGetMetrics() { return s_met; }

void controlResetMetrics() {
    const float sp = s_met.setpoint, md = s_met.medida;
    s_met = {};
    s_met.setpoint = sp;
    s_met.medida   = md;
    s_tUltimoOn    = 0;
}

void controlPrintStatus() {
    Serial.println("[Control] ─────────────────────────");
    Serial.printf("  Estrategia : %s%s\n", controlStrategyLabel(s_strategy),
                  s_stepRunning ? "  [ENSAYO DE ESCALON EN CURSO]" : "");
    Serial.printf("  Setpoint   : %.1f C   Medida: %.1f C   Error: %+.2f C\n",
                  s_met.setpoint, s_met.medida, s_met.error);
    Serial.printf("  Ciclo      : %.1f %%  (ventana %lu s, calefactor %s)\n",
                  s_met.duty * 100.0f,
                  (unsigned long)(CONTROL_PWM_VENTANA_MS / 1000),
                  s_met.ventanaActiva ? "ON" : "OFF");
    if (s_strategy == ControlStrategy::PID)
        Serial.printf("  Terminos   : P=%+.3f  I=%+.3f  D=%+.3f\n",
                      s_met.termP, s_met.termI, s_met.termD);
    Serial.printf("  Ganancias  : Kp=%.4f Ki=%.6f Kd=%.4f %s\n",
                  s_gains.kp, s_gains.ki, s_gains.kd,
                  s_gains.sintonizado ? "(sintonizado)" : "(PROVISIONAL)");
    Serial.printf("  Acumulado  : %lu conmutaciones, %lu s encendido\n",
                  (unsigned long)s_met.conmutaciones, (unsigned long)s_met.segundosOn);
}
