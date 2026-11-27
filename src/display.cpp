#include "display.h"

#include "comm.h"
#include <WiFi.h>
#include <time.h>

static U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);

// ── Iconos 8×8 (formato XBM) ──────────────────────────────────
static const uint8_t ICO_TEMP[]   = {0x0C, 0x12, 0x12, 0x1E, 0x1E, 0x3F, 0x3F, 0x1E};
static const uint8_t ICO_GOTA[]   = {0x04, 0x0E, 0x1F, 0x3F, 0x3F, 0x3F, 0x1E, 0x00};
static const uint8_t ICO_PLANTA[] = {0x08, 0x1C, 0x3E, 0x3E, 0x08, 0x08, 0x1C, 0x00};
static const uint8_t ICO_RAYO[]   = {0x18, 0x30, 0x7E, 0x1C, 0x0E, 0x7E, 0x06, 0x00};

// ── Grano de café 16×16 (XBM, LSB primero por fila) ───────────
static const uint8_t ICO_BEAN[] = {
    0xF0, 0x03,   // ....XXXXXX......
    0xFC, 0x0F,   // ..XXXXXXXXXX....
    0xFE, 0x1F,   // .XXXXXXXXXXXX...
    0x3E, 0x1F,   // .XXXXX..XXXXX...
    0x3F, 0x3F,   // XXXXXX..XXXXXX..
    0x1F, 0x3E,   // XXXXX....XXXXX..
    0x1F, 0x3E,   //    (surco central)
    0x1F, 0x3E,
    0x1F, 0x3E,
    0x3F, 0x3F,   // XXXXXX..XXXXXX..
    0x3E, 0x1F,   // .XXXXX..XXXXX...
    0xFE, 0x1F,   // .XXXXXXXXXXXX...
    0xFC, 0x0F,   // ..XXXXXXXXXX....
    0xF0, 0x03,   // ....XXXXXX......
    0x00, 0x00,
    0x00, 0x00,
};

// Ejecuta la secuencia de 9 pulsos SCL + condición STOP para desbloquear
// cualquier slave I2C que esté reteniendo SDA en LOW.
static void i2cBusRecovery() {
    pinMode(PIN_SCL, OUTPUT);
    pinMode(PIN_SDA, OUTPUT);
    digitalWrite(PIN_SDA, HIGH);
    digitalWrite(PIN_SCL, HIGH);
    for (int i = 0; i < 9; i++) {
        digitalWrite(PIN_SCL, LOW);  delayMicroseconds(15);
        digitalWrite(PIN_SCL, HIGH); delayMicroseconds(15);
    }
    // Condición STOP: SDA sube mientras SCL está HIGH
    digitalWrite(PIN_SDA, LOW);  delayMicroseconds(15);
    digitalWrite(PIN_SCL, HIGH); delayMicroseconds(15);
    digitalWrite(PIN_SDA, HIGH); delayMicroseconds(15);
    // Devolver pines a INPUT_PULLUP ANTES de que Wire tome control
    pinMode(PIN_SCL, INPUT_PULLUP);
    pinMode(PIN_SDA, INPUT_PULLUP);
    delay(30);
}

void displayInit() {
    // SSD1306 requiere hasta 300 ms tras VCC para aceptar comandos I2C.
    // Esperar antes de intentar recuperar el bus evita fallos de timing
    // cuando el ESP32 arranca más rápido que el módulo OLED.
    delay(300);

    i2cBusRecovery();
    Wire.begin(PIN_SDA, PIN_SCL);

    // Reintento con hasta 5 ciclos de recuperación + delay creciente.
    // Cubre módulos lentos, cold-start tras corte de energía o bus atascado.
    bool found = false;
    for (int attempt = 0; attempt < 5 && !found; attempt++) {
        if (attempt > 0) {
            Serial.printf("[Display] Reintento %d/4 — bus recovery...\n", attempt);
            i2cBusRecovery();
            Wire.begin(PIN_SDA, PIN_SCL);
            delay(attempt * 150);  // 150, 300, 450, 600 ms entre intentos
        }
        Wire.beginTransmission(0x3C);
        if (Wire.endTransmission() == 0) { found = true; break; }
        Wire.beginTransmission(0x3D);
        if (Wire.endTransmission() == 0) { found = true; break; }
    }

    if (found) {
        Serial.println("[Display] SSD1306 detectado en bus I2C.");
    } else {
        Serial.println("[Display] ERROR: SSD1306 no responde tras 5 intentos — verifica cableado VCC/GND/SDA/SCL!");
    }

    // Timeout de 30 ms en Wire: si la I2C se cuelga (EMI de relays, etc.)
    // Wire.endTransmission() retorna en <30 ms en lugar de bloquear para
    // siempre → previene el Interrupt WDT timeout en Core 1.
    Wire.setTimeOut(30);

    bool ok = oled.begin();
    oled.setContrast(220);
    Serial.printf("[Display] OLED %s\n", ok ? "iniciado OK." : "FALLO init!");

    // ── Animación de inicio ───────────────────────────────────────
    // Layout: grano (16x16 en x=6,y=30) + vapor arriba + texto a la derecha
    const int BX = 6, BY = 30;  // bean x, y
    const int TX = 28;           // inicio del área de texto

    // Dibuja el frame base (bean + textos) sin vapor ni barra
    auto drawBase = [&]() {
        oled.drawRFrame(0, 0, 128, 64, 3);
        oled.drawXBM(BX, BY, 16, 16, ICO_BEAN);
        oled.setFont(u8g2_font_9x18B_tr);
        oled.drawStr(TX, 21, "SISCAN");
        oled.setFont(u8g2_font_5x7_tr);
        oled.drawStr(TX, 31, "Secado Inteligente");
        oled.drawLine(TX, 35, 126, 35);
        oled.drawStr(TX, 44, "Firmware v" FIRMWARE_VERSION);
    };

    // Fase 1: vapor animado (6 frames × 200 ms = 1.2 s)
    for (int frame = 0; frame < 6; frame++) {
        oled.clearBuffer();
        drawBase();

        // 3 vapores en zigzag ascendente, turno por frame (ciclo de 3)
        int shift = (frame % 3) * 3;
        int sy = BY - 5 - shift;  // base de cada vapor (sobre el grano)
        if (sy > 6) {
            oled.drawLine( 9, sy,   10, sy-3);
            oled.drawLine(10, sy-3,  9, sy-6);
            oled.drawLine(14, sy-2, 15, sy-5);
            oled.drawLine(15, sy-5, 14, sy-8);
            oled.drawLine(20, sy,   21, sy-3);
            oled.drawLine(21, sy-3, 20, sy-6);
        }

        oled.drawFrame(TX, 49, 97, 9);
        oled.sendBuffer();
        delay(200);
    }

    // Fase 2: barra de progreso se llena (32 pasos × 25 ms = 0.8 s)
    for (int fill = 0; fill <= 95; fill += 3) {
        oled.clearBuffer();
        drawBase();
        oled.drawFrame(TX, 49, 97, 9);
        if (fill > 0) oled.drawBox(TX + 1, 50, fill, 7);
        char pct[6];
        snprintf(pct, sizeof(pct), "%3d%%", (int)(fill * 100 / 95));
        oled.setFont(u8g2_font_4x6_tr);
        oled.drawStr(TX + 38, 57, pct);
        oled.sendBuffer();
        delay(25);
    }

    // Fase 3: "Listo!" 0.5 s
    oled.clearBuffer();
    drawBase();
    oled.drawFrame(TX, 49, 97, 9);
    oled.drawBox(TX + 1, 50, 95, 7);
    oled.setFont(u8g2_font_5x7_tr);
    oled.drawStr(TX + 26, 57, "Listo!");
    oled.sendBuffer();
    delay(500);
}

// Fast clear: only valid when I2C is known-healthy (before WiFi radio starts).
void displayClear() {
    oled.clearBuffer();
    oled.sendBuffer();
}

// Re-initialize I2C bus and OLED controller after WiFi radio activity.
//
// Wire.end() is intentionally NOT called here.  On this ESP32 silicon revision
// Wire.end() leaves the I2C peripheral in a state that Wire.begin() cannot
// recover, breaking all subsequent I2C transactions permanently.  The ESP32
// Arduino Wire.begin() with the same pins does log "Bus already started" and
// skips the hardware reinit, but the peripheral is still functional — it only
// needs the pin-level bus recovery (9 SCL pulses + STOP) to unlock the slave,
// followed by oled.begin() to resend the SSD1306 initialization sequence.
void displayReinit() {
    // Recuperación de bus I2C + reinit del controlador SSD1306 tras actividad WiFi.
    // Wire.end() NO se llama: en este ESP32 deja el periférico en estado irrecuperable.
    i2cBusRecovery();
    Wire.begin(PIN_SDA, PIN_SCL);
    delay(100);

    // Paso 4: reinicializar controlador SSD1306.
    // oled.begin() envía init + u8g2_ClearDisplay() internamente, pero si el
    // bus I2C está inestable post-WiFi, algunas páginas de GRAM no se limpian
    // y queda texto fantasma (ej. "Conectando WiFi" encima de los datos).
    // Solución: 8 ciclos de clearBuffer+sendBuffer. Aunque algún ciclo falle
    // en páginas individuales, los siguientes las sobreescriben.
    Wire.setTimeOut(30);   // re-aplicar timeout tras bus recovery
    bool ok = oled.begin();
    if (!ok) Serial.println("[Display] Reinit FALLO — SSD1306 no responde!");
    oled.setContrast(220);
    delay(80);
    for (int i = 0; i < 8; i++) {
        oled.clearBuffer();
        oled.sendBuffer();
        delay(15);
    }
}

void displayMensaje(const char* l1, const char* l2, const char* l3, const char* l4) {
    oled.clearBuffer();
    oled.setFont(u8g2_font_6x10_tr);
    if (l1 && strlen(l1)) oled.drawStr(0, 12, l1);
    if (l2 && strlen(l2)) oled.drawStr(0, 26, l2);
    if (l3 && strlen(l3)) oled.drawStr(0, 40, l3);
    if (l4 && strlen(l4)) oled.drawStr(0, 54, l4);
    oled.sendBuffer();
}

// ── Helpers de dibujo ─────────────────────────────────────────

static void dibujarIcono(int x, int y, const char* tipo) {
    if      (strcmp(tipo, "TEMP")   == 0) oled.drawXBM(x, y, 8, 8, ICO_TEMP);
    else if (strcmp(tipo, "GOTA")   == 0) oled.drawXBM(x, y, 8, 8, ICO_GOTA);
    else if (strcmp(tipo, "RAYO")   == 0) oled.drawXBM(x, y, 8, 8, ICO_RAYO);
    else                                   oled.drawXBM(x, y, 8, 8, ICO_PLANTA);
}

static void dibujarBarra(int x, int y, int ancho, int alto, float pct) {
    oled.drawFrame(x, y, ancho, alto);
    int relleno = (int)(pct / 100.0f * (float)(ancho - 2));
    if (relleno > 0) oled.drawBox(x + 1, y + 1, relleno, alto - 2);
}

// ── Pantalla principal (2 páginas, 3 sensores cada una) ───────
static void dibujarHome(int pagina) {
    oled.setFont(u8g2_font_6x10_tr);
    String titulo = commGetNombre();
    if (titulo.length() > 14) titulo = titulo.substring(0, 14);
    oled.drawStr(0, 10, titulo.c_str());

    struct tm ti;
    if (getLocalTime(&ti, 0)) {
        char hora[6];
        sprintf(hora, "%02d:%02d", ti.tm_hour, ti.tm_min);
        oled.drawStr(93, 10, hora);
    }
    if (!WiFi.isConnected()) {
        oled.setFont(u8g2_font_4x6_tr);
        oled.drawStr(86, 10, "noWiFi");
    }
    oled.drawLine(0, 12, 127, 12);

    // 3 sensores por página: página 0 → índices 0-2, página 1 → índices 3-5
    oled.setFont(u8g2_font_6x10_tr);
    int inicio = pagina * 3;
    int fin    = min(inicio + 3, (int)NUM_SENSORES);
    int y      = 25;
    bool alguno = false;

    for (int i = inicio; i < fin; i++) {
        dibujarIcono(0, y - 8, sensores[i].icono);
        char buf[22];
        if (!sensores[i].conectado) {
            sprintf(buf, "%-9s  ---", sensores[i].nombre);
            oled.drawStr(10, y, buf);
        } else {
            alguno = true;
            // La corriente ya no es un sensor de esta lista: el ACS712 salió
            // del diseño y el consumo lo reportan el PZEM y el INA219.
            bool esHumedad = (strcmp(sensores[i].icono, "GOTA") == 0);
            if (esHumedad) {
                sprintf(buf, "%-9s%3.0f%%", sensores[i].nombre, sensores[i].valor);
                oled.drawStr(10, y, buf);
                dibujarBarra(95, y - 7, 32, 8, sensores[i].valor);
            } else {
                sprintf(buf, "%-9s%5.1f%s", sensores[i].nombre, sensores[i].valor, sensores[i].unidad);
                oled.drawStr(10, y, buf);
            }
        }
        y += 13;
    }
    // Mostrar "Detectando..." solo los primeros 8 s (antes de la primera
    // lectura de sensores en loop). Después de eso, los sensores sin datos
    // muestran "---" y el texto nunca queda pegado como píxel fantasma.
    if (!alguno && inicio == 0 && millis() < 8000) {
        oled.drawStr(15, 40, "Detectando...");
    }

    // Pie: estado del secado si el backend lo reportó, si no los controles.
    // El peso de retiro es el dato que el operario necesita ver sin abrir el
    // panel web, así que gana el espacio del pie cuando está disponible.
    oled.setFont(u8g2_font_4x6_tr);
    char footer[32];
    DryingStatus d = commGetDryingStatus();
    if (d.valido && d.hayLote && d.pesoRetiroMinG > 0) {
        if (d.listo)            snprintf(footer, sizeof(footer), "CAFE LISTO - retirar!");
        else if (d.sobreSecado) snprintf(footer, sizeof(footer), "SOBRE-SECADO %.0fg", d.pesoActualG);
        else if (d.pesoActualG >= 0)
            snprintf(footer, sizeof(footer), "%.0fg -> retiro %.0f-%.0fg",
                     d.pesoActualG, d.pesoRetiroMinG, d.pesoRetiroMaxG);
        else
            snprintf(footer, sizeof(footer), "Retiro: %.0f-%.0f g",
                     d.pesoRetiroMinG, d.pesoRetiroMaxG);
        if (d.alertCount > 0) {
            char tmp[38];
            snprintf(tmp, sizeof(tmp), "%s  (%d!)", footer, d.alertCount);
            strncpy(footer, tmp, sizeof(footer) - 1); footer[sizeof(footer)-1] = 0;
        }
    } else {
        int numPags = max(1, (NUM_SENSORES + 2) / 3);
        snprintf(footer, sizeof(footer), "[%d/%d]ARR/ABA SEL ATR", pagina + 1, numPags);
    }
    oled.drawStr(0, 63, footer);
}

// ── Lista de actuadores (ventana deslizante de 3) ─────────────
static void dibujarActuadores(int cursorMenu) {
    oled.setFont(u8g2_font_6x10_tr);
    oled.drawStr(0, 10, "Actuadores");
    oled.drawLine(0, 12, 127, 12);

    // Ventana de 3 ítems centrada en el cursor
    int inicio = max(0, min(cursorMenu - 1, NUM_ACTUADORES - 3));

    for (int i = inicio; i < NUM_ACTUADORES && i < inicio + 3; i++) {
        int  y   = 25 + (i - inicio) * 13;
        bool sel = (i == cursorMenu);
        if (sel) { oled.drawRBox(0, y - 9, 118, 12, 2); oled.setDrawColor(0); }
        char buf[22];
        sprintf(buf, "%-12s  %s", actuadores[i].nombre, actuadores[i].estado ? " ON" : "OFF");
        oled.drawStr(3, y, buf);
        if (sel) oled.setDrawColor(1);
    }

    // Indicadores de scroll (columna derecha)
    oled.setFont(u8g2_font_4x6_tr);
    if (inicio > 0)                    oled.drawStr(121, 22, "^");
    if (inicio + 3 < NUM_ACTUADORES)   oled.drawStr(121, 57, "v");

    oled.drawStr(0, 63, "ARR/ABA  SEL:ctrl  ATR:home");
}

// ── Control de actuador individual (relé ON/OFF) ──────────────
static void dibujarCtrlActuador(int cursorActuador) {
    Actuador& a = actuadores[cursorActuador];
    oled.setFont(u8g2_font_7x13B_tr);
    oled.drawStr(0, 14, a.nombre);
    oled.drawLine(0, 16, 127, 16);

    oled.setFont(u8g2_font_9x18B_tr);
    const char* etiqueta = a.estado ? "ENCENDIDO" : "APAGADO";
    int w = oled.getStrWidth(etiqueta);
    oled.drawStr((128 - w) / 2, 48, etiqueta);
    if (a.estado) oled.drawDisc(12, 38, 9);
    else          oled.drawCircle(12, 38, 9);
    oled.setFont(u8g2_font_4x6_tr);
    oled.drawStr(0, 63, "SEL:ON/OFF (manual)  ATR:volver");
}

// ── Selección de protocolo de secado A/B/C/D ──────────────────
static void dibujarProtocolo(DryingProtocol actual, bool activo) {
    ProtocolSettings s = protocolGetSettings(actual);
    oled.setFont(u8g2_font_7x13B_tr);
    oled.drawStr(0, 14, "Protocolo secado");
    oled.drawLine(0, 16, 127, 16);

    oled.setFont(u8g2_font_9x18B_tr);
    int w = oled.getStrWidth(s.label);
    oled.drawStr((128 - w) / 2, 38, s.label);

    oled.setFont(u8g2_font_6x10_tr);
    char buf[24];
    if (s.automated) sprintf(buf, "Setpoint: %.0f C", s.targetTempC);
    else             sprintf(buf, "Sin automatizacion");
    oled.drawStr(0, 50, buf);

    oled.setFont(u8g2_font_5x7_tr);
    oled.drawStr(0, 59, activo ? "Control: ACTIVO" : "Control: EN ESPERA");
    oled.setFont(u8g2_font_4x6_tr);
    oled.drawStr(0, 63, "ARR/ABA:cambiar  SEL:aplicar  ATR:volver");
}

// ── Menú configuración (ventana deslizante de 3) ─────────────
static void dibujarConfig(int cursorMenu) {
    // 0=WiFi Info, 1=Config WiFi (portal), 2=Cambiar ID, 3=Vincular, 4=Protocolo
    const char* opciones[] = {
        " WiFi Info",
        " Config WiFi",
        " Cambiar ID GH",
        " Vincular",
        " Protocolo secado"
    };
    const int NUM_OPCIONES = 5;
    oled.setFont(u8g2_font_6x10_tr);
    oled.drawStr(0, 10, "Configuracion");
    oled.drawLine(0, 12, 127, 12);

    // Ventana de 3 ítems centrada en el cursor (igual que actuadores)
    int inicio = max(0, min(cursorMenu - 1, NUM_OPCIONES - 3));
    for (int i = inicio; i < NUM_OPCIONES && i < inicio + 3; i++) {
        int  y   = 25 + (i - inicio) * 13;
        bool sel = (i == cursorMenu);
        if (sel) { oled.drawRBox(0, y - 9, 118, 12, 2); oled.setDrawColor(0); }
        oled.drawStr(4, y, opciones[i]);
        if (sel) oled.setDrawColor(1);
    }

    // Indicadores de scroll
    oled.setFont(u8g2_font_4x6_tr);
    if (inicio > 0)                 oled.drawStr(121, 22, "^");
    if (inicio + 3 < NUM_OPCIONES)  oled.drawStr(121, 57, "v");
    oled.drawStr(0, 63, "ARR/ABA:nav  SEL:entrar  ATR:home");
}

// ── Confirmación portal WiFi ──────────────────────────────────
static void dibujarWifiPortal() {
    oled.setFont(u8g2_font_6x10_tr);
    oled.drawStr(0, 10, "Config WiFi");
    oled.drawLine(0, 12, 127, 12);
    oled.setFont(u8g2_font_5x7_tr);
    oled.drawStr(0, 27, "Conecta tu celular a:");
    oled.drawStr(0, 38, "WiFi: SISCAN-Setup");
    oled.drawStr(0, 49, "Pass: secadorcafe");
    oled.drawStr(0, 60, "y edita URL + ID GH");
    oled.setFont(u8g2_font_4x6_tr);
    oled.drawStr(0, 63, "SEL:activar  ATR:cancelar");
}

// ── Editor de ID del invernadero ──────────────────────────────
static void dibujarSetGhId(int editGhId) {
    oled.setFont(u8g2_font_6x10_tr);
    oled.drawStr(0, 10, "ID Secador");
    oled.drawLine(0, 12, 127, 12);

    // Valor actual grande y centrado
    oled.setFont(u8g2_font_10x20_tr);
    char buf[8];
    sprintf(buf, "%d", editGhId);
    int w = oled.getStrWidth(buf);
    oled.drawStr((128 - w) / 2, 44, buf);

    oled.setFont(u8g2_font_5x7_tr);
    oled.drawStr(12, 56, "ARR +1   ABA -1");
    oled.setFont(u8g2_font_4x6_tr);
    oled.drawStr(0, 63, "SEL:guardar  ATR:cancelar");
}

// ── Estado WiFi ───────────────────────────────────────────────
static void dibujarWifi() {
    oled.setFont(u8g2_font_6x10_tr);
    oled.drawStr(0, 10, "Estado WiFi");
    oled.drawLine(0, 12, 127, 12);
    if (WiFi.isConnected()) {
        oled.drawStr(0, 26, "CONECTADO");
        String ssid = "Red: " + WiFi.SSID();
        oled.drawStr(0, 39, ssid.c_str());
        oled.drawStr(0, 52, WiFi.localIP().toString().c_str());
    } else {
        oled.drawStr(0, 28, "SIN CONEXION");
        oled.setFont(u8g2_font_5x7_tr);
        oled.drawStr(0, 42, "Abre: SISCAN-Setup");
        oled.drawStr(0, 52, "Pass: secadorcafe");
    }
    oled.setFont(u8g2_font_4x6_tr);
    oled.drawStr(0, 63, "ATR: volver");
}

// ── Pantalla vinculación ──────────────────────────────────────
static void dibujarVincular() {
    oled.setFont(u8g2_font_6x10_tr);
    oled.drawStr(0, 10, "Vincular Backend");
    oled.drawLine(0, 12, 127, 12);
    oled.setFont(u8g2_font_5x7_tr);

    String ghIdStr   = "ID: " + (commGetCodigo().isEmpty() ? "--" : commGetCodigo());
    String vinculado = "Vinculado: " + (commGetGhId() > 0 ? String(commGetGhId()) : "No");
    oled.drawStr(0, 26, ghIdStr.c_str());
    oled.drawStr(0, 38, vinculado.c_str());

    if (!commGetUrl().isEmpty()) {
        // Muestra la URL sin "https://"
        int start = commGetUrl().startsWith("https://") ? 8 : 0;
        String urlCorta = commGetUrl().substring(start, min((int)commGetUrl().length(), start + 22));
        oled.drawStr(0, 50, urlCorta.c_str());
    } else {
        oled.drawStr(0, 50, "Sin URL configurada");
    }
    oled.setFont(u8g2_font_4x6_tr);
    oled.drawStr(0, 63, "SEL:vincular  ATR:volver");
}

/* ══════════════ Avisos a pantalla completa ══════════════════════
 *
 * Dos cosas tienen que verse SIN que nadie abra el panel web:
 *   1. que el café ya llegó al punto de retiro del método Gravimet, y
 *   2. las alertas críticas (temperatura sobre 50 °C, sensor caído...).
 *
 * Ambas se pintan encima de cualquier pantalla, porque perder el punto de
 * retiro cuesta calidad y peso comercial. El aviso de "listo" es persistente
 * (alterna con la pantalla normal mientras la condición siga vigente); el de
 * alerta se muestra unos segundos cada vez que llega una distinta.
 */
#define AVISO_CICLO_MS   6000   // alterna aviso/pantalla normal cada 6 s
#define AVISO_VISIBLE_MS 3000   // de esos 6 s, 3 son del aviso

static char s_ultimaAlerta[64] = "";
static unsigned long s_alertaHastaMs = 0;

/** Pantalla completa de "café en su punto" / "sobre-secado". */
static void dibujarAvisoCafe(const DryingStatus& d) {
    const bool over = d.sobreSecado;
    oled.drawFrame(0, 0, 128, 64);
    oled.drawBox(2, 2, 124, 14);
    oled.setFont(u8g2_font_6x10_tr);
    oled.setDrawColor(0);
    oled.drawStr(over ? 14 : 24, 12, over ? "CAFE SOBRE-SECADO" : "*** CAFE LISTO ***");
    oled.setDrawColor(1);

    char buf[26];
    oled.setFont(u8g2_font_5x7_tr);
    oled.drawStr(5, 27, d.loteNombre);

    oled.setFont(u8g2_font_6x10_tr);
    if (d.pesoActualG >= 0) {
        snprintf(buf, sizeof(buf), "Muestra: %.0f g", d.pesoActualG);
        oled.drawStr(5, 41, buf);
    }
    oled.setFont(u8g2_font_5x7_tr);
    snprintf(buf, sizeof(buf), "Retiro: %.0f-%.0f g", d.pesoRetiroMinG, d.pesoRetiroMaxG);
    oled.drawStr(5, 52, buf);
    oled.drawStr(5, 62, over ? "Retiralo YA: perdio peso"
                             : "Retira el cafe del secador");
}

/** Pantalla completa de alerta importante. */
static void dibujarAvisoAlerta(const DryingStatus& d) {
    oled.drawFrame(0, 0, 128, 64);
    oled.drawBox(2, 2, 124, 14);
    oled.setFont(u8g2_font_6x10_tr);
    oled.setDrawColor(0);
    bool crit = (strcmp(d.alertNivel, "CRITICAL") == 0);
    oled.drawStr(crit ? 28 : 34, 12, crit ? "!! ALERTA !!" : "AVISO");
    oled.setDrawColor(1);

    // El mensaje viene recortado a 60 caracteres del backend; aquí se parte en
    // líneas de 25 (lo que entra con la fuente de 5x7 px).
    oled.setFont(u8g2_font_5x7_tr);
    char linea[26];
    int y = 26;
    const char* p = d.alertMsg;
    for (int l = 0; l < 4 && *p; l++) {
        int n = 0;
        while (n < 25 && p[n]) n++;
        // corta en el último espacio para no partir palabras a la mitad
        if (p[n]) { int c = n; while (c > 8 && p[c] != ' ') c--; if (c > 8) n = c; }
        strncpy(linea, p, n); linea[n] = 0;
        oled.drawStr(4, y, linea);
        p += n; while (*p == ' ') p++;
        y += 9;
    }
}

/** ¿Toca mostrar un aviso encima de la pantalla normal? */
static bool avisoActivo(const DryingStatus& d, bool& esAlerta) {
    esAlerta = false;
    if (!d.valido) return false;

    // Alerta nueva → se muestra unos segundos seguidos.
    if (d.alertMsg[0] && strcmp(d.alertMsg, s_ultimaAlerta) != 0) {
        strncpy(s_ultimaAlerta, d.alertMsg, sizeof(s_ultimaAlerta) - 1);
        s_alertaHastaMs = millis() + 8000;
    }
    if (millis() < s_alertaHastaMs &&
        (strcmp(d.alertNivel, "CRITICAL") == 0 || strcmp(d.alertNivel, "WARNING") == 0)) {
        esAlerta = true;
        return true;
    }
    // Café listo / sobre-secado: parpadea indefinidamente mientras siga así.
    if (d.hayLote && (d.listo || d.sobreSecado))
        return (millis() % AVISO_CICLO_MS) < AVISO_VISIBLE_MS;
    return false;
}

// ── Dispatcher principal ──────────────────────────────────────
void displayRender(EstadoMenu estado, int cursorMenu,
                   int cursorActuador, int cursorAngulo,
                   int homePage, int editGhId,
                   DryingProtocol protocoloActual, bool protocoloActivo) {
    (void)cursorAngulo;  // ya no aplica (sin servo en el secador) — se conserva por compatibilidad de firma

    // Los avisos solo interrumpen el HOME: si el operador está navegando el
    // menú, se respeta lo que esté haciendo.
    DryingStatus d = commGetDryingStatus();
    bool esAlerta = false;
    if (estado == MENU_HOME && avisoActivo(d, esAlerta)) {
        oled.clearBuffer();
        if (esAlerta) dibujarAvisoAlerta(d);
        else          dibujarAvisoCafe(d);
        oled.sendBuffer();
        return;
    }

    oled.clearBuffer();
    switch (estado) {
        case MENU_HOME:          dibujarHome(homePage);                                    break;
        case MENU_ACTUADORES:    dibujarActuadores(cursorMenu);                            break;
        case MENU_CTRL_ACTUADOR: dibujarCtrlActuador(cursorActuador);                      break;
        case MENU_CONFIG:        dibujarConfig(cursorMenu);                                break;
        case MENU_WIFI_INFO:     dibujarWifi();                                            break;
        case MENU_VINCULAR:      dibujarVincular();                                        break;
        case MENU_WIFI_PORTAL:   dibujarWifiPortal();                                       break;
        case MENU_SET_GHID:      dibujarSetGhId(editGhId);                                 break;
        case MENU_PROTOCOLO:     dibujarProtocolo(protocoloActual, protocoloActivo);        break;
    }
    oled.sendBuffer();
}

// ── Pantalla de auto-chequeo de sensores (arranque) ───────────
// Muestra el resultado del self-test: solo un DHT22 por fila (la pareja
// temp/hum comparte GPIO, así que se agrupa por pin). Con fallas, la
// pantalla se mantiene más tiempo en setup() para que el operador la lea.
void displayRenderSelfTest(int fallas) {
    oled.clearBuffer();
    oled.setFont(u8g2_font_6x10_tr);
    oled.drawStr(0, 10, fallas == 0 ? "Sensores: TODO OK" : "REVISAR SENSORES!");
    oled.drawLine(0, 12, 127, 12);

    oled.setFont(u8g2_font_5x7_tr);
    int y = 22;
    int shownPins[MAX_SENSORES]; int nShown = 0;
    for (int i = 0; i < NUM_SENSORES && y <= 63; i++) {
        // agrupar por GPIO: un DHT22/DHT11 físico da 2 entradas (T+H) → mostrar una sola fila
        bool isDHT = (strcmp(sensores[i].protocol, "DHT22") == 0 ||
                      strcmp(sensores[i].protocol, "DHT11") == 0);
        bool yaMostrado = false;
        for (int s = 0; s < nShown; s++)
            if (shownPins[s] == sensores[i].gpioPin && isDHT) yaMostrado = true;
        if (yaMostrado) continue;
        if (isDHT) shownPins[nShown++] = sensores[i].gpioPin;

        char buf[26];
        // quita prefijo "T "/"H " del nombre para la fila agrupada
        const char* nom = sensores[i].nombre;
        if ((nom[0]=='T' || nom[0]=='H') && nom[1]==' ') nom += 2;
        snprintf(buf, sizeof(buf), "%-11s g%-2d %s",
                 nom, sensores[i].gpioPin,
                 sensores[i].conectado ? "OK" : "FALLA");
        oled.drawStr(0, y, buf);
        y += 8;
    }
    oled.sendBuffer();
}
