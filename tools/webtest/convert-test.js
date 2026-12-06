/*
 * Prova automatica delle conversioni: prende gli ingressi da /__samples/ (websim --samples DIR),
 * li converte con NucleoConvert, li carica con PUT /api/file come farebbe l'app e manda il
 * resoconto a POST /__report. Le uscite si verificano poi con tools/webtest/validate.py.
 */
(function () {
'use strict';
var NC = window.NucleoConvert;
var qs = new URLSearchParams(location.search);
var logEl = document.getElementById('log'), pv = document.getElementById('pv').getContext('2d');

function log(s, cls) {
    var line = document.createElement('div');
    line.textContent = s;
    if (cls) {
        line.className = cls;
    }
    logEl.appendChild(line);
    console.log(s);
}

/* kind, ingresso, nome di uscita, attese */
var CASES = [
    ['music', 'bach128.mp3', 'Passthrough', { passthrough: true, title: 'Passthrough Ünïcödé', artist: 'Tag Tester' }],
    ['music', 'chopin192.mp3', 'Rate192', { passthrough: false, title: 'High Rate Song', artist: 'Encoder Test' }],
    ['music', 'Erik Satie - WAV Test.wav', 'Wav48k', { passthrough: false, title: 'WAV Test', artist: 'Erik Satie' }],
    ['music', 'Mono Voice.wav', 'Mono22k', { passthrough: false, title: 'Mono Voice', artist: '', mono: true }],
    ['music', 'chopin.flac', 'Flac', { title: 'Flac Title', artist: 'Flac Artist' }],
    ['music', 'satie.m4a', 'M4a', { title: 'M4A Title', artist: 'M4A Artist' }],
    ['music', 'bach.opus', 'Opus', { title: 'Opus Title', artist: 'Opus Artist' }],
    ['music', 'Some Band - Low Rate 22k.mp3', 'Mpeg2', { passthrough: false, title: 'Low Rate 22k', artist: 'Some Band' }],
    ['music', 'Bach,_Goldberg_Variations,_Aria_(Musopen_version).ogg', 'OggBach', { title: 'Aria', artist: 'Shelley Katz' }],
    ['music', 'Erik_Satie_-_gymnopedies_-_la_1_ere._lent_et_douloureux.ogg', 'OggSatie',
        { title: 'gymnopedies - la 1 ere. lent et douloureux', artist: 'Robin Alciatore' }],
    ['photos', 'IMG_0006.jpg', 'Exif6', { w: 172, h: 229 }],
    ['photos', 'alpha.png', 'AlphaPng', { w: 258, h: 172 }],
    ['photos', 'square.png', 'Square', { w: 172, h: 172 }],
    ['photos', 'small.jpg', 'Small', { w: 200, h: 100 }],
    ['orient', 'IMG_0006.jpg', 'Orient1-8', {}],
    ['videos', 'sync25.mp4', 'Sync25', { audio: true }],
    ['videos', 'sync60.mp4', 'Sync60', { audio: true }],
    ['videos', 'sync25.mp4', 'Sync25Seek', { audio: true, forceSeek: true }],
    ['videos', 'rotated.mp4', 'Rotated', { audio: true }],
    ['videos', 'hevc.mov', 'Hevc', { audio: true }],
    ['videos', 'noaudio24.mp4', 'NoAudio24', { audio: false }],
    ['videos', 'Animation_of_Rotating_Earth_at_Night.webm', 'EarthWebm', { audio: false }],
    ['videos', 'NASA_-_What_is_a_Pulsar-_gjLk_72V9Bw.webm', 'PulsarWebm', { audio: true }],
    ['videos', 'NASA_-_What_is_a_Pulsar-_gjLk_72V9Bw.webm', 'PulsarSeek', { audio: true, forceSeek: true, optional: true }]
];

/* Percorso manuale (browser che non applicano l'EXIF): JPEG senza APP1 + le 8 trasformazioni.
   Grezza: rosso in alto a sinistra, blu in basso a destra. */
async function orientTest(file) {
    var b = new Uint8Array(await file.arrayBuffer());
    var app1 = 4 + (b[4] << 8 | b[5]);
    var raw = new Uint8Array(b.length - app1 + 2);
    raw.set(b.subarray(0, 2));
    raw.set(b.subarray(2 + app1 - 2), 2);
    var bmp = await createImageBitmap(new Blob([raw], { type: 'image/jpeg' }));
    var want = { 1: ['tl', 'br'], 2: ['tr', 'bl'], 3: ['br', 'tl'], 4: ['bl', 'tr'], 5: ['tl', 'br'], 6: ['tr', 'bl'], 7: ['br', 'tl'], 8: ['bl', 'tr'] };
    var out = [];
    for (var o = 1; o <= 8; o++) {
        var sw = o >= 5, d = NC.photoSize(sw ? bmp.height : bmp.width, sw ? bmp.width : bmp.height);
        var c = NC._drawDown(bmp, bmp.width, bmp.height, o, d[0], d[1]), ctx = c.getContext('2d');
        var px = function (x, y) { return ctx.getImageData(x, y, 1, 1).data; };
        var corners = { tl: px(3, 3), tr: px(d[0] - 4, 3), bl: px(3, d[1] - 4), br: px(d[0] - 4, d[1] - 4) };
        var red = corners[want[o][0]], blue = corners[want[o][1]];
        out.push({ o: o, size: d[0] + 'x' + d[1], ok: red[0] > 180 && red[2] < 80 && blue[2] > 180 && blue[0] < 80 });
    }
    return out;
}

function put(path, blob) {
    return new Promise(function (res, rej) {
        var x = new XMLHttpRequest();
        x.open('PUT', '/api/file?overwrite=1&path=' + encodeURIComponent(path));
        x.onload = function () {
            if (x.status === 201) {
                res(JSON.parse(x.responseText));
            } else {
                rej(new Error('PUT ' + x.status + ' ' + x.responseText));
            }
        };
        x.onerror = function () { rej(new Error('PUT network error')); };
        x.send(blob);
    });
}

async function fetchFile(name) {
    var r = await fetch('/__samples/' + encodeURIComponent(name));
    if (!r.ok) {
        throw new Error('sample ' + name + ': ' + r.status);
    }
    var b = await r.blob();
    return new File([b], name, { type: b.type, lastModified: Date.now() });
}

async function run() {
    var report = { ua: navigator.userAgent, started: new Date().toISOString(), orientation: await NC.orientationSupport(),
                   rvfc: 'requestVideoFrameCallback' in HTMLVideoElement.prototype, cases: [] };
    var only = qs.get('only'), seekAll = qs.get('seek') === '1';
    for (var c of CASES) {
        var kind = c[0], input = c[1], out = c[2], exp = c[3];
        if (only && (kind + ' ' + out + ' ' + input).toLowerCase().indexOf(only.toLowerCase()) < 0) {
            continue;
        }
        var rec = { kind: kind, input: input, out: out, expect: exp }, t0 = performance.now();
        report.cases.push(rec);
        log('== ' + kind + ' ' + input);
        try {
            var file = await fetchFile(input), last = 0;
            var onProgress = function (p) {
                var now = performance.now();
                if (now - last > 2000) {
                    last = now;
                    log('   ' + Math.round(p.frac * 100) + '% ' + (p.label || (p.frames != null ? p.frames + '/' + p.total + ' frames, audio ' + Math.round(p.audio * 100) + '%' : '')));
                }
            };
            var blob, path;
            if (kind === 'orient') {
                rec.results = await orientTest(file);
                rec.convertMs = Math.round(performance.now() - t0);
                var badO = rec.results.filter(function (x) { return !x.ok; });
                if (badO.length) {
                    rec.problem = 'orientation ' + JSON.stringify(badO);
                }
                log('   ' + JSON.stringify(rec.results), badO.length ? 'bad' : 'ok');
                continue;
            }
            if (kind === 'music') {
                var r = await NC.convertMusic(file, { onProgress: onProgress });
                Object.assign(rec, { title: r.title, artist: r.artist, passthrough: r.passthrough, note: r.note, duration: r.duration, kbps: r.kbps });
                blob = NC.buildMusic(r, r.title, r.artist);
                path = '/music/' + out + '.mp3';
                if (exp.title != null && r.title !== exp.title || exp.artist != null && r.artist !== exp.artist) {
                    rec.problem = 'tags: got ' + JSON.stringify([r.title, r.artist]);
                }
                if (exp.passthrough != null && r.passthrough !== exp.passthrough) {
                    rec.problem = 'passthrough: ' + r.passthrough;
                }
            } else if (kind === 'photos') {
                var ph = await NC.convertPhoto(file);
                Object.assign(rec, { width: ph.width, height: ph.height, name: ph.name, orientation: ph.orientation });
                blob = ph.blob;
                path = '/photos/' + out + '.jpg';
                if (ph.width !== exp.w || ph.height !== exp.h) {
                    rec.problem = 'size ' + ph.width + 'x' + ph.height;
                }
            } else {
                var v = await NC.convertVideo(file, {
                    onProgress: onProgress, forceSeek: exp.forceSeek || seekAll,
                    onDraw: function (cv) { pv.drawImage(cv, 0, 0); }
                });
                Object.assign(rec, { duration: v.duration, srcW: v.width, srcH: v.height, note: v.note, stats: v.stats,
                                     audioFrames: v.audio ? v.audio.frames.length : 0, frames: v.frames.length,
                                     uniqueFrames: new Set(v.frames).size });
                blob = NC.buildMp4(v, out + ' title');
                path = '/video/' + out + '.mp4';
                if (!!v.audio !== exp.audio) {
                    rec.problem = 'audio: ' + !!v.audio + ' (' + v.note + ')';
                }
            }
            rec.convertMs = Math.round(performance.now() - t0);
            rec.size = blob.size;
            await put(path, blob);
            rec.path = path;
            log('   -> ' + path + ' ' + blob.size + ' B in ' + rec.convertMs + ' ms ' + (rec.note || '') + (rec.problem ? ' PROBLEM ' + rec.problem : ''),
                rec.problem ? 'bad' : 'ok');
        } catch (e) {
            rec.error = (e && e.code ? e.code + ': ' : '') + (e && e.message || String(e));
            log('   ERROR ' + rec.error, 'bad');
        }
    }
    report.finished = new Date().toISOString();
    await fetch('/__report?name=' + encodeURIComponent(qs.get('report') || 'convert.json'), {
        method: 'POST', body: JSON.stringify(report, null, 1)
    });
    log('report sent', 'ok');
    document.title = 'DONE';
}

run().catch(function (e) {
    log('FATAL ' + e.message, 'bad');
    fetch('/__report?name=' + encodeURIComponent(qs.get('report') || 'convert.json'), {
        method: 'POST', body: JSON.stringify({ fatal: String(e && e.stack || e) })
    });
});
})();
