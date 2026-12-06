/*
 * Nucleo Sync - interfaccia: libreria del dispositivo, coda di conversione e invio, file, impostazioni.
 * Le conversioni sono in convert.js (window.NucleoConvert). Testi dell'interfaccia in inglese,
 * come sul dispositivo.
 */
(function () {
'use strict';
var NC = window.NucleoConvert;

/* ------------------------------------------------------------------ utilita' */

function $(s, r) { return (r || document).querySelector(s); }

function esc(s) {
    return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) {
        return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c];
    });
}

function fmtSize(n) {
    if (!(n >= 0)) {
        return '';
    }
    if (n < 1000) {
        return n + ' B';
    }
    var u = ['KB', 'MB', 'GB', 'TB'], i = -1;
    do {
        n /= 1000;
        i++;
    } while (n >= 1000 && i < u.length - 1);
    return (n < 10 ? n.toFixed(1) : Math.round(n)) + ' ' + u[i];
}

function fmtDur(s) {
    s = Math.round(s || 0);
    var h = Math.floor(s / 3600), m = Math.floor(s / 60) % 60, x = s % 60;
    return (h ? h + ':' + (m < 10 ? '0' : '') : '') + m + ':' + (x < 10 ? '0' : '') + x;
}

function fmtDate(t) {
    if (!t || t < 946684800) {          /* prima del 2000: orologio del dispositivo non regolato */
        return '—';
    }
    var d = new Date(t * 1000);
    return d.toLocaleDateString(undefined, { day: 'numeric', month: 'short', year: 'numeric' }) + ', ' +
        d.toLocaleTimeString(undefined, { hour: '2-digit', minute: '2-digit' });
}

function plural(n, one, many) {
    return n + ' ' + (n === 1 ? one : many || one + 's');
}

function sleep(ms) {
    return new Promise(function (r) { setTimeout(r, ms); });
}

function byName(a, b) {
    return String(a).localeCompare(String(b), undefined, { numeric: true, sensitivity: 'base' });
}

function setHTML(el, html) {
    if (el && el._h !== html) {
        el.innerHTML = html;
        el._h = html;
    }
}

/* ------------------------------------------------------------------ testo e icone a punti */

/* Matrice 5x7 del dispositivo (os/main/gfx.c, s_dots): larghezza + 7 righe, bit 4 = colonna sinistra */
var DOTS = {
    '0': '50e11111111110e', '1': '5040c040404040e', '2': '50e11010204081f', '3': '51e01010e01011e', '4': '502060a121f0202',
    '5': '51f101e0101110e', '6': '50608101e11110e', '7': '51f010204080808', '8': '50e11110e11110e', '9': '50e11110f01020c',
    ':': '100101000101000', '.': '100000000000010', ' ': '300000000000000', '-': '30000001c000000', '%': '5191a0204080b13',
    '/': '501020204080810', '#': '50a0a1f0a1f0a0a', '+': '50004041f040400', '°': '308140800000000',
    A: '50e11111f111111', B: '51e11111e11111e', C: '50e11101010110e', D: '51e11111111111e', E: '51f10101e10101f',
    F: '51f10101e101010', G: '50e11101711110f', H: '51111111f111111', I: '31c08080808081c', J: '50702020202120c',
    K: '511121418141211', L: '51010101010101f', M: '5111b1515111111', N: '511111915131111', O: '50e11111111110e',
    P: '51e11111e101010', Q: '50e11111115120d', R: '51e11111e141211', S: '50f10100e01011e', T: '51f040404040404',
    U: '51111111111110e', V: '511111111110a04', W: '51111111515150a', X: '511110a040a1111', Y: '511110a04040404',
    Z: '51f01020408101f'
};

function dot(text, o) {
    o = o || {};
    var chars = Array.from(String(text).toUpperCase()), out = [], x = 0;
    var c = function (cx, cy, g) { out.push('<circle' + (g ? ' class="g"' : '') + ' cx="' + cx + '" cy="' + cy + '" r=".4"/>'); };
    chars.forEach(function (ch, i) {
        var g = DOTS[ch] || DOTS[' '], w = +g[0], last = i === chars.length - 1;
        for (var col = 0; col < w + (last ? 0 : 1); col++) {
            for (var r = 0; r < 7; r++) {
                var on = col < w && parseInt(g.substr(1 + r * 2, 2), 16) >> (4 - col) & 1;
                if (on) {
                    c(x + col + 0.5, r + 0.5);
                } else if (o.ghost) {
                    c(x + col + 0.5, r + 0.5, true);
                }
            }
        }
        x += w + (last ? 0 : 1);
    });
    return '<svg class="dt ' + (o.cls || '') + '" viewBox="0 0 ' + x + ' 7" role="img" aria-label="' + esc(text) + '"' +
        (o.h ? ' style="height:' + o.h + 'px"' : '') + '>' + out.join('') + '</svg>';
}

/* Icone 7x7, bit 6 = colonna sinistra (musica e video come sul dispositivo) */
var ICONS = {
    music: [0x1F, 0x11, 0x11, 0x11, 0x11, 0x77, 0x77],
    videos: [0x7F, 0x41, 0x49, 0x4D, 0x49, 0x41, 0x7F],
    photos: [0x7F, 0x41, 0x45, 0x41, 0x51, 0x7D, 0x7F],
    files: [0x00, 0x70, 0x7F, 0x41, 0x41, 0x41, 0x7F],
    device: [0x3E, 0x22, 0x22, 0x22, 0x22, 0x2A, 0x3E],
    file: [0x7C, 0x46, 0x47, 0x41, 0x41, 0x41, 0x7F],
    plus: [0x00, 0x08, 0x08, 0x3E, 0x08, 0x08, 0x00],
    trash: [0x1C, 0x7F, 0x22, 0x2A, 0x2A, 0x22, 0x1C],
    down: [0x08, 0x08, 0x2A, 0x1C, 0x08, 0x00, 0x7F],
    up: [0x08, 0x1C, 0x2A, 0x08, 0x08, 0x00, 0x7F],
    edit: [0x03, 0x07, 0x0E, 0x1C, 0x38, 0x70, 0x40],
    close: [0x41, 0x22, 0x14, 0x08, 0x14, 0x22, 0x41],
    retry: [0x1D, 0x23, 0x47, 0x40, 0x41, 0x22, 0x1C],
    mkdir: [0x00, 0x70, 0x7F, 0x49, 0x5D, 0x49, 0x7F],
    left: [0x08, 0x10, 0x20, 0x7F, 0x20, 0x10, 0x08],
    right: [0x08, 0x04, 0x02, 0x7F, 0x02, 0x04, 0x08],
    wifi: [0x3E, 0x41, 0x1C, 0x22, 0x08, 0x00, 0x08],
    spotify: [0x01, 0x11, 0x11, 0x15, 0x55, 0x55, 0x55],
    drop: [0x08, 0x08, 0x49, 0x2A, 0x1C, 0x08, 0x7F]
};

function icon(name, cls) {
    var rows = ICONS[name], out = [];
    for (var r = 0; r < 7; r++) {
        for (var col = 0; col < 7; col++) {
            if (rows[r] >> (6 - col) & 1) {
                out.push('<circle cx="' + (col + 0.5) + '" cy="' + (r + 0.5) + '" r=".42"/>');
            }
        }
    }
    return '<svg class="dt ico ' + (cls || '') + '" viewBox="0 0 7 7" aria-hidden="true">' + out.join('') + '</svg>';
}

/* ------------------------------------------------------------------ stato */

var KINDS = {
    music: { label: 'Music', one: 'song', folder: '/music', ext: '.mp3', libKey: 'music', add: 'Add music',
             accept: 'audio/*,.mp3,.m4a,.aac,.flac,.ogg,.oga,.opus,.wav,.aif,.aiff,.caf,.weba,.mka' },
    videos: { label: 'Videos', one: 'video', folder: '/video', ext: '.mp4', libKey: 'video', add: 'Add videos',
              accept: 'video/*,.mp4,.m4v,.mov,.webm,.mkv' },
    photos: { label: 'Photos', one: 'photo', folder: '/photos', ext: '.jpg', libKey: 'photos', add: 'Add photos',
              accept: 'image/*' },        /* solo image/*: iOS consegna i HEIC del rullino gia' in JPEG */
    files: { label: 'Files', one: 'file' },
    spotify: { label: 'Spotify' },
    device: { label: 'Device' }
};
var ORDER = ['music', 'videos', 'photos', 'spotify', 'files', 'device'];

var S = {
    info: null, online: true, lib: null, libErr: null, wifi: null, wifiDirty: false,
    route: { view: '', path: '/' }, files: { path: null, entries: null, err: null },
    queue: [], qEls: {}, lanes: {}, uploading: null, syncing: false, syncDone: 0, syncTotal: 0, nextId: 1,
    expect: [], expectTries: 0
};

function sdReady() {
    return !!(S.info && S.info.sd && S.info.sd.state === 'ready');
}

/* ------------------------------------------------------------------ API */

function httpErr(status, msg) {
    var e = new Error(msg);
    e.status = status;
    return e;
}

function query(q) {
    return q ? '?' + Object.keys(q).map(function (k) { return k + '=' + encodeURIComponent(q[k]); }).join('&') : '';
}

function api(method, ep, q, body) {
    return fetch('/api/' + ep + query(q), {
        method: method, body: body, cache: 'no-store',
        headers: body ? { 'Content-Type': 'application/json' } : undefined
    }).then(function (r) {
        return r.text().then(function (t) {
            var j = null;
            try {
                j = t ? JSON.parse(t) : null;
            } catch (e) {
                j = null;
            }
            if (!r.ok) {
                throw httpErr(r.status, j && j.error || 'HTTP ' + r.status);
            }
            setOnline(true);
            return j;
        });
    }, function () {
        setOnline(false);
        throw httpErr(0, "Can't reach Nucleo");
    });
}

function fileUrl(path, dl) {
    return '/api/file' + query(dl ? { path: path, dl: 1 } : { path: path });
}

function setOnline(on) {
    if (S.online === on) {
        return;
    }
    S.online = on;
    if (on) {
        loadLibrary();
        pump();
    } else {
        S.syncing = false;
    }
    updChrome();
}

function refreshInfo() {
    /* il dispositivo non ha orologio: lo regola da ?now */
    return api('GET', 'info', { now: Math.floor(Date.now() / 1000) }).then(function (info) {
        var first = !S.info, wasReady = sdReady();
        S.info = info;
        applyAccent(info.accent);
        if (first || sdReady() !== wasReady) {
            loadLibrary();
            if (S.route.view === 'files') {
                loadFiles(S.route.path);
            }
        }
        updChrome();
        renderParts();
    }, function () {
        updChrome();
    });
}

var libTimer = 0;

function loadLibrary(delay) {
    clearTimeout(libTimer);
    libTimer = setTimeout(function () {
        if (!sdReady()) {
            renderParts();
            return;
        }
        api('GET', 'library').then(function (lib) {
            S.lib = lib;
            S.libErr = null;
            /* il dispositivo riscandisce dopo ogni scrittura: si riprova finche' non e' pronto e coerente */
            var all = (lib.music || []).concat(lib.video || [], lib.photos || []).map(function (x) { return x.path; });
            var unmet = S.expect.filter(function (e) { return (all.indexOf(e.path) >= 0) !== e.present; });
            if (lib.ready === false || unmet.length && S.expectTries++ < 6) {
                loadLibrary(1500);
            } else {
                S.expect = [];
                S.expectTries = 0;
            }
            renderParts();
            updChrome();
        }, function (e) {
            S.libErr = e;
            renderParts();
        });
    }, delay || 0);
}

function expect(path, present) {
    if (/^\/(music|video|photos)\//.test(path)) {
        S.expect.push({ path: path, present: present });
        S.expectTries = 0;
    }
}

function applyAccent(c) {
    if (!/^#[0-9a-f]{6}$/i.test(c || '')) {
        return;
    }
    var lin = function (i) {
        var v = parseInt(c.substr(i, 2), 16) / 255;
        return v <= 0.03928 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4);
    };
    var lum = 0.2126 * lin(1) + 0.7152 * lin(3) + 0.0722 * lin(5);
    var st = document.documentElement.style;
    st.setProperty('--accent', c);
    st.setProperty('--on-accent', lum > 0.25 ? '#000' : '#F4F4F4');
}

/* ------------------------------------------------------------------ navigazione */

function parseHash() {
    var parts = location.hash.replace(/^#\/?/, '').split('/');
    var view = ORDER.indexOf(parts[0]) >= 0 ? parts[0] : 'music', path = '/';
    if (view === 'files') {
        try {
            path = '/' + parts.slice(1).filter(Boolean).map(decodeURIComponent).join('/');
        } catch (e) {
            path = '/';
        }
    }
    return { view: view, path: path };
}

function hashOf(view, path) {
    return '#/' + view + (view === 'files' && path && path !== '/' ? path.split('/').map(encodeURIComponent).join('/') : '');
}

function go(view, path) {
    location.hash = hashOf(view, path);
}

function onRoute() {
    var r = parseHash(), viewChanged = r.view !== S.route.view;
    S.route = r;
    var v = $('#view');
    v.innerHTML = '<div id="vh"></div><div id="vq"></div><div id="vb"></div>';
    if (KINDS[r.view].folder || r.view === 'files') {
        $('#vq').appendChild(qEl(r.view));
    }
    if (r.view === 'files') {
        loadFiles(r.path);
    }
    if (r.view === 'device') {
        S.wifiDirty = false;
        loadWifi();
    }
    spPoll(r.view === 'spotify');
    renderParts();
    updChrome();
    if (viewChanged) {
        window.scrollTo(0, 0);
    }
}

/* ------------------------------------------------------------------ cornice: barra laterale, avvisi, capacita' */

function updChrome() {
    var info = S.info, name = info && info.name || 'Nucleo';
    setHTML($('#brand-name'), dot(name, { h: 15 }));
    $('.brand .led').classList.toggle('off', !S.online || !info);
    var net = info && info.net;
    setHTML($('#conn'), !info ? (S.online ? 'Connecting…' : "<b>Not connected</b>") :
        !S.online ? '<b>Not connected</b><br>Last seen at ' + esc(net && net.ip) :
        '<b>' + esc(net && net.ip || '') + '</b><br>' + esc(netName(net)));
    var lib = S.lib || {}, nav = '';
    ORDER.forEach(function (k) {
        var K = KINDS[k], n = K.libKey && lib[K.libKey] ? lib[K.libKey].length : '';
        var pend = S.queue.filter(function (x) { return x.kind === k && x.state !== 'done'; }).length;
        nav += '<a href="' + hashOf(k) + '" class="' + (S.route.view === k ? 'on' : '') + '">' + icon(k) + '<span>' + K.label + '</span>' +
            (pend ? '<span class="badge">' + pend + '</span>' : '') + (n !== '' ? '<span class="n">' + n + '</span>' : '') + '</a>';
    });
    setHTML($('#nav'), nav);
    updBanner();
    updDock();
}

function netName(net) {
    if (!net) {
        return '';
    }
    return net.mode === 'sta' ? 'Home Wi-Fi “' + (net.ssid || '') + '”' : net.mode === 'eth' ? 'Wired network' :
        'Nucleo Wi-Fi “' + (net.ssid || '') + '”';
}

function updBanner() {
    var b = $('#banner'), html = '', info = false;
    if (!S.online) {
        html = "<p><b>Can't reach Nucleo</b>Make sure Sync is still open on the device and that this " +
            'phone or computer is on the same Wi-Fi. Converted items stay in the queue.</p>' +
            '<button class="btn" data-act="reconnect">Retry</button>';
    } else if (S.info && S.info.sd && S.info.sd.state === 'absent') {
        html = '<p><b>No microSD card</b>Insert a card in Nucleo to copy music, videos and photos. You can still convert files: they wait in the queue.</p>';
    } else if (S.info && S.info.sd && S.info.sd.state === 'pending') {
        html = '<p><b>Preparing the card…</b>Nucleo is reading the microSD card.</p>';
        info = true;
    }
    b.hidden = !html;
    b.className = info ? 'info' : '';
    setHTML(b, html);
}

var CAT = [['music', 'Music', '#F4F4F4'], ['video', 'Videos', '#B4B4B4'], ['photos', 'Photos', '#8E8E8E']];

function capacity() {
    var sd = S.info && S.info.sd;
    if (!sd || sd.state !== 'ready' || !sd.total) {
        return '<div class="cap"><div class="capbar"><i style="background:var(--tile2)"></i></div><div class="legend"><span>' +
            (!S.info ? 'Connecting…' : sd && sd.state === 'pending' ? 'Preparing the card…' : 'No card') +
            '</span></div><div class="cap-t">' + (!S.info ? 'Connecting…' : 'No card') + '</div></div>';
    }
    var lib = S.lib || {}, used = Math.max(0, sd.total - sd.free), segs = [], known = 0;
    CAT.forEach(function (c) {
        var n = (lib[c[0]] || []).reduce(function (a, x) { return a + (x.size || 0); }, 0);
        known += n;
        segs.push([c[1], Math.min(n, used), c[2]]);
    });
    segs.push(['Other', Math.max(0, used - known), '#555']);
    var pend = S.queue.reduce(function (a, x) {
        return a + (x.kind !== 'files' && (x.state === 'ready' || x.state === 'up') && x.outSize ? x.outSize : 0);
    }, 0);
    segs.push(['To sync', Math.min(pend, sd.free), 'var(--accent)']);
    var bar = '', leg = '';
    segs.forEach(function (s) {
        var pct = s[1] / sd.total * 100;
        if (s[1] > 0) {
            bar += '<i style="width:' + Math.max(pct, 0.8).toFixed(2) + '%;background:' + s[2] + '"></i>';
            leg += '<span><i style="background:' + s[2] + '"></i>' + s[0] + ' <b>' + fmtSize(s[1]) + '</b></span>';
        }
    });
    bar += '<i style="background:var(--tile2)"></i>';
    leg += '<span><i style="background:var(--tile2)"></i>Free <b>' + fmtSize(sd.free) + '</b> of ' + fmtSize(sd.total) + '</span>';
    return '<div class="cap"><div class="capbar" role="img" aria-label="' + fmtSize(sd.free) + ' free of ' + fmtSize(sd.total) +
        '">' + bar + '</div><div class="legend">' + leg + '</div><div class="cap-t">' + fmtSize(sd.free) + ' free of ' +
        fmtSize(sd.total) + (pend ? ' · ' + fmtSize(pend) + ' to sync' : '') + '</div></div>';
}

function updDock() {
    var media = S.queue.filter(function (x) { return x.kind !== 'files'; });
    var conv = media.filter(function (x) { return x.state === 'wait' || x.state === 'conv'; }).length;
    var ready = media.filter(function (x) { return x.state === 'ready'; });
    var readyBytes = ready.reduce(function (a, x) { return a + (x.outSize || 0); }, 0);
    var up = S.uploading, t1, t2;
    if (S.syncing) {
        t1 = 'Syncing ' + Math.min(S.syncDone + 1, S.syncTotal) + ' of ' + S.syncTotal;
        t2 = up ? esc(itemLabel(up)) : conv ? 'Waiting for conversions…' : '';
    } else if (ready.length || conv) {
        t1 = plural(ready.length + conv, 'item') + ' to sync';
        t2 = conv ? conv + ' converting' + (ready.length ? ' · ' + ready.length + ' ready' : '') : fmtSize(readyBytes);
    } else {
        t1 = S.online && sdReady() ? 'Up to date' : '';
        t2 = '';
    }
    var can = (ready.length || conv) && S.online && sdReady();
    var btn = S.syncing ? '<button class="btn" data-act="sync">Stop</button>' :
        '<button class="btn primary" data-act="sync"' + (can ? '' : ' disabled') + '>Sync</button>';
    setHTML($('#dock'), capacity() + '<div class="sync"><div class="sync-t"><b>' + t1 + '</b>' + t2 + '</div>' + btn + '</div>');
}

/* ------------------------------------------------------------------ viste */

function header(title, count, actions) {
    var info = S.info, net = info && info.net;
    return '<div class="topline"><i class="led' + (S.online && info ? '' : ' off') + '"></i>' + dot(info && info.name || 'Nucleo') +
        '<span class="ip">' + esc(S.online ? net && net.ip || '' : 'Not connected') + '</span></div>' +
        '<header class="vh"><div class="vh-t">' + dot(title, { cls: 'h1' }) + (count != null ? dot(String(count), { cls: 'h1 cnt' }) : '') +
        '</div><div class="vh-a">' + (actions || '') + '</div></header>';
}

function addBtn(kind) {
    return '<button class="btn primary" data-act="add" data-kind="' + kind + '">' + icon('plus') + KINDS[kind].add + '</button>';
}

function renderParts() {
    var vh = $('#vh'), vb = $('#vb');
    if (!vh) {
        return;
    }
    var v = S.route.view;
    if (KINDS[v].folder) {
        renderMedia(v, vh, vb);
    } else if (v === 'files') {
        renderFiles(vh, vb);
    } else if (v === 'spotify') {
        renderSpotify(vh, vb);
    } else {
        renderDevice(vh, vb);
    }
}

function emptyMedia(kind) {
    var text = {
        music: 'Add MP3, AAC/M4A, FLAC, WAV, OGG or Opus files. They are converted to MP3 in this browser, then copied to Nucleo.',
        videos: 'Add MP4, MOV or WebM videos. Each one is converted here to the 320×176 format Nucleo plays, then copied.',
        photos: 'Add JPEG, PNG or HEIC photos. They are resized here to fit the 172×320 screen, then copied.'
    }[kind];
    return '<div class="empty"><div class="art">' + dot(KINDS[kind].label, { ghost: true }) + '</div>' +
        '<p>No ' + KINDS[kind].label.toLowerCase() + ' on Nucleo yet.</p><p class="dim">' + text +
        (matchMedia('(hover: hover)').matches ? ' You can also drop files anywhere on this page.' : '') + '</p>' +
        '<button class="btn primary" data-act="add" data-kind="' + kind + '">' + icon('plus') + KINDS[kind].add + '</button></div>';
}

function renderMedia(kind, vh, vb) {
    var K = KINDS[kind], items = S.lib && S.lib[K.libKey] || null;
    var head = header(K.label, items ? items.length : null, addBtn(kind));
    setHTML(vh, head + '<div class="sub"></div>');
    if (!S.info) {
        setHTML(vb, '<div class="loading">Connecting to Nucleo…</div>');
        return;
    }
    if (!sdReady()) {
        setHTML(vb, '<div class="empty"><div class="art">' + dot('NO CARD', { ghost: true }) + '</div><p>' +
            (S.info.sd && S.info.sd.state === 'pending' ? 'Nucleo is reading the card…' : 'There is no microSD card in Nucleo.') + '</p></div>');
        return;
    }
    if (!items) {
        setHTML(vb, S.libErr ? '<div class="loading">Could not load the library: ' + esc(S.libErr.message) + '</div>' :
            '<div class="loading">Loading the library…</div>');
        return;
    }
    var total = items.reduce(function (a, x) { return a + (x.size || 0); }, 0);
    var dur = items.reduce(function (a, x) { return a + (x.duration || 0); }, 0);
    var sub = items.length ? plural(items.length, K.one) + (dur ? ' · ' + fmtDur(dur) : '') + ' · ' + fmtSize(total) : '';
    if (S.lib.ready === false) {
        sub = '<span class="scan">Nucleo is scanning the card…</span>' + (sub ? ' · ' + sub : '');
    }
    setHTML(vh, head + '<div class="sub">' + sub + '</div>');
    var html = '';
    if (!items.length) {
        setHTML(vb, emptyMedia(kind));
        return;
    }
    if (kind === 'photos') {
        html += '<div class="grid">' + items.slice().sort(function (a, b) { return byName(a.path, b.path); }).map(function (p) {
            var name = p.path.split('/').pop();
            return '<div class="ph" role="button" tabindex="0" data-act="photo" data-path="' + esc(p.path) + '" title="' + esc(name) + '">' +
                '<img loading="lazy" decoding="async" alt="' + esc(name) + '" src="' + esc(fileUrl(p.path)) + '">' +
                '<button class="ib" data-act="del" data-path="' + esc(p.path) + '" data-name="' + esc(name) + '" title="Delete">' + icon('trash') + '</button></div>';
        }).join('') + '</div>';
    } else if (kind === 'music') {
        html += '<div class="list music"><div class="row head"><span>Title</span><span>Artist</span><span class="r">Time</span><span class="r">Size</span><span></span></div>' +
            items.slice().sort(function (a, b) { return byName(a.title, b.title) || byName(a.artist, b.artist); }).map(function (m) {
                return '<div class="row"><span class="t" title="' + esc(m.path) + '">' + esc(m.title) + '</span>' +
                    '<span class="a">' + esc(m.artist || '') + (m.duration ? '<span class="mob">' + (m.artist ? ' · ' : '') + fmtDur(m.duration) + '</span>' : '') + '</span>' +
                    '<span class="r">' + fmtDur(m.duration) + '</span><span class="r">' + fmtSize(m.size) + '</span>' +
                    '<span class="acts"><button class="ib" data-act="del" data-path="' + esc(m.path) + '" data-name="' + esc(m.title) +
                    '" title="Delete">' + icon('trash') + '</button></span></div>';
            }).join('') + '</div>';
    } else {
        html += '<div class="list video"><div class="row head"><span></span><span>Title</span><span class="r">Time</span><span class="r">Size</span><span></span></div>' +
            items.slice().sort(function (a, b) { return byName(a.title, b.title); }).map(function (m) {
                return '<div class="row"><span class="lead">' + icon('videos') + '</span><span class="t" title="' + esc(m.path) + '">' + esc(m.title) + '</span>' +
                    '<span class="r">' + (m.duration ? fmtDur(m.duration) : '') + '<span class="mob"> · ' + fmtSize(m.size) + '</span></span><span class="r">' + fmtSize(m.size) + '</span>' +
                    '<span class="acts"><button class="ib" data-act="del" data-path="' + esc(m.path) + '" data-name="' + esc(m.title) +
                    '" title="Delete">' + icon('trash') + '</button></span></div>';
            }).join('') + '</div>';
    }
    setHTML(vb, html);
}

/* ---- file */

function loadFiles(path) {
    if (S.files.path !== path) {
        S.files = { path: path, entries: null, err: null };
    }
    if (!sdReady()) {
        renderParts();
        return;
    }
    api('GET', 'list', { path: path }).then(function (r) {
        if (S.route.path === path) {
            S.files = { path: path, entries: r.entries || [], err: null };
            renderParts();
        }
    }, function (e) {
        if (S.route.path === path) {
            S.files.err = e;
            renderParts();
        }
    });
}

function renderFiles(vh, vb) {
    var path = S.route.path;
    setHTML(vh, header('Files', null, '<button class="btn" data-act="mkdir">' + icon('mkdir') + 'New folder</button>' +
        '<button class="btn primary" data-act="add" data-kind="files">' + icon('up') + 'Upload</button>'));
    var segs = path.split('/').filter(Boolean), crumbs = '<a href="' + hashOf('files', '/') + '">microSD</a>', acc = '';
    segs.forEach(function (s) {
        acc += '/' + s;
        crumbs += '<span class="sep">/</span><a href="' + hashOf('files', acc) + '">' + esc(s) + '</a>';
    });
    var html = '<nav class="crumbs" aria-label="Folder">' + crumbs + '</nav>';
    if (!sdReady()) {
        setHTML(vb, html + '<div class="loading">' + (S.info ? 'No card in Nucleo.' : 'Connecting to Nucleo…') + '</div>');
        return;
    }
    var f = S.files;
    if (f.err && !f.entries) {
        setHTML(vb, html + '<div class="empty"><p>' + (f.err.status === 404 ? 'This folder does not exist.' : 'Could not open this folder: ' +
            esc(f.err.message)) + '</p><a class="btn" href="' + hashOf('files', '/') + '">Go to the top</a></div>');
        return;
    }
    if (!f.entries) {
        setHTML(vb, html + '<div class="loading">Loading…</div>');
        return;
    }
    var ents = f.entries.slice().sort(function (a, b) { return (b.dir - a.dir) || byName(a.name, b.name); });
    var base = path === '/' ? '' : path;
    var rows = ents.map(function (e) {
        var p = base + '/' + e.name, d = esc(p), n = esc(e.name);
        var acts = (e.dir ? '' : '<a class="ib" href="' + esc(fileUrl(p, true)) + '" download title="Download">' + icon('down') + '</a>') +
            '<button class="ib" data-act="ren" data-path="' + d + '" data-dir="' + (e.dir ? 1 : 0) + '" title="Rename">' + icon('edit') + '</button>' +
            '<button class="ib" data-act="del" data-path="' + d + '" data-name="' + n + '" data-dir="' + (e.dir ? 1 : 0) + '" title="Delete">' + icon('trash') + '</button>';
        return '<div class="row' + (e.dir ? ' dir' : '') + '"><span class="lead">' + icon(e.dir ? 'files' : 'file') + '</span>' +
            (e.dir ? '<span class="t" data-act="open" data-path="' + d + '" role="link" tabindex="0">' + n + '</span>' :
                '<a class="t" href="' + esc(fileUrl(p)) + '" target="_blank" rel="noopener">' + n + '</a>') +
            '<span class="r">' + (e.dir ? 'Folder' : fmtSize(e.size)) + '<span class="mob"> · ' + fmtDate(e.mtime) + '</span></span>' +
            '<span class="r">' + fmtDate(e.mtime) + '</span><span class="acts">' + acts + '</span></div>';
    }).join('');
    if (path !== '/') {
        var up = path.replace(/\/[^\/]*$/, '') || '/';
        rows = '<div class="row dir"><span class="lead">' + icon('up') + '</span><span class="t" data-act="open" data-path="' + esc(up) +
            '" role="link" tabindex="0">..</span><span class="r"></span><span class="r"></span><span></span></div>' + rows;
    }
    setHTML(vb, html + (ents.length || path !== '/' ? '<div class="list files"><div class="row head"><span></span><span>Name</span>' +
        '<span class="r">Size</span><span class="r">Modified</span><span></span></div>' + rows + '</div>' : '') +
        (ents.length ? '' : '<div class="empty" style="margin-top:8px"><p>This folder is empty.</p><p class="dim">Upload files here as they are, without conversion.</p></div>'));
}

/* ---- dispositivo */

function loadWifi() {
    api('GET', 'wifi').then(function (w) {
        S.wifi = w;
        renderParts();
    }, function () {});
}

function renderDevice(vh, vb) {
    setHTML(vh, header('Device'));
    var info = S.info;
    if (!info) {
        setHTML(vb, '<div class="loading">Connecting to Nucleo…</div>');
        return;
    }
    var net = info.net || {}, sd = info.sd || {};
    /* spazio libero in cifre a punti, nell'unita' giusta (MB sotto 1 GB) */
    var gb = sd.free >= 1e9, freeNum = !sd.total ? '0' : gb ?
        (sd.free / 1e9 < 10 ? (sd.free / 1e9).toFixed(1) : String(Math.round(sd.free / 1e9))) : String(Math.round(sd.free / 1e6));
    /* nell'emulatore l'indirizzo della scheda non si raggiunge dal computer: vale quello aperto ora */
    var openAt = net.mode === 'eth' ? location.origin + '/' : 'http://' + (net.ip || '') + '/';
    var tiles = '<div class="tiles">' +
        '<div class="tile"><span class="label">Device</span>' + dot(info.name || 'Nucleo', { cls: 'big' }) +
        '<p class="kv">Firmware <b>' + esc(info.fw || '') + '</b></p>' +
        (info.screen ? '<p class="kv">Screen <b>' + info.screen.w + ' × ' + info.screen.h + '</b></p>' : '') + '</div>' +
        '<div class="tile"><span class="label">Network</span>' + dot(net.ip || '', { cls: 'big sm' }) +
        '<p class="kv">' + esc(netName(net)) + '</p><p class="kv">Open <b>' + esc(openAt) + '</b>' + (net.mode === 'eth' ? ' (the emulator forwards it to the device).' : ' on any phone or computer on this network.') + '</p></div>' +
        '<div class="tile"><span class="label">Storage</span>' + (sd.state === 'ready' ?
            dot(freeNum, { cls: 'big', ghost: true }) + '<p class="kv"><b>' + (gb ? 'GB' : 'MB') + ' free</b> of ' + fmtSize(sd.total) + '</p>' :
            '<p class="kv"><b>' + (sd.state === 'pending' ? 'Preparing the card…' : 'No microSD card') + '</b></p>') + '</div>' +
        '</div>';
    var w = S.wifi;
    var saved = w ? (w.ssid ? '<div class="saved">' + icon('wifi') + '<span>Saved network: <b>' + esc(w.ssid) + '</b></span>' +
        '<button class="btn ghost" data-act="forget">Forget</button></div>' :
        '<div class="saved dim">No home network saved: Nucleo makes its own Wi-Fi when you start Sync.</div>') : '';
    var wifi = '<div class="tile wide" id="wifi-tile"><span class="label">Home Wi-Fi</span>' +
        '<p>Save your home network and <b>Nucleo will join it the next time you start Sync</b>, instead of making its own Wi-Fi. ' +
        'It shows its new address on its screen: open that address from any device on your network.</p>' +
        '<div id="wifi-saved">' + saved + '</div>' +
        '<form class="wifi-form" id="wifi-form" autocomplete="off"><label>Network name (SSID)<input class="in" name="ssid" maxlength="32" ' +
        'autocapitalize="off" autocorrect="off" spellcheck="false" required></label><label>Password<span class="pw"><input class="in" ' +
        'name="password" type="password" maxlength="63" autocomplete="new-password"><button type="button" data-act="pw">Show</button></span></label>' +
        '<button class="btn primary" type="submit">Save</button></form></div>';
    var about = '<div class="tile wide about"><span class="label">About</span><p>Nucleo Sync converts everything in this browser: ' +
        'music to MP3 at 128 kbit/s, videos to 320×176 MJPEG at 30 fps with MP3 audio, photos to JPEG sized for the screen. ' +
        'Files go straight from this browser to Nucleo over your local network.</p><p>MP3 encoding by <a href="http://lame.sourceforge.net" ' +
        'target="_blank" rel="noopener">LAME</a> (lamejs port, LGPL). Typeface Space Grotesk (SIL Open Font License).</p></div>';
    /* il modulo non si ridisegna mentre lo si compila */
    var tilesEl = $('#dev-tiles', vb);
    if (!tilesEl) {
        vb.innerHTML = '<div id="dev-tiles"></div><div id="dev-wifi" style="margin-top:10px"></div><div id="dev-about" style="margin-top:10px"></div>';
        tilesEl = $('#dev-tiles', vb);
    }
    setHTML(tilesEl, tiles);
    if (!S.wifiDirty || !$('#wifi-form')) {
        setHTML($('#dev-wifi'), wifi);
    } else {
        setHTML($('#wifi-saved'), saved);
    }
    setHTML($('#dev-about'), about);
}

/* ------------------------------------------------------------------ coda */

function qEl(kind) {
    if (!S.qEls[kind]) {
        var d = document.createElement('section');
        d.className = 'queue';
        d.hidden = true;
        d.innerHTML = '<div class="queue-h"><span class="label"></span><button class="btn ghost" data-act="qclear" hidden>Clear finished</button></div><div class="qlist"></div>';
        S.qEls[kind] = d;
    }
    return S.qEls[kind];
}

function updQueueHead(kind) {
    var d = qEl(kind), items = S.queue.filter(function (x) { return x.kind === kind; });
    d.hidden = !items.length;
    var fin = items.filter(function (x) { return x.state === 'done' || x.state === 'err'; }).length;
    $('.label', d).textContent = (kind === 'files' ? 'Uploads' : 'Queue') + ' · ' + items.length;
    $('[data-act=qclear]', d).hidden = !fin;
}

function kindOf(f) {
    var ext = (f.name.split('.').pop() || '').toLowerCase(), t = f.type || '';
    if (/^(jpe?g|png|gif|webp|heic|heif|avif|bmp|tiff?)$/.test(ext)) {
        return 'photos';
    }
    if (/^(mp3|m4a|aac|flac|ogg|oga|opus|wav|aiff?|caf|wma|weba|mka|alac)$/.test(ext)) {
        return 'music';
    }
    if (/^(mp4|m4v|mov|webm|mkv|avi|3gp|ogv|wmv)$/.test(ext)) {
        return 'videos';
    }
    return t.indexOf('image/') === 0 ? 'photos' : t.indexOf('audio/') === 0 ? 'music' : t.indexOf('video/') === 0 ? 'videos' : null;
}

function itemLabel(it) {
    return it.kind === 'music' ? it.title || 'Untitled' : it.kind === 'videos' ? it.title || 'Untitled' : it.name || it.file.name;
}

function addFiles(files, view, picked) {
    files = Array.prototype.slice.call(files || []);
    if (!files.length) {
        return;
    }
    var counts = {}, rejected = [];
    files.forEach(function (f) {
        var kind = view === 'files' ? 'files' : picked && KINDS[view].folder ? view : kindOf(f);
        if (!kind) {
            rejected.push(f.name);
            return;
        }
        addItem(f, kind);
        counts[kind] = (counts[kind] || 0) + 1;
    });
    if (rejected.length) {
        toast((rejected.length === 1 ? '“' + rejected[0] + '” is not' : rejected.length + ' files are not') +
            ' music, video or photos. Use Files to copy other files as they are.', true);
    }
    var elsewhere = Object.keys(counts).filter(function (k) { return k !== view; });
    if (elsewhere.length) {
        toast('Added ' + elsewhere.map(function (k) { return plural(counts[k], KINDS[k].one) + ' to ' + KINDS[k].label; }).join(', '));
    }
    updChrome();
    pump();
}

function addItem(f, kind) {
    var it = { id: S.nextId++, kind: kind, file: f, state: kind === 'files' ? 'ready' : 'wait', frac: 0, title: '', artist: '',
               name: '', edited: false, folder: kind === 'files' ? S.route.path : null, outSize: kind === 'files' ? f.size : 0 };
    var parts = NC.splitExt(f.name);
    if (kind === 'music') {
        var t = NC.nameTags(f.name);
        it.title = t.title;
        it.artist = t.artist;
        NC.probeMedia(f).then(function (p) {
            if (!it.edited && (p.title || p.artist)) {
                it.title = p.title || it.title;
                it.artist = p.artist || it.artist;
                syncFields(it);
            }
        }, function () {});
    } else if (kind === 'videos') {
        it.title = parts.base.replace(/_/g, ' ').replace(/\s+/g, ' ').trim() || 'Untitled';
    } else if (kind === 'photos') {
        it.name = parts.base.trim() || 'Photo';
    } else {
        it.name = f.name;
    }
    S.queue.push(it);
    it.el = buildItem(it);
    $('.qlist', qEl(kind)).appendChild(it.el);
    updItem(it);
    updQueueHead(kind);
    return it;
}

function buildItem(it) {
    var el = document.createElement('div');
    el.className = 'qi';
    el.dataset.id = it.id;
    var fields;
    if (it.kind === 'music') {
        fields = '<div class="fields"><input class="in" data-f="title" placeholder="Title" aria-label="Title" maxlength="200">' +
            '<input class="in" data-f="artist" placeholder="Artist" aria-label="Artist" maxlength="200"></div>';
    } else if (it.kind === 'files') {
        fields = '<div class="fields one"><input class="in" disabled aria-label="File name"></div>';
    } else {
        fields = '<div class="fields one"><input class="in" data-f="' + (it.kind === 'videos' ? 'title' : 'name') + '" placeholder="' +
            (it.kind === 'videos' ? 'Title' : 'Name') + '" aria-label="' + (it.kind === 'videos' ? 'Title' : 'Name') + '" maxlength="200"></div>';
    }
    el.innerHTML = '<div class="th">' + icon(it.kind === 'files' ? 'file' : it.kind) + '</div><div class="qb">' + fields +
        '<div class="src"></div><div class="st"></div><div class="bar"><i></i></div></div>' +
        '<div class="qa"><button class="ib" data-act="qretry" title="Retry" hidden>' + icon('retry') + '</button>' +
        '<button class="ib" data-act="qdel" title="Remove">' + icon('close') + '</button></div>';
    $('.src', el).textContent = it.file.name + ' · ' + fmtSize(it.file.size) + (it.kind === 'files' ? ' → ' + it.folder : '');
    it.el = el;
    syncFields(it);
    return el;
}

function syncFields(it) {
    Array.prototype.forEach.call(it.el.querySelectorAll('input'), function (inp) {
        var f = inp.dataset.f, v = f ? it[f] : it.name;
        if (document.activeElement !== inp && inp.value !== v) {
            inp.value = v;
        }
    });
}

var updPending = {};

function updItem(it) {
    if (updPending[it.id]) {
        return;
    }
    updPending[it.id] = true;
    requestAnimationFrame(function () {
        delete updPending[it.id];
        drawItem(it);
    });
}

function drawItem(it) {
    var el = it.el, st = '', pct = 0, p = it.prog || {};
    el.className = 'qi ' + it.state;
    if (it.state === 'wait') {
        st = '<b>Waiting</b><span>to convert</span>';
    } else if (it.state === 'conv') {
        pct = Math.round((it.frac || 0) * 100);
        st = '<b>Converting</b>' + (it.prog ? '<span>' + pct + '%</span>' : '') + (p.total ? '<span class="note">' + p.frames + ' / ' + p.total + ' frames' +
            (p.audio < 1 ? ' · audio ' + Math.round(p.audio * 100) + '%' : '') + '</span>' : p.label ? '<span class="note">' + esc(p.label) + '</span>' : '');
    } else if (it.state === 'ready') {
        pct = 0;
        st = (it.warn ? '<span class="warn">' + esc(it.warn) + '</span>' : '<b>Ready</b>') + '<span>' + (it.outSize ? fmtSize(it.outSize) : '') + '</span>' +
            (it.note ? '<span class="note">' + esc(it.note) + '</span>' : '') +
            (!S.syncing && it.kind !== 'files' && !it.warn ? '<span class="note">· press Sync</span>' : '');
    } else if (it.state === 'up') {
        pct = Math.round((it.frac || 0) * 100);
        st = '<b>Uploading</b><span>' + pct + '%</span><span class="note">' + esc(it.upInfo || '') + '</span>';
    } else if (it.state === 'done') {
        pct = 100;
        st = '<b>On Nucleo</b><span class="note">' + esc(it.dest || '') + '</span>';
    } else if (it.state === 'err') {
        st = '<span>' + esc(it.msg || 'Failed') + '</span>';
    }
    setHTML($('.st', el), st);
    $('.bar i', el).style.width = pct + '%';
    $('.bar', el).style.visibility = it.state === 'conv' || it.state === 'up' || it.state === 'done' ? '' : 'hidden';
    $('[data-act=qretry]', el).hidden = !(it.state === 'err' || it.warn);
    $('[data-act=qdel]', el).title = it.state === 'conv' || it.state === 'up' ? 'Cancel' : 'Remove';
    var lock = it.state === 'up' || it.state === 'done';
    Array.prototype.forEach.call(el.querySelectorAll('input[data-f]'), function (i) { i.disabled = lock; });
}

function previewTo(it, canvas) {
    var now = Date.now();
    if (now - (it.pvAt || 0) < 250) {
        return;
    }
    it.pvAt = now;
    var th = $('.th', it.el), c = th.querySelector('canvas');
    if (!c) {
        th.innerHTML = '';
        c = document.createElement('canvas');
        c.width = 160;
        c.height = 88;
        th.appendChild(c);
    }
    c.getContext('2d').drawImage(canvas, 0, 0, 160, 88);
}

function convert(it) {
    it.ctrl = new AbortController();
    var o = {
        signal: it.ctrl.signal,
        onProgress: function (p) {
            it.prog = p;
            it.frac = p.frac;
            updItem(it);
        }
    };
    var p;
    if (it.kind === 'music') {
        p = NC.convertMusic(it.file, o);
    } else if (it.kind === 'videos') {
        o.onDraw = function (c) { previewTo(it, c); };
        p = NC.convertVideo(it.file, o);
    } else {
        p = NC.convertPhoto(it.file, o);
    }
    return p.then(function (r) {
        it.res = r;
        it.note = r.note || '';
        if (!it.edited) {
            if (it.kind === 'music') {
                it.title = r.title || it.title;
                it.artist = r.artist || it.artist;
            } else if (it.kind === 'videos' && r.title) {
                it.title = r.title;
            } else if (it.kind === 'photos') {
                it.name = r.name || it.name;
            }
            syncFields(it);
        }
        if (it.kind === 'music') {
            it.outSize = r.audio.size + 64;
        } else if (it.kind === 'videos') {
            it.outSize = r.frames.reduce(function (a, b) { return a + b.size; }, 0) + (r.audio ? r.audio.data.length : 0) + 4096;
        } else {
            it.outSize = r.blob.size;
            it.thumb = URL.createObjectURL(r.blob);
            $('.th', it.el).innerHTML = '<img alt="" src="' + it.thumb + '">';
        }
    });
}

/* Nome finale sulla scheda */
function target(it) {
    if (it.kind === 'files') {
        var p = NC.splitExt(it.file.name);
        return { folder: it.folder, base: NC.sanitizeName(p.base) || 'File', ext: safeExt(p.ext) };
    }
    var K = KINDS[it.kind], src = it.kind === 'photos' ? it.name : it.title;
    return { folder: K.folder, base: NC.sanitizeName(src) || (it.kind === 'photos' ? 'Photo' : 'Untitled'), ext: K.ext };
}

function outBlob(it) {
    if (it.kind === 'music') {
        return NC.buildMusic(it.res, it.title.trim() || 'Untitled', it.artist.trim());
    }
    if (it.kind === 'videos') {
        return NC.buildMp4(it.res, it.title.trim() || 'Untitled');
    }
    return it.kind === 'photos' ? it.res.blob : it.file;
}

/* Percorso libero: " (2)", " (3)"... rispetto al contenuto della cartella (FAT non distingue maiuscole) */
async function freePath(t, taken) {
    var names = {};
    try {
        var l = await api('GET', 'list', { path: t.folder });
        (l.entries || []).forEach(function (e) { names[e.name.toLowerCase()] = 1; });
    } catch (e) {
        if (e.status !== 404) {
            throw e;
        }
    }
    taken.forEach(function (n) { names[n] = 1; });
    var n = t.base + t.ext, i = 2;
    while (names[n.toLowerCase()]) {
        n = t.base + ' (' + i++ + ')' + t.ext;
    }
    return (t.folder === '/' ? '' : t.folder.replace(/\/$/, '')) + '/' + n;
}

function putFile(it, path, blob) {
    return new Promise(function (res, rej) {
        var x = new XMLHttpRequest(), t0 = Date.now(), last = Date.now();
        it.xhr = x;
        x.open('PUT', '/api/file' + query({ path: path }));
        x.upload.onprogress = function (e) {
            var total = e.total || blob.size, now = Date.now();
            last = now;
            it.frac = total ? e.loaded / total : 0;
            var rate = e.loaded / Math.max(0.001, (now - t0) / 1000);
            it.upInfo = fmtSize(e.loaded) + ' of ' + fmtSize(total) + (now - t0 > 1500 && rate > 0 ?
                ' · ' + fmtSize(rate) + '/s · ' + fmtDur((total - e.loaded) / rate) + ' left' : '');
            updItem(it);
        };
        /* niente progressi per 60 s: la connessione e' caduta */
        var watch = setInterval(function () {
            if (Date.now() - last > 60000) {
                x.abort();
                x.stalled = true;
            }
        }, 5000);
        var end = function (fn, v) {
            clearInterval(watch);
            it.xhr = null;
            fn(v);
        };
        x.onload = function () {
            var j = null;
            try {
                j = JSON.parse(x.responseText);
            } catch (e) {
                j = null;
            }
            if (x.status === 201 || x.status === 200) {
                end(res, j);
            } else {
                end(rej, httpErr(x.status, j && j.error || 'HTTP ' + x.status));
            }
        };
        x.onerror = function () { end(rej, httpErr(0, "Can't reach Nucleo")); };
        x.onabort = function () { end(rej, x.stalled ? httpErr(0, 'The upload stalled') : httpErr(-1, 'Stopped')); };
        x.send(blob);
    });
}

async function upload(it) {
    S.uploading = it;
    it.state = 'up';
    it.frac = 0;
    it.warn = '';
    it.upInfo = '';
    updItem(it);
    updDock();
    var blob = null;
    try {
        blob = outBlob(it);
        if (S.info && S.info.sd && blob.size > S.info.sd.free) {
            throw httpErr(507, 'Not enough space on the card');
        }
        var t = target(it), taken = [], path;
        for (var attempt = 0; ; attempt++) {
            path = await freePath(t, taken);
            try {
                await putFile(it, path, blob);
                break;
            } catch (e) {
                if (e.status === 409 && attempt < 8) {
                    taken.push(path.split('/').pop().toLowerCase());
                } else if (e.status === 503 && attempt < 5) {
                    await sleep(1500);
                } else {
                    throw e;
                }
            }
            if (S.queue.indexOf(it) < 0) {
                return;
            }
        }
        it.dest = path;
        it.state = 'done';
        it.frac = 1;
        it.res = null;
        if (it.kind !== 'files') {
            S.syncDone++;
        }
        expect(path, true);
        loadLibrary(1200);
        refreshInfo();
        if (S.route.view === 'files' && S.route.path === (path.replace(/\/[^\/]*$/, '') || '/')) {
            loadFiles(S.route.path);
        }
        setTimeout(function () { dropItem(it, true); }, 2500);
    } catch (e) {
        if (S.queue.indexOf(it) < 0) {
            return;
        }
        it.state = 'ready';
        if (e.status === -1) {
            it.warn = '';
        } else if (e.status === 0) {
            it.warn = e.message;
            S.syncing = false;
            /* un rifiuto anticipato (scheda piena) puo' arrivare come connessione interrotta */
            refreshInfo().then(function () {
                if (S.online && S.info && S.info.sd && blob && blob.size > S.info.sd.free) {
                    it.warn = 'Card full';
                    updItem(it);
                }
            });
        } else if (e.status === 507) {
            it.warn = 'Card full';
            S.syncing = false;
            toast('The card is full. Delete something on Nucleo to make room.', true);
            refreshInfo();
        } else {
            it.state = 'err';
            it.msg = 'Upload failed: ' + e.message;
        }
    } finally {
        if (S.uploading === it) {
            S.uploading = null;
        }
        updItem(it);
        updQueueHead(it.kind);
        updChrome();
        pump();
    }
}

function pump() {
    /* due corsie di conversione: i video (lunghi) non bloccano musica e foto */
    ['videos', 'other'].forEach(function (lane) {
        if (S.lanes[lane]) {
            return;
        }
        var it = S.queue.find(function (x) { return x.state === 'wait' && (x.kind === 'videos') === (lane === 'videos'); });
        if (!it) {
            return;
        }
        S.lanes[lane] = it;
        it.state = 'conv';
        it.frac = 0;
        updItem(it);
        convert(it).then(function () {
            it.state = 'ready';
        }, function (e) {
            if (e.code !== 'canceled') {
                it.state = 'err';
                it.msg = e.message || String(e);
                if (window.console) {
                    console.warn('Nucleo Sync: conversion failed', it.file.name, e);
                }
            }
        }).then(function () {
            S.lanes[lane] = null;
            updItem(it);
            updQueueHead(it.kind);
            updChrome();
            pump();
        });
    });
    if (!S.uploading && S.online && sdReady()) {
        var up = S.queue.find(function (x) { return x.state === 'ready' && !x.warn && (x.kind === 'files' || S.syncing); });
        if (up) {
            upload(up);
        } else if (S.syncing && !S.queue.some(function (x) {
            return x.kind !== 'files' && (x.state === 'wait' || x.state === 'conv' || x.state === 'ready' && !x.warn);
        })) {
            S.syncing = false;
            var failed = S.queue.filter(function (x) { return x.kind !== 'files' && (x.state === 'err' || x.warn); }).length;
            toast(failed ? 'Sync finished: ' + plural(failed, 'item') + ' could not be copied' : 'Sync complete', !!failed);
            S.queue.forEach(updItem);
        }
    }
    updDock();
}

function toggleSync() {
    if (S.syncing) {
        S.syncing = false;
        if (S.uploading && S.uploading.xhr) {
            S.uploading.xhr.abort();
        }
    } else {
        S.queue.forEach(function (x) {
            if (x.warn) {
                x.warn = '';
                updItem(x);
            }
        });
        S.syncing = true;
        S.syncDone = 0;
        S.syncTotal = S.queue.filter(function (x) { return x.kind !== 'files' && x.state !== 'done' && x.state !== 'err'; }).length;
    }
    S.queue.forEach(updItem);
    pump();
}

function dropItem(it, fade) {
    var i = S.queue.indexOf(it);
    if (i < 0) {
        return;
    }
    if (it.ctrl) {
        it.ctrl.abort();
    }
    if (it.xhr) {
        it.xhr.abort();
    }
    S.queue.splice(i, 1);
    it.res = null;
    if (it.thumb) {
        URL.revokeObjectURL(it.thumb);
    }
    var done = function () {
        it.el.remove();
        updQueueHead(it.kind);
    };
    if (fade) {
        it.el.classList.add('gone');
        setTimeout(done, 400);
    } else {
        done();
    }
    if (S.syncing && it.kind !== 'files' && it.state !== 'done') {
        S.syncTotal = Math.max(S.syncDone, S.syncTotal - 1);
    }
    updChrome();
    pump();
}

function itemOf(el) {
    var id = +el.closest('.qi').dataset.id;
    return S.queue.find(function (x) { return x.id === id; });
}

/* ------------------------------------------------------------------ finestre e avvisi */

function toast(msg, err) {
    var t = document.createElement('div');
    t.className = 'toast' + (err ? ' err' : '');
    t.setAttribute('role', err ? 'alert' : 'status');
    t.textContent = msg;
    $('#toasts').appendChild(t);
    setTimeout(function () { t.remove(); }, err ? 7000 : 3500);
}

var modalKey = null;

function closeModal() {
    var m = $('#modal');
    m.hidden = true;
    m.innerHTML = '';
    m.onclick = null;
    if (modalKey) {
        document.removeEventListener('keydown', modalKey);
        modalKey = null;
    }
}

function modal(o) {
    return new Promise(function (resolve) {
        var m = $('#modal');
        closeModal();
        m.innerHTML = '<div class="dlg" role="dialog" aria-modal="true"><h2>' + esc(o.title) + '</h2>' + (o.text ? '<p>' + esc(o.text) + '</p>' : '') +
            (o.input != null ? '<input class="in" id="m-in" autocapitalize="off" spellcheck="false">' : '') +
            '<div class="acts"><button class="btn ghost" data-m="0">Cancel</button><button class="btn ' + (o.danger ? 'danger' : 'primary') +
            '" data-m="1">' + esc(o.ok || 'OK') + '</button></div></div>';
        m.hidden = false;
        var inp = $('#m-in', m);
        var done = function (v) {
            closeModal();
            resolve(v);
        };
        if (inp) {
            inp.value = o.input;
            inp.focus();
            var dotAt = o.input.lastIndexOf('.');
            inp.setSelectionRange(0, o.selectBase && dotAt > 0 ? dotAt : o.input.length);
        } else {
            $('[data-m="1"]', m).focus();
        }
        m.onclick = function (e) {
            var b = e.target.closest('[data-m]');
            if (b) {
                done(b.dataset.m === '1' ? (inp ? inp.value : true) : null);
            } else if (e.target === m) {
                done(null);
            }
        };
        modalKey = function (e) {
            if (e.key === 'Escape') {
                done(null);
            } else if (e.key === 'Enter' && inp && document.activeElement === inp) {
                e.preventDefault();
                done(inp.value);
            }
        };
        document.addEventListener('keydown', modalKey);
    });
}

function lightbox(path) {
    var list = (S.lib && S.lib.photos || []).map(function (p) { return p.path; }).sort(byName);
    var i = Math.max(0, list.indexOf(path)), m = $('#modal');
    var show = function () {
        var p = list[i], item = S.lib.photos.find(function (x) { return x.path === p; }) || {}, name = p.split('/').pop();
        m.innerHTML = '<div class="dlg lb" role="dialog" aria-modal="true" aria-label="' + esc(name) + '"><div class="lb-img">' +
            '<img alt="' + esc(name) + '" src="' + esc(fileUrl(p)) + '">' +
            (list.length > 1 ? '<button class="ib lb-nav prev" data-lb="-1" title="Previous">' + icon('left') + '</button>' +
                '<button class="ib lb-nav next" data-lb="1" title="Next">' + icon('right') + '</button>' : '') + '</div>' +
            '<div class="lb-foot"><span class="meta"><b>' + esc(name) + '</b> · ' + fmtSize(item.size) + ' · ' + (i + 1) + ' of ' + list.length + '</span>' +
            '<a class="btn" href="' + esc(fileUrl(p, true)) + '" download>' + icon('down') + 'Download</a>' +
            '<button class="btn" data-lb="del">' + icon('trash') + 'Delete</button><button class="btn ghost" data-lb="x">Close</button></div></div>';
    };
    closeModal();
    m.hidden = false;
    show();
    var step = function (d) {
        i = (i + d + list.length) % list.length;
        show();
    };
    m.onclick = function (e) {
        var b = e.target.closest('[data-lb]');
        if (!b) {
            if (e.target === m) {
                closeModal();
            }
            return;
        }
        var a = b.dataset.lb;
        if (a === 'x') {
            closeModal();
        } else if (a === 'del') {
            var p = list[i];
            closeModal();
            confirmDelete(p, p.split('/').pop(), false);
        } else {
            step(+a);
        }
    };
    modalKey = function (e) {
        if (e.key === 'Escape') {
            closeModal();
        } else if (e.key === 'ArrowLeft') {
            step(-1);
        } else if (e.key === 'ArrowRight') {
            step(1);
        }
    };
    document.addEventListener('keydown', modalKey);
}

/* ------------------------------------------------------------------ azioni sui file del dispositivo */

function dropFromLibrary(path) {
    if (!S.lib) {
        return;
    }
    ['music', 'video', 'photos'].forEach(function (k) {
        if (S.lib[k]) {
            S.lib[k] = S.lib[k].filter(function (x) { return x.path !== path && x.path.indexOf(path + '/') !== 0; });
        }
    });
}

async function confirmDelete(path, name, dir) {
    var ok = await modal(dir ? { title: 'Delete folder?', text: '“' + name + '” and everything inside it will be deleted from the card.', ok: 'Delete', danger: true } :
        { title: 'Delete from Nucleo?', text: '“' + name + '” will be deleted from the card.', ok: 'Delete', danger: true });
    if (!ok) {
        return;
    }
    try {
        await api('DELETE', 'file', dir ? { path: path, recursive: 1 } : { path: path });
        dropFromLibrary(path);
        expect(path, false);
        if (S.files.entries && S.files.path === (path.replace(/\/[^\/]*$/, '') || '/')) {
            S.files.entries = S.files.entries.filter(function (e) { return e.name !== path.split('/').pop(); });
        }
        renderParts();
        updChrome();
        toast('Deleted “' + name + '”');
        loadLibrary(1000);
        refreshInfo();
        if (S.route.view === 'files') {
            loadFiles(S.route.path);
        }
    } catch (e) {
        toast('Could not delete: ' + e.message, true);
    }
}

function safeExt(ext) {
    var e = NC.sanitizeName(ext.replace(/^\./, ''), 12).replace(/\s/g, '');
    return e ? '.' + e : '';
}

function cleanName(v) {
    var p = NC.splitExt(String(v || '').trim());
    var base = NC.sanitizeName(p.base);
    return base ? base + safeExt(p.ext) : NC.sanitizeName(v);
}

async function renameEntry(path, dir) {
    var name = path.split('/').pop(), parent = path.replace(/\/[^\/]*$/, '');
    var v = await modal({ title: dir ? 'Rename folder' : 'Rename file', input: name, ok: 'Rename', selectBase: !dir });
    if (v == null) {
        return;
    }
    v = dir ? NC.sanitizeName(v) : cleanName(v);
    if (!v || v === name) {
        return;
    }
    try {
        await api('POST', 'rename', { from: path, to: parent + '/' + v });
        expect(path, false);
        loadFiles(S.route.path);
        loadLibrary(1000);
    } catch (e) {
        toast(e.status === 409 ? 'Something called “' + v + '” is already there' : 'Could not rename: ' + e.message, true);
    }
}

async function makeDir() {
    var v = await modal({ title: 'New folder', input: 'New folder', ok: 'Create' });
    v = v == null ? '' : NC.sanitizeName(v);
    if (!v) {
        return;
    }
    var path = (S.route.path === '/' ? '' : S.route.path) + '/' + v;
    try {
        await api('POST', 'mkdir', { path: path });
        loadFiles(S.route.path);
    } catch (e) {
        toast(e.status === 409 ? '“' + v + '” already exists' : 'Could not create the folder: ' + e.message, true);
    }
}

async function saveWifi(form) {
    var ssid = form.ssid.value.trim(), pw = form.password.value;
    if (!ssid || new TextEncoder().encode(ssid).length > 32) {
        toast('The network name must be 1 to 32 characters', true);
        return;
    }
    if (pw && (pw.length < 8 || pw.length > 63)) {
        toast('Wi-Fi passwords are 8 to 63 characters (leave it empty for an open network)', true);
        return;
    }
    try {
        await api('POST', 'wifi', null, JSON.stringify({ ssid: ssid, password: pw }));
        S.wifi = { ssid: ssid, mode: S.wifi && S.wifi.mode };
        S.wifiDirty = false;
        form.reset();
        renderParts();
        toast('Saved. Nucleo will join “' + ssid + '” the next time you start Sync.');
    } catch (e) {
        toast('Could not save: ' + e.message, true);
    }
}

async function forgetWifi() {
    var ok = await modal({ title: 'Forget home Wi-Fi?', text: 'Nucleo will make its own Wi-Fi again the next time you start Sync.', ok: 'Forget', danger: true });
    if (!ok) {
        return;
    }
    try {
        await api('POST', 'wifi', null, JSON.stringify({ ssid: '', password: '' }));
        S.wifi = { ssid: '', mode: S.wifi && S.wifi.mode };
        renderParts();
        toast('Home Wi-Fi forgotten');
    } catch (e) {
        toast('Could not forget the network: ' + e.message, true);
    }
}

/* ------------------------------------------------------------------ Spotify: accesso OAuth (PKCE) per il dispositivo */

/*
 * Il browser fa solo i login e passa i token al dispositivo, che poi parla da solo con la Web API.
 * redirect_uri e' sempre un indirizzo di loopback (Spotify accetta solo HTTPS o 127.0.0.1): sull'emulatore
 * (app servita su http://127.0.0.1:8080) il browser torna direttamente qui; sul dispositivo vero atterra su
 * una pagina che non si carica e l'indirizzo si incolla nell'app. code_verifier e state restano in
 * localStorage fra un passo e l'altro. SHA-256 e' in JavaScript: crypto.subtle esiste solo nei contesti
 * sicuri e http://192.168.x.y non lo e'.
 */
var SPOT = {
    redirect: 'http://127.0.0.1:8080/',
    speakerRedirect: 'http://127.0.0.1:8080/login',
    speakerClient: '65b708073fc0480ea92a077233ca87bd',
    /* user-read-private serve a /v1/me per dire se l'account e' Premium; playlist-* e user-library-read alle
       playlist e ai brani salvati che Nucleo mostra */
    scopes: 'user-read-playback-state user-modify-playback-state user-read-currently-playing user-read-private ' +
        'playlist-read-private playlist-read-collaborative user-library-read',
    key: 'nucleoSpotifyPkce',
    emulator: location.origin === 'http://127.0.0.1:8080'
};
S.sp = null;
S.spErr = null;
S.spMsg = { remote: '', speaker: '' };
S.spBusy = { remote: false, speaker: false };
S.spClient = '';

var sha256 = (function () {
    var K = [], H0 = [], comp = {}, n = 0;
    for (var c = 2; n < 64; c++) {
        if (!comp[c]) {
            for (var i = 0; i < 313; i += c) {
                comp[i] = 1;
            }
            H0[n] = Math.pow(c, 1 / 2) * 4294967296 | 0;
            K[n++] = Math.pow(c, 1 / 3) * 4294967296 | 0;
        }
    }
    var rotr = function (x, r) { return x >>> r | x << 32 - r; };
    return function (bytes) {
        var l = bytes.length, len = (l + 9 + 63 >> 6) << 6, m = new Uint8Array(len), w = new Int32Array(64);
        m.set(bytes);
        m[l] = 0x80;
        var bits = l * 8, hi = Math.floor(bits / 4294967296);
        m[len - 8] = hi >>> 24; m[len - 7] = hi >>> 16 & 255; m[len - 6] = hi >>> 8 & 255; m[len - 5] = hi & 255;
        m[len - 4] = bits >>> 24 & 255; m[len - 3] = bits >>> 16 & 255; m[len - 2] = bits >>> 8 & 255; m[len - 1] = bits & 255;
        var h = H0.slice(0, 8);
        for (var o = 0; o < len; o += 64) {
            for (var j = 0; j < 64; j++) {
                if (j < 16) {
                    w[j] = m[o + 4 * j] << 24 | m[o + 4 * j + 1] << 16 | m[o + 4 * j + 2] << 8 | m[o + 4 * j + 3];
                } else {
                    var a15 = w[j - 15], a2 = w[j - 2];
                    w[j] = w[j - 16] + (rotr(a15, 7) ^ rotr(a15, 18) ^ a15 >>> 3) + w[j - 7] + (rotr(a2, 17) ^ rotr(a2, 19) ^ a2 >>> 10) | 0;
                }
            }
            var A = h[0], B = h[1], C = h[2], D = h[3], E = h[4], F = h[5], G = h[6], HH = h[7];
            for (j = 0; j < 64; j++) {
                var t1 = HH + (rotr(E, 6) ^ rotr(E, 11) ^ rotr(E, 25)) + (E & F ^ ~E & G) + K[j] + w[j] | 0;
                var t2 = (rotr(A, 2) ^ rotr(A, 13) ^ rotr(A, 22)) + (A & B ^ A & C ^ B & C) | 0;
                HH = G; G = F; F = E; E = D + t1 | 0; D = C; C = B; B = A; A = t1 + t2 | 0;
            }
            h[0] = h[0] + A | 0; h[1] = h[1] + B | 0; h[2] = h[2] + C | 0; h[3] = h[3] + D | 0;
            h[4] = h[4] + E | 0; h[5] = h[5] + F | 0; h[6] = h[6] + G | 0; h[7] = h[7] + HH | 0;
        }
        var out = new Uint8Array(32);
        for (j = 0; j < 8; j++) {
            out[4 * j] = h[j] >>> 24; out[4 * j + 1] = h[j] >>> 16 & 255; out[4 * j + 2] = h[j] >>> 8 & 255; out[4 * j + 3] = h[j] & 255;
        }
        return out;
    };
})();

function b64url(bytes) {
    var s = '';
    for (var i = 0; i < bytes.length; i++) {
        s += String.fromCharCode(bytes[i]);
    }
    return btoa(s).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
}

/* Stringa casuale dell'alfabeto non riservato (RFC 7636: 43-128 caratteri per il verifier) */
function randomString(n) {
    var abc = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_', r = new Uint8Array(n), s = '';
    crypto.getRandomValues(r);
    for (var i = 0; i < n; i++) {
        s += abc[r[i] & 63];
    }
    return s;
}

function pkceChallenge(verifier) {
    return b64url(sha256(new TextEncoder().encode(verifier)));
}

/* Basi degli indirizzi di Spotify; le prove le sostituiscono con il finto Spotify di websim */
function spBase() {
    var t = null;
    try {
        t = JSON.parse(localStorage.getItem('nucleoSpotifyTest') || 'null');
    } catch (e) {
        t = null;
    }
    return { accounts: t && t.accounts || 'https://accounts.spotify.com', api: t && t.api || 'https://api.spotify.com' };
}

function loadAttempts() {
    var a = {};
    try {
        a = JSON.parse(localStorage.getItem(SPOT.key) || '{}') || {};
    } catch (e) {
        a = {};
    }
    var now = Date.now();
    Object.keys(a).forEach(function (k) {
        if (!a[k] || now - a[k].t > 3600000) {
            delete a[k];
        }
    });
    return a;
}

function saveAttempts(a) {
    var keys = Object.keys(a).sort(function (x, y) { return a[y].t - a[x].t; });
    keys.slice(8).forEach(function (k) { delete a[k]; });
    try {
        localStorage.setItem(SPOT.key, JSON.stringify(a));
    } catch (e) {
        /* niente localStorage (navigazione privata molto vecchia): il login non puo' riprendere */
    }
}

function pendingAttempt(kind) {
    var a = loadAttempts();
    return Object.keys(a).some(function (k) { return a[k].kind === kind; });
}

/* Nuovo tentativo di login: salva verifier e state, restituisce l'indirizzo di /authorize */
function authUrl(kind, clientId) {
    var att = { kind: kind, client_id: clientId, verifier: randomString(64), t: Date.now(),
                redirect_uri: kind === 'speaker' ? SPOT.speakerRedirect : SPOT.redirect };
    var state = randomString(24), all = loadAttempts();
    all[state] = att;
    saveAttempts(all);
    var q = { client_id: clientId, response_type: 'code', redirect_uri: att.redirect_uri, code_challenge_method: 'S256',
              code_challenge: pkceChallenge(att.verifier), state: state, scope: kind === 'speaker' ? 'streaming' : SPOT.scopes };
    return spBase().accounts + '/authorize' + query(q);
}

/* Indirizzo incollato -> { code, state } (o errore leggibile) */
function parseRedirect(text) {
    var s = String(text || '').trim().replace(/\s+/g, '');
    if (!s) {
        throw new Error('Paste the address of the page you landed on first.');
    }
    if (!/^[a-z][a-z0-9+.\-]*:\/\//i.test(s)) {
        s = 'http://' + s.replace(/^\/+/, '');
    }
    var u;
    try {
        u = new URL(s);
    } catch (e) {
        throw new Error("That doesn't look like a web address.");
    }
    var p = u.searchParams;
    if (!p.get('code') && !p.get('error') && u.hash.indexOf('code=') >= 0) {
        p = new URLSearchParams(u.hash.slice(1));
    }
    if (p.get('error')) {
        throw new Error(p.get('error') === 'access_denied' ? 'The login was cancelled on Spotify.' :
            'Spotify reported an error: ' + p.get('error') + '.');
    }
    if (!p.get('code')) {
        throw new Error('That address has no login code in it. Copy the full address of the page you landed on (it starts with http://127.0.0.1:8080/ and contains ?code=).');
    }
    return { code: p.get('code'), state: p.get('state') || '', path: u.pathname, host: u.host };
}

function spErr(msg) {
    return new Error(msg);
}

async function spPostForm(url, form) {
    var r;
    try {
        r = await fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/x-www-form-urlencoded' }, body: query(form).slice(1) });
    } catch (e) {
        throw spErr("Couldn't reach Spotify. Logging in needs internet on this phone or computer.");
    }
    var j = null;
    try {
        j = await r.json();
    } catch (e) {
        j = null;
    }
    if (!r.ok) {
        var code = j && j.error, d = j && j.error_description || '';
        throw spErr(code === 'invalid_grant' ? 'Spotify refused the login code (' + (d || 'expired or already used') + '). Log in again.' :
            code === 'invalid_client' ? "Spotify doesn't accept this Client ID (" + (d || 'invalid client') + ').' :
            'Spotify refused the login: ' + (d || code || 'HTTP ' + r.status) + '.');
    }
    return j;
}

/*
 * Profilo (nome e Premium). Solo cosmetico: un 429 (troppe richieste, frequente con i client molto
 * usati) si riprova una volta dopo l'attesa indicata da Spotify, poi il login prosegue senza nome.
 * Solo il 403 (account non abilitato nell'app sviluppatore) ferma il login.
 */
async function spMe(token) {
    for (var attempt = 0; attempt < 2; attempt++) {
        var r;
        try {
            r = await fetch(spBase().api + '/v1/me', { headers: { Authorization: 'Bearer ' + token } });
        } catch (e) {
            return null;
        }
        if (r.status === 403) {
            throw spErr("Spotify didn't let this account use the app. While a Spotify app is in development mode, add the email of the Spotify account you log in with under User Management in the app's settings.");
        }
        if (r.ok) {
            try {
                return await r.json();
            } catch (e) {
                return null;
            }
        }
        if (r.status !== 429 || attempt) {
            return null;
        }
        var wait = Math.min(3, Math.max(1, parseInt(r.headers.get('Retry-After') || '1', 10) || 1));
        await new Promise(function (ok) { setTimeout(ok, wait * 1000); });
    }
    return null;
}

async function spFinish(code, state) {
    var all = loadAttempts(), att = all[state];
    if (!att) {
        var mine = Object.keys(all);
        /* senza state (indirizzo tagliato) va bene solo se c'e' un unico tentativo in corso */
        if (!state && mine.length === 1) {
            state = mine[0];
            att = all[state];
        } else {
            throw spErr('This address belongs to an older or different login. Press the login button again and paste the new address.');
        }
    }
    var kind = att.kind;
    S.spBusy[kind] = true;
    S.spMsg[kind] = '';
    renderParts();
    try {
        var tok = await spPostForm(spBase().accounts + '/api/token', {
            grant_type: 'authorization_code', code: code, redirect_uri: att.redirect_uri, client_id: att.client_id,
            code_verifier: att.verifier
        });
        delete all[state];
        saveAttempts(all);
        /* il nome serve solo da mostrare: se Spotify non lo da' subito, lo recupera Nucleo piu' tardi */
        var me = kind === 'remote' ? await spMe(tok.access_token) : null;
        var user = me ? me.display_name || me.id || '' : '';
        if (kind === 'remote') {
            if (!tok.refresh_token) {
                throw spErr('Spotify did not return a refresh token.');
            }
            await api('POST', 'spotify', null, JSON.stringify({ client_id: att.client_id, refresh_token: tok.refresh_token, user: user, product: me && me.product || '' }));
            try {
                localStorage.setItem('nucleoSpotifyClient', att.client_id);
            } catch (e) {
                /* facoltativo */
            }
            toast('Nucleo is logged in to Spotify' + (user ? ' as ' + user : ''));
        } else {
            await api('POST', 'spotify/speaker', null, JSON.stringify({ access_token: tok.access_token, user: user }));
            toast('Speaker logged in');
        }
        await loadSpotify();
    } catch (e) {
        if (e.status === 404) {
            e.message = 'This Nucleo firmware has no Spotify support.';
        }
        S.spMsg[kind] = e.message;
        throw e;
    } finally {
        S.spBusy[kind] = false;
        renderParts();
    }
}

/* Ritorno diretto da Spotify (emulatore): ?code=...&state=... nell'indirizzo, anche su /login */
function spAutoFinish() {
    var q = new URLSearchParams(location.search);
    if (!q.get('code') && !q.get('error')) {
        return;
    }
    var att = loadAttempts()[q.get('state') || ''];
    var kind = att ? att.kind : location.pathname === '/login' ? 'speaker' : 'remote';
    history.replaceState(null, '', '/#/spotify');
    if (q.get('error')) {
        S.spMsg[kind] = q.get('error') === 'access_denied' ? 'The login was cancelled on Spotify.' : 'Spotify reported an error: ' + q.get('error') + '.';
        return;
    }
    spFinish(q.get('code'), q.get('state') || '').catch(function () { renderParts(); });
}

var spTimer = 0;

function loadSpotify() {
    return api('GET', 'spotify').then(function (j) {
        S.sp = j || {};
        S.spErr = null;
        if (!S.spClient && S.sp.client_id) {
            S.spClient = S.sp.client_id;
        }
        renderParts();
    }, function (e) {
        S.spErr = e;
        renderParts();
    });
}

function spPoll(on) {
    clearInterval(spTimer);
    spTimer = 0;
    if (on) {
        loadSpotify();
        spTimer = setInterval(function () {
            if (!document.hidden) {
                loadSpotify();
            }
        }, 3000);
    }
}

function pasteBox(kind) {
    var where = kind === 'speaker' ? SPOT.speakerRedirect : SPOT.redirect;
    return '<div class="paste"><p><b>Almost done.</b> After you approve, your browser opens <code>' + esc(where) + '?code=…</code> ' +
        "and that page doesn't load: this is expected. Copy that page's full address and paste it here.</p>" +
        '<div class="sp-row"><input class="in" id="sp-paste-' + kind + '" placeholder="' + esc(where) + '?code=…" ' +
        'autocapitalize="off" autocorrect="off" spellcheck="false" autocomplete="off">' +
        '<button class="btn primary" data-act="sp-finish" data-kind="' + kind + '">Finish</button></div></div>';
}

function speakerState(sk) {
    if (!sk.enabled) {
        return 'Not available in this Nucleo firmware: the speaker receiver (cspot) is not built in';
    }
    return { off: 'Off', connecting: 'Connecting to Spotify…', ready: 'Ready: pick “' + (S.info && S.info.name || 'Nucleo') +
             '” as the device in the Spotify app', playing: 'Playing', failed: 'Failed' }[sk.state] || sk.state || '';
}

function renderSpotify(vh, vb) {
    setHTML(vh, header('Spotify') + '<div class="sub">Control Spotify from Nucleo. This browser only does the login and hands it to Nucleo.</div>');
    var sp = S.sp;
    if (!sp) {
        vb._spKey = '';
        setHTML(vb, S.spErr ? '<div class="empty"><p>' + (S.spErr.status === 404 ? 'This Nucleo firmware has no Spotify support.' :
            'Could not read the Spotify settings: ' + esc(S.spErr.message)) + '</p></div>' : '<div class="loading">Loading…</div>');
        return;
    }
    var sk = sp.speaker || {}, ap = !!(S.info && S.info.net && S.info.net.mode === 'ap');
    var pr = !SPOT.emulator && pendingAttempt('remote'), ps = !SPOT.emulator && pendingAttempt('speaker');
    var key = JSON.stringify([!!sp.logged_in, sp.user, !!sk.logged_in, sk.user, !!sk.enabled, ap, pr, ps]);
    if (vb._spKey !== key) {
        vb._spKey = key;
        vb._h = null;
        var net = ap && !(sp.logged_in && sk.logged_in) ? '<div class="note-card"><b>Logging in needs internet.</b> Nucleo is running its own Wi-Fi, so this phone or computer ' +
            'probably has no internet right now. Save your home Wi-Fi in <a href="' + hashOf('device') + '">Device</a>, start Sync again on ' +
            'Nucleo, then log in from here.</div>' : '';
        var remote = '<div class="tile wide sp"><div class="tile-h"><span class="label">Spotify remote</span><span class="chip">Official</span></div>' +
            "<p>See what's playing on your Spotify account and control it from Nucleo: play, pause, skip, volume and the device that plays. " +
            'It uses your own free Spotify developer app.</p>';
        if (sp.logged_in) {
            remote += '<div class="who"><span>' + (sp.user ? 'Logged in as <b>' + esc(sp.user) + '</b>' : 'Logged in') + '</span>' +
                '<button class="btn" data-act="sp-logout">Log out</button></div><div class="sp-st" id="sp-r-st"></div>';
        } else {
            remote += '<ol class="steps">' +
                '<li><i>' + dot('1', { h: 14 }) + '</i><div>Create a free app at <a href="https://developer.spotify.com/dashboard" target="_blank" rel="noopener">' +
                'developer.spotify.com/dashboard</a>: any name and description, and tick <b>Web API</b>.</div></li>' +
                '<li><i>' + dot('2', { h: 14 }) + '</i><div>In the app’s settings add this <b>Redirect URI</b>, exactly as written: ' +
                '<span class="uri"><code>' + SPOT.redirect + '</code><button class="btn ghost sm" data-act="copy" data-text="' + SPOT.redirect + '">Copy</button></span></div></li>' +
                '<li><i>' + dot('3', { h: 14 }) + '</i><div>Paste the app’s <b>Client ID</b> here and log in.' +
                '<div class="sp-row"><input class="in" id="sp-client" placeholder="Client ID (32 characters)" maxlength="40" ' +
                'autocapitalize="off" autocorrect="off" spellcheck="false" autocomplete="off" value="' + esc(S.spClient) + '">' +
                '<a class="btn primary" href="#/spotify" target="_blank" rel="noopener" data-act="sp-login" data-kind="remote">Log in with Spotify</a></div></div></li></ol>' +
                '<p class="dim small">Spotify Premium is needed to control playback.</p>' + (pr ? pasteBox('remote') : '');
        }
        remote += '<div class="sp-msg" id="sp-r-msg" role="alert"></div></div>';
        var speaker = '<div class="tile wide sp"><div class="tile-h"><span class="label">Spotify speaker</span><span class="chip warn">Experimental</span></div>' +
            '<p>Makes Nucleo a speaker you can pick in the Spotify app. Spotify is phasing out unofficial speakers: it plays only for accounts ' +
            'that recently used one, otherwise Nucleo logs in but stays silent.</p>';
        if (!sk.enabled) {
            /* il ricevitore non e' nel firmware: niente login che non porterebbe da nessuna parte */
            speaker += '<div class="sp-st" id="sp-s-st"></div>';
        } else if (sk.logged_in) {
            speaker += '<div class="who"><span>' + (sk.user ? 'Speaker logged in as <b>' + esc(sk.user) + '</b>' : 'Speaker logged in') + '</span>' +
                '<button class="btn" data-act="sp-forget">Forget</button></div><div class="sp-st" id="sp-s-st"></div>';
        } else {
            speaker += '<div class="sp-row"><a class="btn" href="#/spotify" target="_blank" rel="noopener" data-act="sp-login" data-kind="speaker">' +
                'Log in the speaker</a></div><div class="sp-st" id="sp-s-st"></div>' + (ps ? pasteBox('speaker') : '');
        }
        speaker += '<div class="sp-msg" id="sp-s-msg" role="alert"></div></div>';
        vb.innerHTML = net + remote + speaker;
    }
    /* parti che cambiano a ogni lettura dello stato */
    var rst = $('#sp-r-st', vb);
    if (rst) {
        setHTML(rst, (sp.online ? '<span class="ok-dot"></span>Nucleo is connected to Spotify' :
            '<span class="off-dot"></span>' + esc(sp.error || 'Nucleo is not connected to Spotify right now')) +
            (sp.product && sp.product !== 'premium' ? '<div class="warn-line">This is a Spotify ' + esc(sp.product) +
                ' account: Spotify Premium is needed to control playback.</div>' : ''));
    }
    var sst = $('#sp-s-st', vb);
    if (sst) {
        setHTML(sst, sk.logged_in || sk.state === 'failed' || !sk.enabled ? '<span class="' + (sk.state === 'ready' || sk.state === 'playing' ? 'ok-dot' : 'off-dot') +
            '"></span>' + esc(speakerState(sk)) + (sk.error && sk.enabled ? ': ' + esc(sk.error) : '') : '');
    }
    setHTML($('#sp-r-msg', vb), S.spBusy.remote ? '<span class="busy">Logging in…</span>' : esc(S.spMsg.remote));
    setHTML($('#sp-s-msg', vb), S.spBusy.speaker ? '<span class="busy">Logging in…</span>' : esc(S.spMsg.speaker));
}

function spLogin(a, e) {
    var kind = a.dataset.kind, id = kind === 'speaker' ? SPOT.speakerClient : (S.spClient || '').trim();
    if (!/^[0-9a-f]{32}$/i.test(id)) {
        e.preventDefault();
        S.spMsg.remote = 'Paste the Client ID of your Spotify app first: 32 letters and digits, from the app’s settings page.';
        renderParts();
        return;
    }
    S.spMsg[kind] = '';
    /* l'indirizzo si scrive qui, prima che il link si apra: niente popup bloccati */
    a.href = authUrl(kind, id.toLowerCase());
    setTimeout(renderParts, 300);
}

function spFinishPasted(kind) {
    var inp = $('#sp-paste-' + kind), r;
    try {
        r = parseRedirect(inp && inp.value);
    } catch (e) {
        S.spMsg[kind] = e.message;
        renderParts();
        return;
    }
    spFinish(r.code, r.state).then(function () {
        if (inp) {
            inp.value = '';
        }
    }, function (e) {
        var att = loadAttempts()[r.state];
        if (!att) {
            S.spMsg[kind] = e.message;
        }
        renderParts();
    });
}

async function spLogout(speaker) {
    var ok = await modal(speaker ? { title: 'Forget the speaker login?', text: 'Nucleo stops appearing as a speaker in the Spotify app.', ok: 'Forget', danger: true } :
        { title: 'Log out of Spotify?', text: 'Nucleo forgets the Spotify login. You can log in again at any time.', ok: 'Log out', danger: true });
    if (!ok) {
        return;
    }
    try {
        await api('DELETE', speaker ? 'spotify/speaker' : 'spotify');
        await loadSpotify();
    } catch (e) {
        toast('Could not log out: ' + e.message, true);
    }
}

function copyText(text) {
    var done = function () { toast('Copied'); };
    if (navigator.clipboard && window.isSecureContext) {
        navigator.clipboard.writeText(text).then(done, function () { toast(text); });
        return;
    }
    /* http://192.168.x.y non e' un contesto sicuro: niente Clipboard API */
    var t = document.createElement('textarea');
    t.value = text;
    t.setAttribute('readonly', '');
    t.style.cssText = 'position:fixed;left:-1000px;top:0';
    document.body.appendChild(t);
    t.select();
    var ok = false;
    try {
        ok = document.execCommand('copy');
    } catch (e) {
        ok = false;
    }
    t.remove();
    if (ok) {
        done();
    } else {
        toast(text);
    }
}

/* ------------------------------------------------------------------ eventi */

function pick(kind) {
    var inp = $('#picker');
    inp.accept = KINDS[kind] && KINDS[kind].accept || '';
    inp.dataset.kind = kind;
    inp.value = '';
    inp.click();
}

function onClick(e) {
    var a = e.target.closest('[data-act]');
    if (!a) {
        return;
    }
    var act = a.dataset.act;
    switch (act) {
    case 'add':
        pick(a.dataset.kind || S.route.view);
        break;
    case 'sync':
        toggleSync();
        break;
    case 'del':
        e.stopPropagation();
        confirmDelete(a.dataset.path, a.dataset.name, a.dataset.dir === '1');
        break;
    case 'ren':
        renameEntry(a.dataset.path, a.dataset.dir === '1');
        break;
    case 'mkdir':
        makeDir();
        break;
    case 'open':
        go('files', a.dataset.path);
        break;
    case 'photo':
        lightbox(a.dataset.path);
        break;
    case 'qdel':
        dropItem(itemOf(a));
        break;
    case 'qretry':
        var it = itemOf(a);
        it.warn = '';
        it.msg = '';
        it.state = it.res || it.kind === 'files' ? 'ready' : 'wait';
        updItem(it);
        updQueueHead(it.kind);
        pump();
        break;
    case 'qclear':
        S.queue.filter(function (x) { return S.qEls[x.kind] === a.closest('.queue') && (x.state === 'done' || x.state === 'err'); })
            .forEach(function (x) { dropItem(x); });
        break;
    case 'reconnect':
        refreshInfo();
        break;
    case 'forget':
        forgetWifi();
        break;
    case 'sp-login':
        spLogin(a, e);
        break;
    case 'sp-finish':
        spFinishPasted(a.dataset.kind);
        break;
    case 'sp-logout':
        spLogout(false);
        break;
    case 'sp-forget':
        spLogout(true);
        break;
    case 'copy':
        copyText(a.dataset.text);
        break;
    case 'pw':
        var pw = a.previousElementSibling;
        pw.type = pw.type === 'password' ? 'text' : 'password';
        a.textContent = pw.type === 'password' ? 'Show' : 'Hide';
        break;
    }
}

function setupDrop() {
    var depth = 0, box = $('#drop');
    var has = function (e) { return e.dataTransfer && Array.prototype.indexOf.call(e.dataTransfer.types || [], 'Files') >= 0; };
    window.addEventListener('dragenter', function (e) {
        if (!has(e)) {
            return;
        }
        e.preventDefault();
        if (depth++ === 0) {
            var files = S.route.view === 'files';
            $('#drop-art').innerHTML = dot(files ? 'UPLOAD' : 'ADD', { h: 40 });
            $('#drop-text').textContent = files ? 'Drop to upload to ' + (S.route.path === '/' ? 'the top of the card' : S.route.path) + ', as is' :
                'Drop music, videos or photos: they are converted for Nucleo';
            box.hidden = false;
        }
    });
    window.addEventListener('dragover', function (e) {
        if (has(e)) {
            e.preventDefault();
            e.dataTransfer.dropEffect = 'copy';
        }
    });
    window.addEventListener('dragleave', function (e) {
        if (has(e) && --depth <= 0) {
            depth = 0;
            box.hidden = true;
        }
    });
    window.addEventListener('drop', function (e) {
        if (!has(e)) {
            return;
        }
        e.preventDefault();
        depth = 0;
        box.hidden = true;
        /* le cartelle trascinate arrivano come file vuoti senza tipo: si saltano */
        var files = Array.prototype.filter.call(e.dataTransfer.files, function (f, i) {
            var item = e.dataTransfer.items && e.dataTransfer.items[i], entry = item && item.webkitGetAsEntry && item.webkitGetAsEntry();
            return !(entry && entry.isDirectory);
        });
        addFiles(files, S.route.view, false);
    });
}

function init() {
    document.addEventListener('click', onClick);
    document.addEventListener('keydown', function (e) {
        var t = e.target;
        if ((e.key === 'Enter' || e.key === ' ') && t.getAttribute && t.getAttribute('role') && t.dataset.act && t.tagName !== 'BUTTON') {
            e.preventDefault();
            t.click();
        }
        if (e.key === 'Enter' && t.matches && t.matches('.qi input')) {
            t.blur();
        }
        if (e.key === 'Enter' && t.id && t.id.indexOf('sp-paste-') === 0) {
            spFinishPasted(t.id.slice(9));
        }
    });
    document.addEventListener('input', function (e) {
        var t = e.target;
        if (t.matches('.qi input[data-f]')) {
            var it = itemOf(t);
            if (it) {
                it[t.dataset.f] = t.value;
                it.edited = true;
            }
        } else if (t.closest('#wifi-form')) {
            S.wifiDirty = true;
        } else if (t.id === 'sp-client') {
            S.spClient = t.value.trim();
        }
    });
    document.addEventListener('submit', function (e) {
        if (e.target.id === 'wifi-form') {
            e.preventDefault();
            saveWifi(e.target);
        }
    });
    document.addEventListener('load', function (e) {
        if (e.target.tagName === 'IMG') {
            e.target.classList.add('ok');
        }
    }, true);
    $('#picker').addEventListener('change', function (e) {
        addFiles(e.target.files, e.target.dataset.kind, true);
        e.target.value = '';
    });
    window.addEventListener('beforeunload', function (e) {
        if (S.queue.some(function (x) { return x.state !== 'done' && x.state !== 'err'; })) {
            e.preventDefault();
            e.returnValue = '';
        }
    });
    window.addEventListener('hashchange', onRoute);
    document.addEventListener('visibilitychange', function () {
        if (!document.hidden) {
            refreshInfo();
        }
    });
    setupDrop();
    try {
        S.spClient = localStorage.getItem('nucleoSpotifyClient') || '';
    } catch (e) {
        S.spClient = '';
    }
    spAutoFinish();
    onRoute();
    refreshInfo();
    setInterval(function () {
        if (!document.hidden) {
            refreshInfo();
        }
    }, 15000);
}

/* per le prove automatiche (tools/webtest) */
window.NucleoApp = {
    state: S, addFiles: addFiles, toggleSync: toggleSync, go: go, refresh: refreshInfo, loadLibrary: loadLibrary
};
window.NucleoSpotify = {
    sha256: sha256, b64url: b64url, challenge: pkceChallenge, randomString: randomString, parseRedirect: parseRedirect,
    authUrl: authUrl, attempts: loadAttempts, config: SPOT
};

init();
})();
