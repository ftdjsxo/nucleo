/*
 * Nucleo Sync - conversioni nel browser, prima dell'invio al dispositivo.
 *
 *  musica -> MP3 MPEG-1 Layer III CBR <= 128 kbit/s con tag ID3v2.3 (TIT2, TPE1 in UTF-16)
 *  video  -> MP4 faststart: MJPEG 320x176 a 30 fps + MP3 mono 64 kbit/s 44,1 kHz, interlacciati
 *  foto   -> JPEG baseline dentro lo schermo (320x172, 172x320 o 172x172), orientamento EXIF applicato
 *
 * L'MP3 si codifica con lamejs (vendor/lame.min.js, LGPL) in un worker. Tutto e' esposto in
 * window.NucleoConvert; l'interfaccia e' in app.js.
 */
(function (G) {
'use strict';

var BASE = document.currentScript && document.currentScript.src ? new URL('.', document.currentScript.src).href : './';
var TE = new TextEncoder();
var FPS = 30, VW = 320, VH = 176;
var AUDIO_SKIP = 1105;          /* ritardo del codificatore LAME (576) + del decodificatore (529) */

/* ------------------------------------------------------------------ errori e utilita' */

function fail(code, msg) {
    var e = new Error(msg);
    e.code = code;              /* unsupported | failed | canceled | toolarge */
    return e;
}

function checkAbort(signal) {
    if (signal && signal.aborted) {
        throw fail('canceled', 'Canceled');
    }
}

function readBytes(blob, start, end) {
    var b = blob.slice(start || 0, end == null ? blob.size : end);
    if (b.arrayBuffer) {
        return b.arrayBuffer().then(function (a) { return new Uint8Array(a); });
    }
    return new Promise(function (res, rej) {
        var r = new FileReader();
        r.onload = function () { res(new Uint8Array(r.result)); };
        r.onerror = function () { rej(r.error); };
        r.readAsArrayBuffer(b);
    });
}

function latin1(b, s, e) {
    var r = '';
    for (var i = s; i < e && i < b.length; i++) {
        r += String.fromCharCode(b[i]);
    }
    return r;
}

function be32(b, i) { return b[i] * 16777216 + (b[i + 1] << 16 | b[i + 2] << 8 | b[i + 3]); }
function le32(b, i) { return b[i + 3] * 16777216 + (b[i + 2] << 16 | b[i + 1] << 8 | b[i]); }
function syncsafe(b, i) { return (b[i] & 127) << 21 | (b[i + 1] & 127) << 14 | (b[i + 2] & 127) << 7 | (b[i + 3] & 127); }

function utf8(b) {
    try {
        return new TextDecoder('utf-8').decode(b);
    } catch (e) {
        return latin1(b, 0, b.length);
    }
}

function clean(s) {
    return String(s || '').replace(/[\u0000-\u001f\u007f﻿]/g, ' ').replace(/\s+/g, ' ').trim();
}

function makeCanvas(w, h) {
    var c = document.createElement('canvas');
    c.width = w;
    c.height = h;
    return c;
}

function toJpeg(canvas, q) {
    return new Promise(function (res, rej) {
        canvas.toBlob(function (b) {
            if (b) {
                res(b);
            } else {
                rej(fail('failed', 'JPEG encoding failed'));
            }
        }, 'image/jpeg', q);
    });
}

/* ------------------------------------------------------------------ nomi dei file */

/* Nome sicuro per FAT32: niente / \ : * ? " < > |, spazi compressi, al piu' ~90 byte UTF-8 */
function sanitizeName(s, maxBytes) {
    maxBytes = maxBytes || 90;
    s = String(s || '');
    if (s.normalize) {
        s = s.normalize('NFC');
    }
    s = s.replace(/[\/\\:*?"<>|]/g, '-').replace(/[\u0000-\u001f\u007f]/g, '').replace(/\s+/g, ' ').trim();
    s = s.replace(/^[.\s]+/, '').replace(/[.\s]+$/, '');
    if (TE.encode(s).length > maxBytes) {
        var out = '', n = 0;
        for (var ch of s) {
            var l = TE.encode(ch).length;
            if (n + l > maxBytes) {
                break;
            }
            out += ch;
            n += l;
        }
        s = out.replace(/[.\s]+$/, '');
    }
    return s;
}

function splitExt(name) {
    var m = /^(.*?)(\.[^.\s\/]{1,10})?$/.exec(name);
    return { base: m[1], ext: m[2] || '' };
}

/* Titolo e artista dal nome del file: "Artista - Titolo", "01 - Titolo", "01. Titolo" */
function nameTags(fileName) {
    var base = splitExt(fileName).base.replace(/_/g, ' ').replace(/\s+/g, ' ').trim();
    base = base.replace(/^(?:\d{1,3}\s*[-.)]\s*|0\d\s+)(?=\S)/, '');
    var m = /^(.+?)\s+[-–—]\s+(.+)$/.exec(base);
    if (m && !/^\d+$/.test(m[1])) {
        return { artist: m[1].trim(), title: m[2].trim() };
    }
    return { artist: '', title: base || 'Untitled' };
}

/* ------------------------------------------------------------------ riconoscimento del contenitore */

function sniff(b) {
    var s4 = latin1(b, 0, 4);
    if (s4 === 'fLaC') {
        return 'flac';
    }
    if (s4 === 'OggS') {
        return 'ogg';
    }
    if (s4 === 'RIFF' && latin1(b, 8, 12) === 'WAVE') {
        return 'wav';
    }
    if (s4 === 'FORM') {
        return 'aiff';
    }
    if (be32(b, 0) === 0x1A45DFA3) {
        return 'webm';
    }
    if (/^(ftyp|moov|mdat|free|skip|wide|pnot)$/.test(latin1(b, 4, 8))) {
        return 'mp4';
    }
    if (latin1(b, 0, 3) === 'ID3') {
        var t = parseId3v2(b, 0);
        if (t && latin1(b, t.end, t.end + 4) === 'fLaC') {
            return 'flac';
        }
        return 'mp3';
    }
    if (mp3Hdr(b, 0)) {
        return 'mp3';
    }
    return '';
}

/* ------------------------------------------------------------------ tag ID3 */

function unsync(b) {
    var out = new Uint8Array(b.length), n = 0;
    for (var i = 0; i < b.length; i++) {
        out[n++] = b[i];
        if (b[i] === 0xFF && b[i + 1] === 0) {
            i++;
        }
    }
    return out.subarray(0, n);
}

function id3Text(enc, b) {
    var s = '';
    try {
        if (enc === 0) {
            s = latin1(b, 0, b.length);
        } else if (enc === 1 || enc === 2) {
            var be = enc === 2;
            if (b[0] === 0xFE && b[1] === 0xFF) {
                be = true;
            } else if (b[0] === 0xFF && b[1] === 0xFE) {
                be = false;
            }
            s = new TextDecoder(be ? 'utf-16be' : 'utf-16le').decode(b);
        } else {
            s = utf8(b);
        }
    } catch (e) {
        return '';
    }
    return s.replace(/﻿/g, '').split('\u0000').map(clean).filter(Boolean).join(', ');
}

/* ID3v2.2/2.3/2.4 a partire da off: { end, title, artist } o null */
function parseId3v2(b, off) {
    if (b.length < off + 10 || latin1(b, off, off + 3) !== 'ID3') {
        return null;
    }
    var ver = b[off + 3], flags = b[off + 5];
    if (ver < 2 || ver > 4) {
        return null;
    }
    var size = syncsafe(b, off + 6);
    var res = { end: off + 10 + size + (flags & 0x10 ? 10 : 0), title: '', artist: '' };
    var body = b.subarray(off + 10, Math.min(b.length, off + 10 + size));
    if (flags & 0x80 && ver < 4) {
        body = unsync(body);
    }
    var p = 0;
    if (flags & 0x40) {
        p = ver === 3 ? 4 + be32(body, 0) : ver === 4 ? syncsafe(body, 0) : 0;
    }
    var fh = ver === 2 ? 6 : 10;
    while (p + fh <= body.length && body[p] !== 0) {
        var id = latin1(body, p, p + (ver === 2 ? 3 : 4));
        var fs = ver === 2 ? body[p + 3] << 16 | body[p + 4] << 8 | body[p + 5] : ver === 4 ? syncsafe(body, p + 4) : be32(body, p + 4);
        var ff = ver === 2 ? 0 : body[p + 9];
        var data = body.subarray(p + fh, p + fh + fs);
        var skip = ver === 3 ? ff & 0xC0 : ver === 4 ? ff & 0x0C : 0;
        if (ver === 4 && !skip) {
            if (ff & 0x01) {
                data = data.subarray(4);
            }
            if (ff & 0x02 || flags & 0x80) {
                data = unsync(data);
            }
        }
        if (!skip && data.length > 1) {
            if ((id === 'TIT2' || id === 'TT2') && !res.title) {
                res.title = id3Text(data[0], data.subarray(1));
            } else if ((id === 'TPE1' || id === 'TP1') && !res.artist) {
                res.artist = id3Text(data[0], data.subarray(1));
            }
        }
        p += fh + fs;
    }
    return res;
}

/* Tag ID3v2.3 con soli titolo e artista, testo in UTF-16 con BOM (codifica 1) */
function id3v23(title, artist) {
    var frames = [], total = 0;
    [['TIT2', title], ['TPE1', artist]].forEach(function (f) {
        /* il lettore del dispositivo (media.c) ignora i frame da 512 byte in su: al piu' 250 caratteri */
        var s = Array.from(clean(f[1])).slice(0, 250).join('');
        while (s.length > 250) {
            s = Array.from(s).slice(0, -1).join('');
        }
        if (!s) {
            return;
        }
        var fr = new Uint8Array(10 + 3 + s.length * 2 + 2);
        var n = fr.length - 10;
        for (var i = 0; i < 4; i++) {
            fr[i] = f[0].charCodeAt(i);
        }
        fr[4] = n >>> 24; fr[5] = n >> 16 & 255; fr[6] = n >> 8 & 255; fr[7] = n & 255;
        fr[10] = 1; fr[11] = 0xFF; fr[12] = 0xFE;
        for (var k = 0; k < s.length; k++) {
            var c = s.charCodeAt(k);
            fr[13 + 2 * k] = c & 255;
            fr[14 + 2 * k] = c >> 8;
        }
        frames.push(fr);
        total += fr.length;
    });
    var out = new Uint8Array(10 + total);
    out.set([0x49, 0x44, 0x33, 3, 0, 0, total >> 21 & 127, total >> 14 & 127, total >> 7 & 127, total & 127]);
    var o = 10;
    frames.forEach(function (fr) { out.set(fr, o); o += fr.length; });
    return out;
}

/* Fine dei dati audio: toglie ID3v1, APEv2 e Lyrics3v2 in coda */
function audioEnd(b) {
    var end = b.length;
    if (end >= 128 && latin1(b, end - 128, end - 125) === 'TAG') {
        end -= 128;
    }
    for (var guard = 0; guard < 4; guard++) {
        if (end >= 32 && latin1(b, end - 32, end - 24) === 'APETAGEX') {
            var sz = le32(b, end - 20), fl = le32(b, end - 12);
            end -= sz + (fl >= 0x80000000 ? 32 : 0);
        } else if (end >= 15 && latin1(b, end - 9, end) === 'LYRICS200') {
            var n = parseInt(latin1(b, end - 15, end - 9), 10);
            if (!(n > 0)) {
                break;
            }
            end -= n + 15;
        } else {
            break;
        }
    }
    return Math.max(0, end);
}

/* ------------------------------------------------------------------ frame MPEG audio */

var BR = {
    '1,1': [0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448],
    '1,2': [0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384],
    '1,3': [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320],
    '2,1': [0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256],
    '2,2': [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160]
};
BR['2,3'] = BR['2,2'];
var SR = { 1: [44100, 48000, 32000], 2: [22050, 24000, 16000], 25: [11025, 12000, 8000] };

function mp3Hdr(b, i) {
    if (i + 4 > b.length || b[i] !== 0xFF || (b[i + 1] & 0xE0) !== 0xE0) {
        return null;
    }
    var vb = b[i + 1] >> 3 & 3, lb = b[i + 1] >> 1 & 3, bri = b[i + 2] >> 4, sri = b[i + 2] >> 2 & 3;
    if (vb === 1 || lb === 0 || bri === 0 || bri === 15 || sri === 3) {
        return null;
    }
    var v = vb === 3 ? 1 : vb === 2 ? 2 : 25, layer = 4 - lb, pad = b[i + 2] >> 1 & 1;
    var kbps = BR[(v === 1 ? 1 : 2) + ',' + layer][bri], sr = SR[v][sri];
    var len = layer === 1 ? ((12000 * kbps / sr | 0) + pad) * 4 :
        ((layer === 3 && v !== 1 ? 72000 : 144000) * kbps / sr | 0) + pad;
    return { v: v, layer: layer, kbps: kbps, sr: sr, ch: b[i + 3] >> 6 === 3 ? 1 : 2, len: len,
             spf: layer === 1 ? 384 : layer === 3 && v !== 1 ? 576 : 1152 };
}

function sameStream(a, b) {
    return b && a.v === b.v && a.layer === b.layer && a.sr === b.sr;
}

/* Frame validi in [start, end): intervalli di byte, conteggio, bitrate, tag Xing/Info/VBRI */
function scanMp3(b, start, end) {
    function confirmed(i) {
        var h = mp3Hdr(b, i);
        if (!h || i + h.len > end) {
            return null;
        }
        var n = i + h.len;
        return n === end || (n + 4 <= end && sameStream(h, mp3Hdr(b, n))) ? h : null;
    }
    var p = start, h0 = null;
    for (var lim = Math.min(end, start + (1 << 20)); p + 4 <= lim; p++) {
        if ((h0 = confirmed(p))) {
            break;
        }
    }
    if (!h0) {
        return null;
    }
    var res = { ranges: [], frames: 0, minK: 1e9, maxK: 0, xing: '', h: h0, first: p };
    var side = h0.v === 1 ? (h0.ch === 1 ? 17 : 32) : (h0.ch === 1 ? 9 : 17);
    var tag = latin1(b, p + 4 + side, p + 8 + side);
    if (tag === 'Xing' || tag === 'Info') {
        res.xing = tag;
    } else if (latin1(b, p + 36, p + 40) === 'VBRI') {
        res.xing = 'VBRI';
    }
    var rs = p, isFirst = true;
    while (p + 4 <= end) {
        var h = mp3Hdr(b, p);
        if (h && sameStream(h, h0) && p + h.len <= end) {
            if (!(isFirst && res.xing)) {
                res.frames++;
                res.minK = Math.min(res.minK, h.kbps);
                res.maxK = Math.max(res.maxK, h.kbps);
            }
            isFirst = false;
            p += h.len;
            continue;
        }
        /* dati estranei in mezzo: si chiude l'intervallo e si cerca il prossimo frame confermato */
        if (p > rs) {
            res.ranges.push([rs, p]);
        }
        var q = p + 1;
        while (q + 4 <= end && !(confirmed(q) && sameStream(h0, mp3Hdr(b, q)))) {
            q++;
        }
        rs = p = q + 4 <= end ? q : end;
    }
    if (p > rs) {
        res.ranges.push([rs, Math.min(p, end)]);
    }
    res.duration = res.frames * h0.spf / h0.sr;
    res.passthrough = h0.v === 1 && h0.layer === 3 && [32000, 44100, 48000].indexOf(h0.sr) >= 0 &&
        res.xing !== 'Xing' && res.xing !== 'VBRI' && res.frames > 0 && res.minK === res.maxK && res.maxK <= 128;
    return res;
}

/* Frame di un flusso MP3 prodotto da LAME: [offset, lunghezza] */
function mp3Frames(d) {
    var out = [], p = 0;
    while (p + 4 <= d.length) {
        var h = mp3Hdr(d, p);
        if (!h) {
            p++;
            continue;
        }
        out.push([p, Math.min(h.len, d.length - p)]);
        p += h.len;
    }
    return out;
}

/* ------------------------------------------------------------------ tag Vorbis (FLAC, Ogg) */

function vorbisComments(b, p, end, res) {
    end = Math.min(end, b.length);
    if (p + 4 > end) {
        return res;
    }
    p += 4 + le32(b, p);
    if (p + 4 > end) {
        return res;
    }
    var n = le32(b, p);
    p += 4;
    for (var i = 0; i < n && p + 4 <= end; i++) {
        var l = le32(b, p);
        p += 4;
        if (p + l > end) {
            break;
        }
        var s = utf8(b.subarray(p, p + l));
        p += l;
        var k = s.indexOf('=');
        var key = s.slice(0, k).toUpperCase(), val = clean(s.slice(k + 1));
        if (k > 0 && val) {
            if (key === 'TITLE' && !res.title) {
                res.title = val;
            } else if (key === 'ARTIST' && !res.artist) {
                res.artist = val;
            } else if ((key === 'ALBUMARTIST' || key === 'ALBUM ARTIST') && !res.albumArtist) {
                res.albumArtist = val;
            }
        }
    }
    return res;
}

function flacTags(b) {
    var res = {}, p = 0;
    var id3 = parseId3v2(b, 0);
    if (id3) {
        p = id3.end;
    }
    if (latin1(b, p, p + 4) !== 'fLaC') {
        return res;
    }
    p += 4;
    while (p + 4 <= b.length) {
        var type = b[p] & 127, last = b[p] & 128, len = b[p + 1] << 16 | b[p + 2] << 8 | b[p + 3];
        if (type === 4) {
            return vorbisComments(b, p + 4, p + 4 + len, res);
        }
        p += 4 + len;
        if (last) {
            break;
        }
    }
    return res;
}

/* Secondo pacchetto del primo flusso logico (commenti Vorbis o OpusTags) */
function oggTags(b) {
    var p = 0, serial = -1, packets = 0, parts = [], size = 0;
    while (p + 27 <= b.length && latin1(b, p, p + 4) === 'OggS' && packets < 2) {
        var nseg = b[p + 26], ser = le32(b, p + 14), q = p + 27 + nseg;
        if (serial < 0) {
            serial = ser;
        }
        for (var i = 0; i < nseg; i++) {
            var l = b[p + 27 + i];
            if (ser === serial && packets < 2) {
                if (packets === 1) {
                    parts.push(b.subarray(q, Math.min(q + l, b.length)));
                    size += l;
                }
                if (l < 255) {
                    packets++;
                }
            }
            q += l;
        }
        p = q;
    }
    var pk = new Uint8Array(size), o = 0;
    parts.forEach(function (x) { pk.set(x, o); o += x.length; });
    var res = {};
    if (latin1(pk, 0, 7) === '\u0003vorbis') {
        vorbisComments(pk, 7, pk.length, res);
    } else if (latin1(pk, 0, 8) === 'OpusTags') {
        vorbisComments(pk, 8, pk.length, res);
    }
    return res;
}

/* ------------------------------------------------------------------ MP4/MOV e WebM/MKV: tracce e titolo */

function boxes(b, s, e, fn) {
    while (s + 8 <= e) {
        var size = be32(b, s), h = 8;
        if (size === 1) {
            size = be32(b, s + 8) * 4294967296 + be32(b, s + 12);
            h = 16;
        } else if (size === 0) {
            size = e - s;
        }
        if (size < h || s + size > e) {
            return;
        }
        if (fn(latin1(b, s + 4, s + 8), s + h, s + size) === false) {
            return;
        }
        s += size;
    }
}

function child(b, s, e, type) {
    var r = null;
    boxes(b, s, e, function (t, bs, be) {
        if (t === type) {
            r = [bs, be];
            return false;
        }
    });
    return r;
}

async function probeMp4(file) {
    var pos = 0, moov = null, res = { hasAudio: null, hasVideo: null, title: '', artist: '' };
    for (var guard = 0; guard < 4096 && pos + 8 <= file.size; guard++) {
        var h = await readBytes(file, pos, Math.min(file.size, pos + 16));
        var size = be32(h, 0), hdr = 8;
        if (size === 1) {
            size = be32(h, 8) * 4294967296 + be32(h, 12);
            hdr = 16;
        } else if (size === 0) {
            size = file.size - pos;
        }
        if (size < hdr) {
            break;
        }
        if (latin1(h, 4, 8) === 'moov') {
            if (size <= 64 << 20) {
                moov = await readBytes(file, pos + hdr, pos + size);
            }
            break;
        }
        pos += size;
    }
    if (!moov) {
        return res;
    }
    res.hasAudio = res.hasVideo = false;
    boxes(moov, 0, moov.length, function (t, s, e) {
        if (t === 'trak') {
            var md = child(moov, s, e, 'mdia'), hd = md && child(moov, md[0], md[1], 'hdlr');
            var ht = hd ? latin1(moov, hd[0] + 8, hd[0] + 12) : '';
            if (ht === 'soun') {
                res.hasAudio = true;
            } else if (ht === 'vide') {
                res.hasVideo = true;
            }
        } else if (t === 'udta' || t === 'meta') {
            var u = t === 'udta' ? child(moov, s, e, 'meta') : [s, e];
            if (!u) {
                return;
            }
            var ms = u[0] + (be32(moov, u[0]) === 0 ? 4 : 0);     /* meta e' un full box in MP4, non in QuickTime */
            var il = child(moov, ms, u[1], 'ilst');
            [['©nam', 'title'], ['©ART', 'artist']].forEach(function (k) {
                var it = il && child(moov, il[0], il[1], k[0]), d = it && child(moov, it[0], it[1], 'data');
                if (d && d[1] - d[0] > 8 && !res[k[1]]) {
                    res[k[1]] = clean(utf8(moov.subarray(d[0] + 8, d[1])));
                }
            });
        }
    });
    return res;
}

/* EBML: tipo delle tracce (1 video, 2 audio) e titolo del segmento */
function probeEbml(b) {
    var res = { hasAudio: false, hasVideo: false, title: '' };
    function vint(p, keep) {
        var x = b[p], len = 1, mask = 0x80;
        while (len <= 8 && !(x & mask)) {
            mask >>= 1;
            len++;
        }
        if (len > 8 || p + len > b.length) {
            return null;
        }
        var v = keep ? x : x & (mask - 1), ones = (x & (mask - 1)) === mask - 1;
        for (var i = 1; i < len; i++) {
            v = v * 256 + b[p + i];
            ones = ones && b[p + i] === 255;
        }
        return { v: v, len: len, unknown: !keep && ones };
    }
    var seen = false;
    function walk(p, end, depth) {
        while (p < end && p < b.length) {
            var id = vint(p, true);
            if (!id) {
                return;
            }
            var sz = vint(p + id.len, false);
            if (!sz) {
                return;
            }
            var s = p + id.len + sz.len, e = sz.unknown ? end : s + sz.v;
            switch (id.v) {
            case 0x18538067:                /* Segment */
            case 0x1654AE6B:                /* Tracks */
            case 0x1549A966:                /* Info */
            case 0xAE:                      /* TrackEntry */
                if (id.v === 0x1654AE6B) {
                    seen = true;
                }
                walk(s, e, depth + 1);
                break;
            case 0x83:                      /* TrackType */
                if (b[s] === 1) {
                    res.hasVideo = true;
                } else if (b[s] === 2) {
                    res.hasAudio = true;
                }
                break;
            case 0x7BA9:                    /* Title */
                res.title = clean(utf8(b.subarray(s, Math.min(e, b.length))));
                break;
            case 0x1F43B675:                /* Cluster: le tracce sono gia' passate */
                return;
            }
            if (sz.unknown && id.v !== 0x18538067) {
                return;
            }
            p = e;
        }
    }
    walk(0, b.length, 0);
    if (!seen) {
        res.hasAudio = res.hasVideo = null;
    }
    return res;
}

async function probeMedia(file) {
    var head = await readBytes(file, 0, Math.min(file.size, 1 << 20));
    var kind = sniff(head), r = { container: kind, title: '', artist: '', hasAudio: null, hasVideo: null };
    if (kind === 'mp4') {
        Object.assign(r, await probeMp4(file));
    } else if (kind === 'webm') {
        Object.assign(r, probeEbml(head));
    } else if (kind === 'ogg') {
        Object.assign(r, oggTags(head));
    } else if (kind === 'flac') {
        Object.assign(r, flacTags(head));
    } else if (kind === 'mp3') {
        var t = parseId3v2(head, 0);
        if (t) {
            r.title = t.title;
            r.artist = t.artist;
        }
    }
    return r;
}

/* ------------------------------------------------------------------ audio: decodifica e MP3 */

var OAC = G.OfflineAudioContext || G.webkitOfflineAudioContext;

function decodeAudio(buf) {
    if (!OAC) {
        return Promise.reject(fail('unsupported', 'This browser cannot decode audio'));
    }
    var ctx = new OAC(1, 44100, 44100);     /* decodeAudioData ricampiona gia' alla frequenza del contesto */
    return new Promise(function (res, rej) {
        var bad = function (e) { rej(fail('unsupported', 'This browser cannot decode this audio' + (e && e.message ? ' (' + e.message + ')' : ''))); };
        try {
            var p = ctx.decodeAudioData(buf, res, bad);
            if (p && p.then) {
                p.then(res, bad);
            }
        } catch (e) {
            bad(e);
        }
    });
}

/* Ricampionamento e/o riduzione dei canali con un OfflineAudioContext */
function render(ab, rate, channels) {
    var len = Math.max(1, Math.ceil(ab.length * rate / ab.sampleRate));
    var ctx = new OAC(channels, len, rate);
    var src = ctx.createBufferSource();
    src.buffer = ab;
    src.connect(ctx.destination);
    src.start(0);
    return new Promise(function (res, rej) {
        ctx.oncomplete = function (e) { res(e.renderedBuffer); };
        var p = ctx.startRendering();
        if (p && p.then) {
            p.then(res, rej);
        }
    });
}

function toInt16(f) {
    var n = f.length, o = new Int16Array(n);
    for (var i = 0; i < n; i++) {
        var s = f[i];
        o[i] = s <= -1 ? -32768 : s >= 1 ? 32767 : s < 0 ? s * 32768 : s * 32767;
    }
    return o;
}

/* lamejs in un worker: pcm = [Int16Array] (mono) o [L, R]; -> Uint8Array con i frame MP3 */
function encodeMp3(pcm, kbps, onProgress, signal) {
    return new Promise(function (resolve, reject) {
        var w;
        try {
            w = new Worker(BASE + 'mp3-worker.js');
        } catch (e) {
            reject(fail('failed', 'Cannot start the MP3 encoder'));
            return;
        }
        var done = false;
        var end = function () {
            done = true;
            w.terminate();
            if (signal) {
                signal.removeEventListener('abort', stop);
            }
        };
        var stop = function () {
            if (!done) {
                end();
                reject(fail('canceled', 'Canceled'));
            }
        };
        if (signal) {
            if (signal.aborted) {
                stop();
                return;
            }
            signal.addEventListener('abort', stop);
        }
        w.onmessage = function (e) {
            var m = e.data;
            if (done) {
                return;
            }
            if (m.progress != null) {
                if (onProgress) {
                    onProgress(m.progress);
                }
            } else if (m.error) {
                end();
                reject(fail('failed', 'MP3 encoding failed: ' + m.error));
            } else if (m.data) {
                end();
                resolve(m.data);
            }
        };
        w.onerror = function (e) {
            if (e.preventDefault) {
                e.preventDefault();
            }
            if (!done) {
                end();
                reject(fail('failed', 'MP3 encoder error: ' + (e.message || 'cannot load vendor/lame.min.js')));
            }
        };
        w.postMessage({ pcm: pcm, rate: 44100, kbps: kbps }, pcm.map(function (a) { return a.buffer; }));
    });
}

/* ------------------------------------------------------------------ musica */

async function convertMusic(file, opts) {
    opts = opts || {};
    var signal = opts.signal;
    var prog = function (f, label) {
        if (opts.onProgress) {
            opts.onProgress({ frac: f, label: label });
        }
    };
    prog(0, 'Reading');
    var probe = await probeMedia(file), kind = probe.container;
    var tags = { title: probe.title, artist: probe.artist }, note = '', buf;
    checkAbort(signal);
    if (kind === 'mp3') {
        var b = await readBytes(file);
        var p = 0, t;
        while ((t = parseId3v2(b, p))) {
            tags.title = tags.title || t.title;
            tags.artist = tags.artist || t.artist;
            p = t.end;
        }
        var tail = b.subarray(Math.max(0, b.length - 128));
        if ((!tags.title || !tags.artist) && latin1(tail, 0, 3) === 'TAG' && tail.length === 128) {
            tags.title = tags.title || clean(latin1(tail, 3, 33).replace(/\u0000.*$/, ''));
            tags.artist = tags.artist || clean(latin1(tail, 33, 63).replace(/\u0000.*$/, ''));
        }
        var s = scanMp3(b, p, audioEnd(b));
        if (s && s.passthrough) {
            prog(1, 'Ready');
            return finishMusic(file, tags, {
                audio: new Blob(s.ranges.map(function (r) { return b.subarray(r[0], r[1]); })),
                passthrough: true, duration: s.duration, kbps: s.maxK,
                note: 'MP3 ' + s.maxK + ' kbit/s: copied without re-encoding'
            });
        }
        if (s) {
            note = s.h.v !== 1 || s.h.layer !== 3 ? 'MPEG-' + (s.h.v === 25 ? '2.5' : s.h.v) + ' Layer ' + s.h.layer :
                s.xing === 'Xing' || s.xing === 'VBRI' || s.minK !== s.maxK ? 'VBR MP3' :
                s.maxK > 128 ? s.maxK + ' kbit/s MP3' : s.h.sr / 1000 + ' kHz MP3';
            note += ': re-encoded to 128 kbit/s';
        }
        buf = b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength);
    } else {
        buf = (await readBytes(file)).buffer;
    }
    checkAbort(signal);
    prog(0.03, 'Decoding');
    var ab = await decodeAudio(buf);
    checkAbort(signal);
    if (!ab.length) {
        throw fail('unsupported', 'No audio found in this file');
    }
    if (ab.sampleRate !== 44100 || ab.numberOfChannels > 2) {
        ab = await render(ab, 44100, Math.min(2, ab.numberOfChannels));
    }
    checkAbort(signal);
    var pcm = [toInt16(ab.getChannelData(0))];
    if (ab.numberOfChannels > 1) {
        pcm.push(toInt16(ab.getChannelData(1)));
    }
    prog(0.12, 'Encoding');
    var data = await encodeMp3(pcm, 128, function (f) { prog(0.12 + 0.88 * f, 'Encoding'); }, signal);
    return finishMusic(file, tags, {
        audio: new Blob([data]), passthrough: false, duration: ab.duration, kbps: 128,
        note: note || 'Encoded to MP3 128 kbit/s' + (pcm.length === 1 ? ' mono' : '')
    });
}

function finishMusic(file, tags, r) {
    var fn = nameTags(file.name);
    r.kind = 'music';
    r.title = tags.title || fn.title;
    r.artist = tags.artist || tags.albumArtist || fn.artist;
    return r;
}

function buildMusic(r, title, artist) {
    return new Blob([id3v23(title, artist), r.audio], { type: 'audio/mpeg' });
}

/* ------------------------------------------------------------------ foto */

/* 2x1 px con EXIF orientamento 6: se il browser lo applica, l'immagine diventa 1x2 */
var ORIENT_TEST = '/9j/4QAiRXhpZgAATU0AKgAAAAgAAQESAAMAAAABAAYAAAAAAAD/2wBDAAgUFBcUFxsbGxsbGyAeICEhISAgICAhISEkJCQqKiokJCQhISQkKCgqKi4vLisrKisvLzIyMjw8OTlGRkhWVmf/xAGiAAABBQEBAQEBAQAAAAAAAAAAAQIDBAUGBwgJCgsBAAMBAQEBAQEBAQEAAAAAAAABAgMEBQYHCAkKCxAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6EQACAQIEBAMEBwUEBAABAncAAQIDEQQFITEGEkFRB2FxEyIygQgUQpGhscEJIzNS8BVictEKFiQ04SXxFxgZGiYnKCkqNTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqCg4SFhoeIiYqSk5SVlpeYmZqio6Slpqeoqaqys7S1tre4ubrCw8TFxsfIycrS09TV1tfY2dri4+Tl5ufo6ery8/T19vf4+fr/wAARCAABAAIDASIAAhEAAxEA/9oADAMBAAIRAxEAPwDi6KKK+TP38//Z';
var orientSupport = null;

function loadImg(blob) {
    return new Promise(function (res, rej) {
        var url = URL.createObjectURL(blob), img = new Image();
        img.onload = function () {
            URL.revokeObjectURL(url);
            res(img);
        };
        img.onerror = function () {
            URL.revokeObjectURL(url);
            rej(fail('unsupported', 'Cannot read this image'));
        };
        img.src = url;
    });
}

function getOrientSupport() {
    if (!orientSupport) {
        orientSupport = (async function () {
            var bin = atob(ORIENT_TEST), a = new Uint8Array(bin.length);
            for (var i = 0; i < bin.length; i++) {
                a[i] = bin.charCodeAt(i);
            }
            var blob = new Blob([a], { type: 'image/jpeg' }), r = { cib: false, img: true };
            try {
                var bmp = await createImageBitmap(blob, { imageOrientation: 'from-image' });
                r.cib = bmp.width === 1 && bmp.height === 2;
                if (bmp.close) {
                    bmp.close();
                }
            } catch (e) {
                r.cib = false;
            }
            try {
                var img = await loadImg(blob);
                r.img = img.naturalWidth === 1 && img.naturalHeight === 2;
            } catch (e) {
                r.img = true;
            }
            return r;
        })();
    }
    return orientSupport;
}

/* Orientamento EXIF (1-8) di un JPEG */
function jpegOrientation(b) {
    if (b[0] !== 0xFF || b[1] !== 0xD8) {
        return 1;
    }
    var p = 2;
    while (p + 4 <= b.length && b[p] === 0xFF) {
        var m = b[p + 1];
        if (m === 0xFF) {
            p++;
            continue;
        }
        if (m === 0xDA || m === 0xD9) {
            break;
        }
        var len = b[p + 2] << 8 | b[p + 3];
        if (m === 0xE1 && latin1(b, p + 4, p + 10) === 'Exif\u0000\u0000') {
            var t = p + 10, le = b[t] === 0x49;
            var r16 = function (i) { return le ? b[i] | b[i + 1] << 8 : b[i] << 8 | b[i + 1]; };
            var ifd = t + (le ? le32(b, t + 4) : be32(b, t + 4)), n = r16(ifd);
            for (var i = 0; i < n && ifd + 14 + i * 12 <= b.length; i++) {
                var e = ifd + 2 + i * 12;
                if (r16(e) === 0x0112) {
                    var v = r16(e + 8);
                    return v >= 1 && v <= 8 ? v : 1;
                }
            }
            return 1;
        }
        p += 2 + len;
    }
    return 1;
}

/* Trasformazione per disegnare l'immagine grezza gia' orientata in un canvas w x h */
function orientTransform(ctx, o, w, h) {
    var T = { 2: [-1, 0, 0, 1, w, 0], 3: [-1, 0, 0, -1, w, h], 4: [1, 0, 0, -1, 0, h], 5: [0, 1, 1, 0, 0, 0],
              6: [0, 1, -1, 0, w, 0], 7: [0, -1, -1, 0, w, h], 8: [0, -1, 1, 0, 0, h] }[o];
    if (T) {
        ctx.setTransform(T[0], T[1], T[2], T[3], T[4], T[5]);
    }
}

/* Riduzione a passi di 2 (qualita' migliore di un solo drawImage, anche su Safari) */
function drawDown(src, rw, rh, orient, dw, dh) {
    var swap = orient >= 5, ow = swap ? rh : rw, oh = swap ? rw : rh;
    var sizes = [[dw, dh]], w = dw, h = dh;
    while (w * 2 < ow && h * 2 < oh && w * 2 <= 2048 && h * 2 <= 2048) {
        w *= 2;
        h *= 2;
        sizes.unshift([w, h]);
    }
    var cur = null;
    sizes.forEach(function (sz, k) {
        var c = makeCanvas(sz[0], sz[1]), ctx = c.getContext('2d');
        ctx.imageSmoothingEnabled = true;
        ctx.imageSmoothingQuality = 'high';
        if (k === 0) {
            ctx.fillStyle = '#000';
            ctx.fillRect(0, 0, sz[0], sz[1]);
            orientTransform(ctx, orient, sz[0], sz[1]);
            ctx.drawImage(src, 0, 0, swap ? sz[1] : sz[0], swap ? sz[0] : sz[1]);
        } else {
            ctx.drawImage(cur, 0, 0, sz[0], sz[1]);
        }
        cur = c;
    });
    return cur;
}

function pad2(n) {
    return (n < 10 ? '0' : '') + n;
}

function photoName(file) {
    var base = clean(splitExt(file.name).base);
    if (!base || /^(image|photo|img|picture)$/i.test(base)) {
        var d = new Date(file.lastModified || Date.now());
        base = 'Photo ' + d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) + ' ' +
            pad2(d.getHours()) + '.' + pad2(d.getMinutes()) + '.' + pad2(d.getSeconds());
    }
    return base;
}

/* Lato lungo dentro lo schermo: 320x172 orizzontale, 172x320 verticale, 172x172 quadrata; mai ingrandire */
function photoSize(w, h) {
    var box = w > h ? [320, 172] : w < h ? [172, 320] : [172, 172];
    var s = Math.min(1, box[0] / w, box[1] / h);
    return [Math.max(1, Math.min(box[0], Math.round(w * s))), Math.max(1, Math.min(box[1], Math.round(h * s)))];
}

async function convertPhoto(file, opts) {
    opts = opts || {};
    var head = await readBytes(file, 0, Math.min(file.size, 256 * 1024));
    var exif = jpegOrientation(head), sup = await getOrientSupport();
    var src = null, rw = 0, rh = 0, orient = 1;
    if (G.createImageBitmap && !/\.hei[cf]$/i.test(file.name)) {
        try {
            src = await createImageBitmap(file, { imageOrientation: 'from-image' });
            rw = src.width;
            rh = src.height;
            orient = sup.cib ? 1 : exif;
        } catch (e) {
            src = null;
        }
    }
    if (!src) {
        try {
            src = await loadImg(file);
        } catch (e) {
            throw fail('unsupported', /\.hei[cf]$/i.test(file.name) || /hei[cf]/.test(file.type) ?
                'HEIC photos can be converted only in Safari' : 'This image format is not supported by the browser');
        }
        rw = src.naturalWidth;
        rh = src.naturalHeight;
        orient = sup.img ? 1 : exif;
    }
    checkAbort(opts.signal);
    if (!rw || !rh) {
        throw fail('unsupported', 'Empty image');
    }
    var swap = orient >= 5, d = photoSize(swap ? rh : rw, swap ? rw : rh);
    var canvas = drawDown(src, rw, rh, orient, d[0], d[1]);
    if (src.close) {
        src.close();
    }
    var blob = await toJpeg(canvas, 0.85);
    return { kind: 'photos', blob: blob, width: d[0], height: d[1], name: photoName(file),
             srcWidth: swap ? rh : rw, srcHeight: swap ? rw : rh, orientation: exif };
}

/* ------------------------------------------------------------------ video: fotogrammi */

function once(el, ev, ms) {
    return new Promise(function (res, rej) {
        var t = ms ? setTimeout(function () { off(); rej(fail('failed', 'Timed out waiting for the video (' + ev + ')')); }, ms) : 0;
        var on = function () { off(); res(); };
        var err = function () { off(); rej(fail('unsupported', 'This browser cannot play this video')); };
        var off = function () {
            clearTimeout(t);
            el.removeEventListener(ev, on);
            el.removeEventListener('error', err);
        };
        el.addEventListener(ev, on);
        el.addEventListener('error', err);
    });
}

async function openVideo(file) {
    var v = document.createElement('video');
    v.muted = true;
    v.defaultMuted = true;
    v.playsInline = true;
    v.setAttribute('playsinline', '');
    v.setAttribute('muted', '');
    v.preload = 'auto';
    /* nel documento e visibile (quasi): Safari non decodifica i video staccati o nascosti */
    v.style.cssText = 'position:fixed;left:0;bottom:0;width:4px;height:4px;opacity:0.01;pointer-events:none;z-index:-1';
    document.body.appendChild(v);
    var url = URL.createObjectURL(file);
    var close = function () {
        v.pause();
        v.removeAttribute('src');
        v.load();
        v.remove();
        URL.revokeObjectURL(url);
    };
    try {
        var ready = once(v, 'loadeddata', 30000);
        v.src = url;
        await ready;
        if (!v.videoWidth || !v.videoHeight) {
            throw fail('unsupported', 'No video track in this file');
        }
        if (!isFinite(v.duration)) {        /* WebM senza durata: si cerca la fine */
            var s = once(v, 'seeked', 30000);
            v.currentTime = 1e7;
            await s;
            s = once(v, 'seeked', 30000);
            v.currentTime = 0;
            await s;
        }
        if (!(v.duration > 0) || !isFinite(v.duration)) {
            throw fail('unsupported', 'Cannot read the video duration');
        }
        return { video: v, duration: v.duration, close: close };
    } catch (e) {
        close();
        if (e.code === 'unsupported' && /\.(mkv|avi|wmv|flv)$/i.test(file.name)) {
            e.message = 'This browser cannot play ' + splitExt(file.name).ext.slice(1).toUpperCase() + ' videos';
        }
        throw e;
    }
}

/* Frequenza dello schermo (callback al secondo che il browser puo' dare); 60 se non si misura */
function refreshRate() {
    return new Promise(function (res) {
        var n = 0, t0 = 0, done = false;
        var end = function (v) {
            if (!done) {
                done = true;
                res(v > 20 && v < 500 ? v : 60);
            }
        };
        var f = function (t) {
            if (!n) {
                t0 = t;
            }
            if (++n > 15) {
                end(1000 * 15 / (t - t0));
            } else {
                requestAnimationFrame(f);
            }
        };
        requestAnimationFrame(f);
        setTimeout(function () { end(60); }, 1500);
    });
}

/*
 * Un fotogramma JPEG 320x176 per ogni tick i/30 s: l'ultimo fotogramma della sorgente con
 * mediaTime <= tick. Con requestVideoFrameCallback il video scorre (fino a 2x) e ogni
 * fotogramma resta nel canvas finche' non arriva il successivo: allora si sa per quanti tick
 * vale e si codifica una volta sola (toBlob fotografa il canvas al momento della chiamata).
 * Senza rVFC: un seek per tick.
 */
function extractFrames(vid, N, opts) {
    var v = vid.video, signal = opts.signal;
    var canvas = makeCanvas(VW, VH), ctx = canvas.getContext('2d', { alpha: false });
    var sw = v.videoWidth, sh = v.videoHeight, sc = Math.max(VW / sw, VH / sh);
    var cw = VW / sc, ch = VH / sc, sx = (sw - cw) / 2, sy = (sh - ch) / 2;
    var mid = sc < 0.5 ? makeCanvas(VW * 2, VH * 2) : null, mctx = mid && mid.getContext('2d', { alpha: false });
    [ctx, mctx].forEach(function (c) {
        if (c) {
            c.imageSmoothingEnabled = true;
            c.imageSmoothingQuality = 'high';
        }
    });
    var draw = function () {
        if (mid) {
            mctx.drawImage(v, sx, sy, cw, ch, 0, 0, VW * 2, VH * 2);
            ctx.drawImage(mid, 0, 0, VW, VH);
        } else {
            ctx.drawImage(v, sx, sy, cw, ch, 0, 0, VW, VH);
        }
        if (opts.onDraw) {
            opts.onDraw(canvas);
        }
    };
    var frames = new Array(N), emitted = 0, done = 0, pending = 0, err = null, q = 0.75, avg = 12000, bytes = 0;
    var waiters = [];
    var stats = { mode: '', rate: 0, stale: 0, encoded: 0, minQ: q, staleAt: [], rateAt: [] };
    var progress = function () {
        if (opts.onProgress) {
            opts.onProgress(done / N, done);
        }
    };
    var repairs = [];           /* tick il cui fotogramma giusto puo' essere stato saltato: si rifanno coi seek */
    var emit = function (count, at) {
        var first = at != null ? at : emitted;
        if (at == null) {
            emitted += count;
        }
        pending++;
        stats.encoded++;
        toJpeg(canvas, q).then(function (blob) {
            for (var i = first; i < first + count; i++) {
                if (frames[i]) {
                    bytes -= frames[i].size;
                    done--;
                }
                frames[i] = blob;
            }
            bytes += blob.size * count;
            done += count;
            /* qualita' adattiva: 8-16 KB a fotogramma, attorno a 0.75 */
            avg = avg * 0.9 + blob.size * 0.1;
            if (avg > 16000 && q > 0.45) {
                q = Math.round((q - 0.03) * 100) / 100;
            } else if (avg < 9000 && q < 0.75) {
                q = Math.round((q + 0.01) * 100) / 100;
            }
            stats.minQ = Math.min(stats.minQ, q);
            if (bytes > 1.9e9) {
                err = err || fail('toolarge', 'The converted video would be larger than 2 GB');
            }
        }, function (e) {
            err = err || e;
        }).then(function () {
            pending--;
            progress();
            waiters.splice(0).forEach(function (f) { f(); });
        });
    };
    var drain = function (max) {
        return new Promise(function (res) {
            var check = function () {
                if (pending <= max) {
                    res();
                } else {
                    waiters.push(check);
                }
            };
            check();
        });
    };

    var droppedFrames = function () {
        var q = v.getVideoPlaybackQuality ? v.getVideoPlaybackQuality() : null;
        return q ? q.droppedVideoFrames : v.webkitDroppedFrameCount || 0;
    };
    var hz = 60;

    var seekMode = async function () {
        stats.mode = stats.mode ? stats.mode + '+seek' : 'seek';
        v.pause();
        for (var i = emitted; i < N; i++) {
            checkAbort(signal);
            if (err) {
                throw err;
            }
            await seekTo(i);
            draw();
            emit(1);
            await drain(4);
        }
    };

    var playMode = function () {
        return new Promise(function (resolve, reject) {
            var EPS = 0.004, have = false, tPrev = 0, frameDur = Infinity, finished = false;
            /* si parte a 1x per misurare la sorgente; poi la velocita' massima e' quella che non chiede
               piu' callback di quanti ne dia lo schermo (60 fps -> 1x, 30 fps -> 1.5x, <= 25 fps -> 2x) */
            var limit = Math.min(2, opts.maxRate || 2), maxRate = 1, rate = 1, pausedBy = '', lastCb = Date.now();
            var win = 0, winStale = 0, clean = 0, cleanNeed = 2, fails = 0, deltas = 0, dropped = droppedFrames();
            stats.mode = 'rvfc';
            stats.rate = rate;
            var cleanup = function () {
                finished = true;
                clearInterval(watch);
                v.removeEventListener('ended', onEnded);
                document.removeEventListener('visibilitychange', onVis);
                if (signal) {
                    signal.removeEventListener('abort', onAbort);
                }
                v.pause();
            };
            var finish = function (fallback) {
                if (finished) {
                    return;
                }
                cleanup();
                if (!fallback && have && emitted < N) {
                    emit(N - emitted);
                }
                resolve(!!fallback);
            };
            var play = function () {
                var p = v.play();
                if (p && p.catch) {
                    p.catch(function () {
                        if (!finished && !have) {
                            finish(true);       /* riproduzione negata: si passa ai seek */
                        }
                    });
                }
            };
            var onFrame = function (now, meta) {
                if (finished) {
                    return;
                }
                lastCb = Date.now();
                var t = meta.mediaTime;
                if (have) {
                    if (t > tPrev) {
                        frameDur = Math.min(frameDur, t - tPrev);
                        if (++deltas === 8) {
                            maxRate = Math.max(1, Math.min(limit, Math.floor(2 * 0.9 * hz * frameDur) / 2));
                            stats.maxRate = maxRate;
                            stats.hz = Math.round(hz);
                        }
                    }
                    var c = 0, stale = 0;
                    while (emitted + c < N && (emitted + c) / FPS < t - EPS) {
                        /* tick oltre il fotogramma successivo atteso: quello giusto non e' arrivato */
                        if ((emitted + c) / FPS >= tPrev + frameDur - EPS) {
                            repairs.push(emitted + c);
                        }
                        /* tick oltre il fotogramma successivo atteso e vecchio di un intero
                           fotogramma d'uscita: un fotogramma e' andato perso (doppione) */
                        if ((emitted + c) / FPS >= tPrev + Math.max(frameDur, 1 / FPS) - EPS) {
                            stale++;
                            if (stats.staleAt.length < 40) {
                                stats.staleAt.push(emitted + c);
                            }
                        }
                        c++;
                    }
                    if (c) {
                        emit(c);
                        win += c;
                        winStale += stale;
                        stats.stale += stale;
                    }
                    /* velocita' adattiva: su dopo un tratto pulito, giu' (per sempre) se si perdono fotogrammi */
                    if (win >= FPS) {
                        var dr = droppedFrames();
                        if (dr - dropped > 1) {
                            winStale += dr - dropped;       /* fotogrammi scartati dal browser */
                        }
                        dropped = dr;
                        if (winStale >= 2 && rate > 1) {
                            rate = rate > 1.5 ? 1.5 : 1;
                            fails++;
                            cleanNeed = Infinity;           /* un solo tentativo: ogni fallimento costa doppioni */
                            clean = 0;
                        } else if (!winStale && rate < maxRate && ++clean >= (fails ? cleanNeed : 1)) {
                            rate = Math.min(maxRate, rate + 0.5);
                            clean = 0;
                        }
                        if (v.playbackRate !== rate) {
                            v.playbackRate = rate;
                            stats.rate = rate;
                            stats.rateAt.push(emitted + ':' + rate);
                        }
                        win = winStale = 0;
                    }
                }
                if (err) {
                    cleanup();
                    reject(err);
                    return;
                }
                draw();
                have = true;
                tPrev = t;
                if (emitted >= N) {
                    finish(false);
                    return;
                }
                if (pending >= 6 && !v.paused) {
                    pausedBy = 'encode';
                    v.pause();
                    drain(2).then(function () {
                        if (!finished && pausedBy === 'encode') {
                            pausedBy = '';
                            lastCb = Date.now();
                            play();
                        }
                    });
                }
                v.requestVideoFrameCallback(onFrame);
            };
            var onEnded = function () {
                setTimeout(function () { finish(false); }, 150);   /* un ultimo rVFC puo' arrivare dopo 'ended' */
            };
            var onVis = function () {
                if (document.hidden && !v.paused) {
                    pausedBy = 'hidden';
                    v.pause();
                } else if (!document.hidden && pausedBy === 'hidden') {
                    pausedBy = '';
                    lastCb = Date.now();
                    play();
                }
            };
            var onAbort = function () {
                cleanup();
                reject(fail('canceled', 'Canceled'));
            };
            /* niente fotogrammi per 6 s mentre il video dovrebbe scorrere: si continua coi seek */
            var watch = setInterval(function () {
                if (!finished && !pausedBy && !document.hidden && Date.now() - lastCb > 6000) {
                    finish(true);
                }
            }, 1000);
            v.addEventListener('ended', onEnded);
            document.addEventListener('visibilitychange', onVis);
            if (signal) {
                signal.addEventListener('abort', onAbort);
            }
            v.playbackRate = rate;
            v.requestVideoFrameCallback(onFrame);
            v.currentTime = 0;
            play();
        });
    };

    var seekTo = async function (i) {
        var t = Math.min(i / FPS + 0.001, Math.max(0, vid.duration - 0.001));
        if (Math.abs(v.currentTime - t) > 1e-6) {
            var s = once(v, 'seeked', 20000);
            v.currentTime = t;
            await s;
        }
        if (v.readyState < 2) {
            await once(v, 'loadeddata', 20000);
        }
    };

    return (async function () {
        var useRvfc = !opts.forceSeek && 'requestVideoFrameCallback' in HTMLVideoElement.prototype;
        if (useRvfc) {
            hz = await refreshRate();
        }
        if (useRvfc && await playMode() === true) {
            repairs = repairs.filter(function (i) { return i < emitted; });
            await seekMode();
        } else if (!useRvfc) {
            await seekMode();
        }
        stats.repaired = repairs.length;
        await drain(0);         /* la riparazione non deve essere sovrascritta da una codifica ancora in corso */
        for (var r = 0; r < repairs.length; r++) {
            checkAbort(signal);
            await seekTo(repairs[r]);
            draw();
            emit(1, repairs[r]);
            await drain(4);
        }
        await drain(0);
        if (err) {
            throw err;
        }
        for (var i = 0; i < N; i++) {
            if (!frames[i]) {
                throw fail('failed', 'Frame ' + i + ' missing');
            }
        }
        stats.bytes = bytes;
        return { frames: frames, stats: stats };
    })();
}

/* Audio del video: mono 44100 Hz lungo esattamente quanto il video, MP3 64 kbit/s */
async function videoAudio(file, seconds, signal, onProgress) {
    if (file.size > 1.5e9) {
        throw fail('toolarge', 'file too large to decode its audio');
    }
    var buf = (await readBytes(file)).buffer;
    checkAbort(signal);
    var ab = await decodeAudio(buf);
    buf = null;
    checkAbort(signal);
    if (ab.sampleRate !== 44100 || ab.numberOfChannels > 2) {
        ab = await render(ab, 44100, 1);
    }
    var n = Math.round(seconds * 44100), mono = new Float32Array(n);
    var L = ab.getChannelData(0), R = ab.numberOfChannels > 1 ? ab.getChannelData(1) : null, m = Math.min(n, L.length);
    if (R) {
        for (var i = 0; i < m; i++) {
            mono[i] = (L[i] + R[i]) * 0.5;
        }
    } else {
        mono.set(L.subarray(0, m));
    }
    ab = L = R = null;
    var data = await encodeMp3([toInt16(mono)], 64, onProgress, signal);
    return { data: data, frames: mp3Frames(data) };
}

async function convertVideo(file, opts) {
    opts = opts || {};
    var signal = opts.signal, t0 = Date.now();
    var probe = await probeMedia(file);
    checkAbort(signal);
    if (probe.hasVideo === false) {
        throw fail('unsupported', 'No video track in this file');
    }
    var vid = await openVideo(file);
    try {
        checkAbort(signal);
        var N = Math.max(1, Math.round(vid.duration * FPS));
        if (N > FPS * 3600 * 2) {
            throw fail('toolarge', 'Video too long (2 hours at most)');
        }
        var vf = 0, af = probe.hasAudio === false ? 1 : 0, nDone = 0;
        var report = function () {
            if (opts.onProgress) {
                opts.onProgress({ frac: 0.85 * vf + 0.15 * af, frames: nDone, total: N, audio: af });
            }
        };
        var local = new AbortController();
        var abortLocal = function () { local.abort(); };
        if (signal) {
            signal.addEventListener('abort', abortLocal);
        }
        var audioP = probe.hasAudio === false ? Promise.resolve(null) :
            videoAudio(file, N / FPS, local.signal, function (f) { af = f; report(); }).then(function (a) {
                af = 1;
                report();
                return a;
            }, function (e) {
                af = 1;
                return e.code === 'canceled' ? null : { error: e };
            });
        var fr;
        try {
            fr = await extractFrames(vid, N, {
                signal: signal, forceSeek: opts.forceSeek, maxRate: opts.maxRate, onDraw: opts.onDraw,
                onProgress: function (f, n) { vf = f; nDone = n; report(); }
            });
        } catch (e) {
            local.abort();
            await audioP;
            throw e;
        } finally {
            if (signal) {
                signal.removeEventListener('abort', abortLocal);
            }
        }
        var audio = await audioP, note = '';
        checkAbort(signal);
        if (probe.hasAudio === false) {
            note = 'No audio track';
        } else if (!audio || audio.error) {
            note = probe.hasAudio ? 'The browser could not decode the audio: video only' : 'No audio found (or not decodable): video only';
            audio = null;
        }
        return {
            kind: 'videos', frames: fr.frames, audio: audio, duration: N / FPS, title: probe.title,
            width: vid.video.videoWidth, height: vid.video.videoHeight, note: note,
            stats: Object.assign(fr.stats, { ms: Date.now() - t0, srcDuration: vid.duration })
        };
    } finally {
        vid.close();
    }
}

/* ------------------------------------------------------------------ MP4 */

function u16(n) { return [n >> 8 & 255, n & 255]; }
function u24(n) { return [n >> 16 & 255, n >> 8 & 255, n & 255]; }
function u32(n) { return [n >>> 24 & 255, n >>> 16 & 255, n >>> 8 & 255, n & 255]; }
function fourcc(s) { return [s.charCodeAt(0) & 255, s.charCodeAt(1) & 255, s.charCodeAt(2) & 255, s.charCodeAt(3) & 255]; }
function zeros(n) { return new Uint8Array(n); }

function u32s(list) {
    var b = new Uint8Array(list.length * 4), dv = new DataView(b.buffer);
    for (var i = 0; i < list.length; i++) {
        dv.setUint32(i * 4, list[i]);
    }
    return b;
}

function box(type) {
    var parts = Array.prototype.slice.call(arguments, 1), len = 8;
    parts.forEach(function (p) { len += p.length; });
    var out = new Uint8Array(len), o = 8;
    out.set(u32(len), 0);
    out.set(fourcc(type), 4);
    parts.forEach(function (p) { out.set(p, o); o += p.length; });
    return out;
}

function full(type, ver, flags) {
    var args = [type, [ver, flags >> 16 & 255, flags >> 8 & 255, flags & 255]].concat(Array.prototype.slice.call(arguments, 3));
    return box.apply(null, args);
}

/* Descrittore MPEG-4 con lunghezza su 4 byte (come ffmpeg) */
function desc(tag) {
    var parts = Array.prototype.slice.call(arguments, 1), n = 0;
    parts.forEach(function (p) { n += p.length; });
    var out = new Uint8Array(5 + n), o = 5;
    out.set([tag, 0x80 | n >> 21 & 127, 0x80 | n >> 14 & 127, 0x80 | n >> 7 & 127, n & 127]);
    parts.forEach(function (p) { out.set(p, o); o += p.length; });
    return out;
}

function esds(id, oti, streamType, bufSize, maxBr, avgBr) {
    return full('esds', 0, 0, desc(3, u16(id), [0], desc(4, [oti, streamType], u24(bufSize), u32(maxBr), u32(avgBr)), desc(6, [2])));
}

var MATRIX = u32s([0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000]);

function hdlr(type, name) {
    return full('hdlr', 0, 0, u32(0), fourcc(type), zeros(12), TE.encode(name + '\u0000'));
}

function trak(o) {
    var stsc = [], prev = -1;
    o.counts.forEach(function (n, i) {
        if (n !== prev) {
            stsc.push(i + 1, n, 1);
            prev = n;
        }
    });
    var stbl = box('stbl',
        full('stsd', 0, 0, u32(1), o.entry),
        full('stts', 0, 0, u32(1), u32(o.sizes.length), u32(o.delta)),
        full('stsc', 0, 0, u32(stsc.length / 3), u32s(stsc)),
        full('stsz', 0, 0, u32(0), u32(o.sizes.length), u32s(o.sizes)),
        full('stco', 0, 0, u32(o.offsets.length), u32s(o.offsets)));
    var minf = box('minf', o.audio ? full('smhd', 0, 0, u32(0)) : full('vmhd', 0, 1, zeros(8)),
        box('dinf', full('dref', 0, 0, u32(1), full('url ', 0, 1))), stbl);
    var mdia = box('mdia', full('mdhd', 0, 0, u32(0), u32(0), u32(o.timescale), u32(o.sizes.length * o.delta), u16(0x55C4), u16(0)),
        hdlr(o.audio ? 'soun' : 'vide', o.audio ? 'SoundHandler' : 'VideoHandler'), minf);
    var tkhd = full('tkhd', 0, 3, u32(0), u32(0), u32(o.id), u32(0), u32(o.movieDur), zeros(8), u16(0), u16(o.audio ? 1 : 0),
        u16(o.audio ? 0x100 : 0), u16(0), MATRIX, u32(o.audio ? 0 : VW * 65536), u32(o.audio ? 0 : VH * 65536));
    var kids = [tkhd];
    if (o.audio) {
        kids.push(box('edts', full('elst', 0, 0, u32(1), u32(o.movieDur), u32(AUDIO_SKIP), u32(0x10000))));
    }
    kids.push(mdia);
    return box.apply(null, ['trak'].concat(kids));
}

/* MP4 finale (moov in testa, chunk di ~0,5 s alternati video/audio); r = risultato di convertVideo */
function buildMp4(r, title) {
    var frames = r.frames, N = frames.length, audio = r.audio;
    var vSizes = frames.map(function (b) { return b.size; }), vMax = 0, vTotal = 0;
    vSizes.forEach(function (s) {
        vMax = Math.max(vMax, s);
        vTotal += s;
    });
    if (vMax > 256 * 1024) {
        throw fail('failed', 'A video frame is larger than 256 KB');
    }
    var chunks = [], i;
    for (i = 0; i < N; i += FPS / 2) {
        var n = Math.min(FPS / 2, N - i), by = 0;
        for (var k = i; k < i + n; k++) {
            by += vSizes[k];
        }
        chunks.push({ v: true, first: i, n: n, t: i / FPS, bytes: by });
    }
    var aSizes = [];
    if (audio) {
        var cur = null;
        audio.frames.forEach(function (f, j) {
            var ck = Math.floor(Math.max(0, (j * 1152 - AUDIO_SKIP) / 44100) * 2);
            if (!cur || cur.k !== ck) {
                cur = { v: false, k: ck, first: j, n: 0, t: ck / 2, bytes: 0, start: f[0] };
                chunks.push(cur);
            }
            cur.n++;
            cur.bytes += f[1];
            aSizes.push(f[1]);
        });
    }
    chunks.sort(function (a, b) { return a.t - b.t || (a.v === b.v ? a.first - b.first : a.v ? -1 : 1); });
    var movieDur = Math.round(N * 1000 / FPS), total = 0;
    chunks.forEach(function (c) { total += c.bytes; });
    var vBr = Math.round(vTotal * 8 / (N / FPS));
    var vEntry = box('mp4v', zeros(6), u16(1), zeros(16), u16(VW), u16(VH), u32(0x480000), u32(0x480000), u32(0), u16(1),
        zeros(32), u16(0x18), u16(0xFFFF), esds(1, 0x6C, 0x11, vMax, vBr, vBr));
    var aEntry = audio && box('mp4a', zeros(6), u16(1), zeros(8), u16(1), u16(16), u16(0), u16(0), u32(44100 * 65536),
        esds(2, 0x6B, 0x15, Math.max.apply(null, aSizes), 64000, 64000));
    var t8 = TE.encode(clean(title) || 'Untitled');
    var udta = box('udta', full('meta', 0, 0, full('hdlr', 0, 0, u32(0), fourcc('mdir'), fourcc('appl'), u32(0), u32(0), [0]),
        box('ilst', box('©nam', box('data', u32(1), u32(0), t8)))));
    var ftyp = box('ftyp', fourcc('isom'), u32(0x200), fourcc('isom'), fourcc('iso2'), fourcc('mp41'));
    var moov = function (start) {
        var off = start, vo = [], ao = [], vc = [], ac = [];
        chunks.forEach(function (c) {
            (c.v ? vo : ao).push(off);
            (c.v ? vc : ac).push(c.n);
            off += c.bytes;
        });
        var traks = [trak({ id: 1, timescale: FPS, delta: 1, sizes: vSizes, offsets: vo, counts: vc, movieDur: movieDur, entry: vEntry })];
        if (audio) {
            traks.push(trak({ id: 2, audio: true, timescale: 44100, delta: 1152, sizes: aSizes, offsets: ao, counts: ac,
                movieDur: movieDur, entry: aEntry }));
        }
        var mvhd = full('mvhd', 0, 0, u32(0), u32(0), u32(1000), u32(movieDur), u32(0x10000), u16(0x100), zeros(10), MATRIX,
            zeros(24), u32(audio ? 3 : 2));
        return box.apply(null, ['moov', mvhd].concat(traks, [udta]));
    };
    var size0 = moov(0).length;
    var start = ftyp.length + size0 + 8;
    if (start + total > 0xFFFFFFFF) {
        throw fail('toolarge', 'The converted video would be larger than 4 GB');
    }
    var parts = [ftyp, moov(start), new Uint8Array(u32(8 + total).concat(fourcc('mdat')))];
    chunks.forEach(function (c) {
        if (c.v) {
            for (var k = c.first; k < c.first + c.n; k++) {
                parts.push(frames[k]);
            }
        } else {
            parts.push(audio.data.subarray(c.start, c.start + c.bytes));
        }
    });
    return new Blob(parts, { type: 'video/mp4' });
}

G.NucleoConvert = {
    convertMusic: convertMusic,
    convertVideo: convertVideo,
    convertPhoto: convertPhoto,
    buildMusic: buildMusic,
    buildMp4: buildMp4,
    sanitizeName: sanitizeName,
    splitExt: splitExt,
    nameTags: nameTags,
    probeMedia: probeMedia,
    photoSize: photoSize,
    orientationSupport: getOrientSupport,
    id3v23: id3v23,
    _drawDown: drawDown         /* per le prove */
};
})(window);
