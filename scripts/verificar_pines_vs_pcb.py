"""Cruza el mapa de pines del firmware contra la netlist real del PCB.

No compara comentarios: lee los #define de config.h y los pads de U1 en el
.kicad_pcb, y exige que cada función caiga en el GPIO que la placa cablea.
"""
import io
import re
import sys

sys.path.insert(0, r'C:/Users/Cisna/Documents/Tesis/secador-cafe/Pcb/secador_cafe_pcb')
import sexp
import schtool as T

FW = r'C:/Users/Cisna/Documents/Tesis/secador-cafe/firmware/include/config.h'
PCB = r'C:/Users/Cisna/Documents/Tesis/secador-cafe/Pcb/secador_cafe_pcb/secador_cafe.kicad_pcb'

# función del firmware  ->  net que el PCB lleva a ese pin
#
# Vuelta al ESP32 DevKitC (PCB rev. C). La migración a la LilyGO T-Call se
# evaluó y se descartó: su SIM800L es solo 2G, y en Nariño el 2G está apagado
# (Tigo a nivel nacional desde nov-2022; Movistar incluyó a Nariño en la fase 1
# de oct-2024). Ver PROGRESO_SESION.md, sesión 15.
ESPERADO = {
    'PIN_DHT_BUS':          'DHT_BUS',
    'PIN_MUX_S0':           'MUX_S0',
    'PIN_MUX_S1':           'MUX_S1',
    'PIN_MUX_S2':           'MUX_S2',
    'PIN_HUMEDAD_CAFE':     'ADC_HUM',
    'PIN_PZEM_TX':          'PZEM_CMD',
    'PIN_PZEM_RX':          'PZEM_RSP',
    'PIN_RELE_VENTILADORES': 'SSR_FAN',
    'PIN_RELE_CALEFACTOR':  'SSR_HEAT_1',
    'PIN_RELE_LUCES':       'SSR_HEAT_2',
    'PIN_LED_STATUS':       'LED_STATUS',
    'PIN_BTN_UP':           'BTN_UP',
    'PIN_BTN_DOWN':         'BTN_DOWN',
    'PIN_BTN_SELECT':       'BTN_SEL',
    'PIN_BTN_BACK':         'BTN_BACK',
    'PIN_SDA':              'I2C_SDA',
    'PIN_SCL':              'I2C_SCL',
}

# ── firmware ──
src = io.open(FW, encoding='utf-8', newline='').read()
fw = {}
for m in re.finditer(r'^#define\s+(PIN_[A-Z0-9_]+)\s+(\d+)', src, re.M):
    fw[m.group(1)] = int(m.group(2))

# ── PCB: pads de U1 ──
txt, root = T.load(PCB)
gpio2net = {}
for fp in sexp.findall(root, 'footprint'):
    if T.sym_ref(fp) != 'U1':
        continue
    for pad in sexp.findall(fp, 'pad'):
        fn = sexp.find(pad, 'pinfunction')
        nn = sexp.find(pad, 'net')
        if not fn or not nn:
            continue
        name = sexp.unquote(fn[1])
        net = sexp.unquote(nn[1])
        m = re.match(r'IO(\d+)', name)
        if m:
            gpio2net[int(m.group(1))] = net

print('%-24s %-6s %-14s %-14s %s'
      % ('DEFINE', 'GPIO', 'FIRMWARE ESPERA', 'PCB CABLEA', ''))
print('-' * 78)
malos = 0
for d, esperado in sorted(ESPERADO.items(), key=lambda kv: fw.get(kv[0], 999)):
    if d not in fw:
        print('%-24s %-6s %-14s %-14s FALTA EL DEFINE' % (d, '?', esperado, '?'))
        malos += 1
        continue
    g = fw[d]
    real = gpio2net.get(g, '(sin net)')
    ok = (real == esperado)
    if not ok:
        malos += 1
    print('%-24s %-6d %-14s %-14s %s'
          % (d, g, esperado, real, 'OK' if ok else '<<< NO COINCIDE'))

print('-' * 78)
if malos:
    print('%d discrepancias entre firmware y PCB' % malos)
    sys.exit(1)
print('Los %d pines del firmware coinciden con la netlist del PCB.' % len(ESPERADO))

# Comprobación extra: ningún GPIO usado dos veces por el firmware
usados = {}
for d, g in fw.items():
    if d in ESPERADO:
        usados.setdefault(g, []).append(d)
dup = {g: v for g, v in usados.items() if len(v) > 1}
if dup:
    print('COLISION de pines en el firmware:', dup)
    sys.exit(1)
print('Sin colisiones: cada GPIO tiene una sola funcion.')


