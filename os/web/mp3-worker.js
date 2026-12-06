/*
 * Nucleo Sync - codifica MP3 in un worker con lamejs (vendor/lame.min.js, LGPL, http://lame.sourceforge.net).
 * Ingresso: { pcm: [Int16Array] o [L, R], rate, kbps }. Uscita: { progress } ... { data: Uint8Array }.
 */
/* global lamejs */
importScripts('vendor/lame.min.js');

onmessage = function (e) {
    var m = e.data;
    try {
        var L = m.pcm[0], R = m.pcm[1];
        var enc = new lamejs.Mp3Encoder(R ? 2 : 1, m.rate, m.kbps);
        var n = L.length, step = 1152 * 40, parts = [], total = 0, last = 0;
        for (var i = 0; i < n; i += step) {
            var end = Math.min(n, i + step);
            var out = R ? enc.encodeBuffer(L.subarray(i, end), R.subarray(i, end)) : enc.encodeBuffer(L.subarray(i, end));
            if (out.length) {
                parts.push(out);
                total += out.length;
            }
            var now = Date.now();
            if (now - last > 150) {
                last = now;
                postMessage({ progress: end / n });
            }
        }
        var fl = enc.flush();
        if (fl.length) {
            parts.push(fl);
            total += fl.length;
        }
        var data = new Uint8Array(total), o = 0;
        for (var k = 0; k < parts.length; k++) {
            data.set(new Uint8Array(parts[k].buffer, parts[k].byteOffset, parts[k].length), o);
            o += parts[k].length;
        }
        postMessage({ progress: 1 });
        postMessage({ data: data }, [data.buffer]);
    } catch (err) {
        postMessage({ error: String(err && err.message || err) });
    }
};
