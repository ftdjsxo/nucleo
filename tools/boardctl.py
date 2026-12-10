#!/usr/bin/env python3
"""
Control an emulated Waveshare ESP32-S3 1.47" board through QMP.

  boardctl.py SOCKET touch X Y [HOLD_MS]     finger on panel pixel (X, Y) of the glass (172x320, or 240x320 with
                                            --glass 240 and on the ESP32 + ILI9341)
  boardctl.py SOCKET swipe X0 Y0 X1 Y1 [MS]  drag the finger
  boardctl.py SOCKET doubletap X Y          two quick taps (one connection: real timing)
  boardctl.py SOCKET boot [HOLD_MS]          press the BOOT button
  boardctl.py SOCKET battery MV              battery voltage (mV)
  boardctl.py SOCKET tilt ROLL PITCH         board orientation in degrees (IMU, 1.47B)
  boardctl.py SOCKET screenshot FILE.png     save the window (LCD + status strip)
  boardctl.py SOCKET tears                   refreshes of the panel and how many showed a tear
  boardctl.py SOCKET sd-eject                pull the microSD out of the slot (ESP32 + ILI9341)
  boardctl.py SOCKET sd-insert IMG.img       put a card (raw FAT image) in the slot
  boardctl.py SOCKET quit                    close the emulator

SOCKET is the QMP unix socket given to QEMU with -qmp unix:SOCKET,server,nowait.
"""
import json
import os
import socket
import subprocess
import sys
import time

BEZEL = 10
SCALE = 2
LCD_W, LCD_H = 172, 320
OVERLAY = 40
SURF_W = LCD_W * SCALE + 2 * BEZEL
SURF_H = LCD_H * SCALE + 2 * BEZEL + OVERLAY


class Qmp:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect(path)
        self.f = self.s.makefile("rw")
        self._read()  # greeting
        self.cmd("qmp_capabilities")

    def _read(self):
        while True:
            line = self.f.readline()
            if not line:
                raise RuntimeError("QMP connection closed")
            msg = json.loads(line)
            if "event" not in msg:
                return msg

    def cmd(self, name, **args):
        self.f.write(json.dumps({"execute": name, "arguments": args}) + "\n")
        self.f.flush()
        r = self._read()
        if "error" in r:
            raise RuntimeError(r["error"])
        return r.get("return")


def use_panel_geometry(q):
    """Geometria letta dal pannello: vetro 172, 240 (--glass 240 o ESP32 + ILI9341) e striscia di
    stato sotto il display (40 px sulle schede S3, nessuna sulla ESP32 + ILI9341)"""
    global LCD_W, LCD_H, OVERLAY, SURF_W, SURF_H

    def prop(name):
        try:
            return int(q.cmd("qom-get", path="/machine/lcd", property=name))
        except (RuntimeError, ValueError, TypeError):
            return None

    w, h, ov = prop("width"), prop("height"), prop("overlay-height")
    if w:
        LCD_W = w
    if h:
        LCD_H = h
    if ov is not None:
        OVERLAY = ov
    SURF_W = LCD_W * SCALE + 2 * BEZEL
    SURF_H = LCD_H * SCALE + 2 * BEZEL + OVERLAY


def abs_events(x, y):
    sx = BEZEL + x * SCALE + SCALE // 2
    sy = BEZEL + y * SCALE + SCALE // 2
    ax = round(sx * 0x7FFF / (SURF_W - 1))
    ay = round(sy * 0x7FFF / (SURF_H - 1))
    return [{"type": "abs", "data": {"axis": "x", "value": ax}},
            {"type": "abs", "data": {"axis": "y", "value": ay}}]


def button(down):
    return {"type": "btn", "data": {"down": down, "button": "left"}}


def key(code, down):
    return {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": code}}}


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    q = Qmp(sys.argv[1])
    use_panel_geometry(q)
    op, a = sys.argv[2], sys.argv[3:]

    if op == "touch":
        x, y = int(a[0]), int(a[1])
        hold = int(a[2]) if len(a) > 2 else 150
        q.cmd("input-send-event", events=abs_events(x, y) + [button(True)])
        time.sleep(hold / 1000)
        q.cmd("input-send-event", events=[button(False)])
    elif op == "doubletap":
        x, y = int(a[0]), int(a[1])
        for i in range(2):
            q.cmd("input-send-event", events=abs_events(x, y) + [button(True)])
            time.sleep(0.06)
            q.cmd("input-send-event", events=[button(False)])
            time.sleep(0.12 if i == 0 else 0)
    elif op == "swipe":
        x0, y0, x1, y1 = map(int, a[:4])
        ms = int(a[4]) if len(a) > 4 else 300
        steps = max(2, ms // 15)
        q.cmd("input-send-event", events=abs_events(x0, y0) + [button(True)])
        for i in range(1, steps + 1):
            t = i / steps
            q.cmd("input-send-event", events=abs_events(round(x0 + (x1 - x0) * t), round(y0 + (y1 - y0) * t)))
            time.sleep(ms / 1000 / steps)
        q.cmd("input-send-event", events=[button(False)])
    elif op == "boot":
        hold = int(a[0]) if a else 120
        q.cmd("input-send-event", events=[key("b", True)])
        time.sleep(hold / 1000)
        q.cmd("input-send-event", events=[key("b", False)])
    elif op == "battery":
        q.cmd("qom-set", path="/machine", property="battery-mv", value=int(a[0]))
    elif op == "tilt":
        q.cmd("qom-set", path="/machine", property="roll-mdeg", value=round(float(a[0]) * 1000))
        q.cmd("qom-set", path="/machine", property="pitch-mdeg", value=round(float(a[1]) * 1000))
    elif op == "screenshot":
        out = os.path.abspath(a[0])
        ppm = out[:-4] + ".ppm" if out.endswith(".png") else out
        q.cmd("screendump", filename=ppm)
        if out.endswith(".png"):
            subprocess.run(["sips", "-s", "format", "png", ppm, "--out", out],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
            os.remove(ppm)
    elif op == "tears":
        t = q.cmd("qom-get", path="/machine/lcd", property="tears")
        n = q.cmd("qom-get", path="/machine/lcd", property="refreshes")
        print(f"refresh {n}, con strappo {t}")
    elif op == "sd-eject":
        q.cmd("eject", device="sd0", force=True)
    elif op == "sd-insert":
        q.cmd("blockdev-change-medium", device="sd0", filename=os.path.abspath(a[0]), format="raw")
    elif op == "quit":
        try:
            q.cmd("quit")
        except RuntimeError:
            pass
    else:
        print(__doc__)
        sys.exit(1)


if __name__ == "__main__":
    main()
