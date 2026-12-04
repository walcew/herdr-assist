#!/usr/bin/env python3
"""Captura a tela do painel num build com -DHERDR_DEV_SHOT (ver src/dev_shot.c).

Uso: dev_shot.py PORTA SAIDA.png [COMANDOS]
COMANDOS são enviados antes da captura, um por vez com pausa: h/s/d = abas
home/sessões/dash, v = lista/mosaico, x = expande/recolhe o 1º card, 0-3 = liga/desliga um filtro de status.
Precisa do pyserial (o python do PlatformIO já tem). Logo após o boot a
primeira captura às vezes não responde: rode de novo.
"""
import base64
import struct
import sys
import time
import zlib

import serial


def write_png(path, w, h, rgb565_be):
    # LV_COLOR_16_SWAP=1: cada pixel vem big-endian
    rows = bytearray()
    for y in range(h):
        rows.append(0)
        for x in range(w):
            i = 2 * (y * w + x)
            v = (rgb565_be[i] << 8) | rgb565_be[i + 1]
            r, g, b = (v >> 11) & 0x1F, (v >> 5) & 0x3F, v & 0x1F
            rows += bytes(((r * 255) // 31, (g * 255) // 63, (b * 255) // 31))

    def chunk(tag, data):
        c = tag + data
        return struct.pack(">I", len(data)) + c + struct.pack(">I", zlib.crc32(c))

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(bytes(rows), 9)))
        f.write(chunk(b"IEND", b""))


def main():
    port, out = sys.argv[1], sys.argv[2]
    cmds = sys.argv[3] if len(sys.argv) > 3 else ""
    s = serial.Serial(port, 115200, timeout=1)
    for c in cmds:
        s.write(c.encode())
        time.sleep(1.0)
    s.reset_input_buffer()
    s.write(b"p")
    deadline = time.time() + 120   # ~40 s por quadro: a USB do console é lenta
    size, data, inside = None, bytearray(), False
    while time.time() < deadline:
        line = s.readline().decode(errors="ignore").strip()
        if line.startswith("SHOT-BEGIN"):
            _, w, h = line.split()
            size, inside = (int(w), int(h)), True
        elif line == "SHOT-END" and inside:
            break
        elif inside and line and all(ch.isalnum() or ch in "+/=" for ch in line):
            data += base64.b64decode(line)
    else:
        sys.exit("timeout: nenhum SHOT-END (build sem -DHERDR_DEV_SHOT?)")
    w, h = size
    if len(data) != w * h * 2:
        sys.exit("captura corrompida: %d bytes, esperado %d" % (len(data), w * h * 2))
    write_png(out, w, h, data)
    print(out)


if __name__ == "__main__":
    main()
