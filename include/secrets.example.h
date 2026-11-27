#pragma once
/* ─────────────────────────────────────────────────────────────────────────────
 *  PLANTILLA — cópiala como `include/secrets.h` y pon ahí la clave real.
 *
 *  `secrets.h` NO debe compartirse: ni en el repositorio, ni en el anexo de
 *  código de la tesis, ni por correo. Este archivo de ejemplo sí.
 *
 *  ¿De dónde sale la clave?
 *    WordPress → Ajustes → SISCAN. El plugin genera una al activarse y la
 *    muestra ahí. Si la regeneras en esa pantalla, hay que actualizar este
 *    archivo y volver a grabar el ESP32 — el equipo dejará de poder escribir
 *    hasta que coincidan.
 *
 *  Alternativa para el servidor: definir SISCAN_DEVICE_KEY en `wp-config.php`,
 *  que tiene prioridad sobre la opción guardada en la base de datos.
 * ───────────────────────────────────────────────────────────────────────────── */

#define DEVICE_API_KEY "pega-aqui-la-clave-de-Ajustes-SISCAN"
