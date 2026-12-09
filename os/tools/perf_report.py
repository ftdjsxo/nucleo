#!/usr/bin/env python3
"""
Statistiche al secondo dei test di carico di Nucleo -> JSON per il report.

  perf_report.py OUT.json MHZ:LOG [MHZ:LOG ...]

Ogni riga "nucleo: fps ..." del log e' un secondo di emulazione. Lo scenario
e' dedotto da cosa c'era a schermo in quel secondo: numero di comandi della
scena e occupazione del bus del display.
"""
import json
import re
import sys

LINE = re.compile(
    r"fps ([\d.]+) \| ridisegnati (\d+) \| frame ([\d.]+) ms \(max ([\d.]+)\) \| render ([\d.]+) ms \| "
    r"spi (\d+)% \| persi (\d+) \| oltre 16.7ms (\d+) \| cmd (\d+)")


def scenario(i, cmds, spi):
    if i == 0:
        return "Avvio"
    if cmds >= 200:
        return "Glyph a schermo intero"
    if spi <= 2:
        return "Riposo"
    if 25 <= cmds <= 40:
        return "App Settings"
    if cmds >= 74:
        return "Centro di controllo"
    return "Home: scroll e transizioni"


def main():
    out, runs = sys.argv[1], sys.argv[2:]
    rows = []
    for run in runs:
        mhz, path = run.split(":", 1)
        i = 0
        for line in open(path, errors="replace"):
            m = LINE.search(line)
            if not m:
                continue
            fps, drawn, fav, fmax, rend, spi, lost, late, cmds = m.groups()
            rows.append({
                "mhz": int(mhz),
                "secondo": i,
                "scenario": scenario(i, int(cmds), int(spi)),
                "fps": float(fps),
                "ridisegnati": int(drawn),
                "frame_medio_ms": float(fav),
                "frame_max_ms": float(fmax),
                "render_ms": float(rend),
                "bus_pct": int(spi),
                "persi": int(lost),
                "oltre_budget": int(late),
                "comandi": int(cmds),
            })
            i += 1
    meta = [
        {"label": "perf_report.py", "value": open(__file__).read(), "type": "code", "lang": "python"},
        {"label": "Input", "value": ", ".join(r.split(":", 1)[1].split("/")[-1] for r in runs)},
    ]
    json.dump({"rows": rows, "meta": meta}, open(out, "w"), ensure_ascii=False)
    print(len(rows), "righe")


if __name__ == "__main__":
    main()
