/*
 * Prova dell'interfaccia: l'app vera in un iframe, pilotata come farebbe una persona (campi, pulsanti,
 * finestre di conferma) piu' NucleoApp.addFiles al posto del selettore di file. Controlla il risultato
 * con l'API e manda il resoconto a /__report (tools/webtest/run.sh).
 */
(function () {
'use strict';
var F = document.getElementById('app'), W, D, A;
var qs = new URLSearchParams(location.search);
var report = { ua: navigator.userAgent, steps: [] };

function log(s, cls) {
    var e = document.createElement('div');
    e.textContent = s;
    if (cls) {
        e.className = cls;
    }
    document.getElementById('log').appendChild(e);
    console.log(s);
}

function sleep(ms) {
    return new Promise(function (r) { setTimeout(r, ms); });
}

async function wait(fn, ms, what) {
    var t0 = Date.now();
    for (;;) {
        var v;
        try {
            v = await fn();
        } catch (e) {
            v = null;
        }
        if (v) {
            return v;
        }
        if (Date.now() - t0 > (ms || 10000)) {
            throw new Error('timeout: ' + what);
        }
        await sleep(150);
    }
}

async function api(ep) {
    var r = await fetch('/api/' + ep, { cache: 'no-store' });
    return r.json();
}

async function sample(name, as) {
    var r = await fetch('/__samples/' + encodeURIComponent(name));
    if (!r.ok) {
        throw new Error('sample ' + name);
    }
    var b = await r.blob();
    return new W.File([b], as || name, { type: b.type || '', lastModified: Date.now() });
}

function $(s) {
    return D.querySelector(s);
}

function q(sel) {
    var e = $(sel);
    if (!e) {
        throw new Error('missing ' + sel);
    }
    return e;
}

function type(el, v) {
    el.focus();
    el.value = v;
    el.dispatchEvent(new W.Event('input', { bubbles: true }));
    el.blur();
}

function sel(path) {
    return '[data-path="' + path.replace(/"/g, '\\"') + '"]';
}

async function confirmModal(value) {
    await wait(function () { return !$('#modal').hidden && $('#modal [data-m="1"]'); }, 3000, 'modal');
    if (value != null) {
        type(q('#m-in'), value);
    }
    q('#modal [data-m="1"]').click();
}

function items(kind) {
    return A.state.queue.filter(function (x) { return !kind || x.kind === kind; });
}

async function syncAndWait(what, ms) {
    await wait(function () { return items().every(function (x) { return x.state === 'ready' || x.state === 'err'; }) && items().length; }, ms || 60000, what + ' converted');
    var bad = items().filter(function (x) { return x.state === 'err'; });
    if (bad.length) {
        throw new Error('conversion errors: ' + bad.map(function (x) { return x.file.name + ': ' + x.msg; }).join('; '));
    }
    q('#dock [data-act=sync]').click();
    await wait(function () { return A.state.syncing; }, 2000, 'sync started');
    await wait(function () { return !A.state.syncing; }, ms || 60000, what + ' synced');
    var left = items().filter(function (x) { return x.state !== 'done'; });
    if (left.length) {
        throw new Error('not uploaded: ' + left.map(function (x) { return x.file.name + ' ' + x.state + ' ' + (x.msg || x.warn || ''); }).join('; '));
    }
    await wait(function () { return !items().length; }, 6000, 'queue cleared');
}

async function inLibrary(key, path, ms) {
    return wait(async function () {
        var lib = await api('library');
        return lib.ready !== false && lib[key].find(function (x) { return x.path === path; });
    }, ms || 8000, path + ' in library');
}

async function listNames(path) {
    var l = await api('list?path=' + encodeURIComponent(path));
    return (l.entries || []).map(function (e) { return e.name; });
}

var STEPS = [
    ['boot', async function () {
        await wait(function () { return A.state.info && A.state.lib; }, 8000, 'info + library');
        var acc = W.getComputedStyle(D.documentElement).getPropertyValue('--accent').trim();
        if (acc.toUpperCase() !== A.state.info.accent.toUpperCase()) {
            throw new Error('accent ' + acc);
        }
        if (D.querySelectorAll('#nav a').length !== 6) {
            throw new Error('nav');
        }
        return 'accent ' + acc + ', ' + A.state.lib.music.length + ' songs on the card';
    }],
    ['music: tags prefilled, edit, sync', async function () {
        A.go('music');
        A.addFiles([await sample('bach128.mp3'), await sample('chopin192.mp3')], 'music', true);
        var it = items('music')[0];
        await wait(function () { return it.title === 'Passthrough Ünïcödé'; }, 5000, 'tag title prefilled');
        var inputs = it.el.querySelectorAll('input[data-f]');
        type(inputs[0], 'Edited Title');
        type(inputs[1], 'Someone');
        await syncAndWait('music');
        var m = await inLibrary('music', '/music/Edited Title.mp3');
        if (m.title !== 'Edited Title' || m.artist !== 'Someone') {
            throw new Error('library entry ' + JSON.stringify(m));
        }
        var m2 = await inLibrary('music', '/music/High Rate Song.mp3');
        await wait(function () { return D.querySelector('#vb .list.music') && D.querySelector('#vb').textContent.indexOf('Edited Title') >= 0; }, 8000, 'list shows the song');
        return JSON.stringify([m, m2]);
    }],
    ['music: name clash -> " (2)"', async function () {
        A.addFiles([await sample('bach128.mp3')], 'music', true);
        var it = items('music')[0];
        type(it.el.querySelector('input[data-f=title]'), 'Edited Title');
        await syncAndWait('clash');
        await inLibrary('music', '/music/Edited Title (2).mp3');
        return 'ok';
    }],
    ['drop on Music: photos/videos routed, text rejected', async function () {
        A.go('music');
        A.addFiles([await sample('IMG_0006.jpg'), await sample('alpha.png'), await sample('noaudio24.mp4'),
                    new W.File(['hello'], 'notes.txt', { type: 'text/plain' })], 'music', false);
        var kinds = items().map(function (x) { return x.kind; }).sort().join(',');
        if (kinds !== 'photos,photos,videos') {
            throw new Error('kinds ' + kinds);
        }
        var toasts = D.querySelector('#toasts').textContent;
        if (toasts.indexOf('notes.txt') < 0) {
            throw new Error('no rejection toast: ' + toasts);
        }
        await syncAndWait('photos+video', 90000);
        await inLibrary('photos', '/photos/IMG_0006.jpg');
        await inLibrary('photos', '/photos/alpha.jpg');
        /* FAT non distingue le maiuscole: se c'e' gia' NoAudio24.mp4 il nome diventa "noaudio24 (2).mp4" */
        var v = await wait(async function () {
            var lib = await api('library');
            return lib.ready !== false && lib.video.find(function (x) { return /^\/video\/noaudio24( \(\d+\))?\.mp4$/.test(x.path); });
        }, 8000, 'noaudio24 video in library');
        if (v.title !== 'noaudio24') {
            throw new Error('video title ' + v.title);
        }
        return v.path + '; toasts: ' + toasts;
    }],
    ['files: mkdir (sanitized), raw upload, clash, rename, recursive delete', async function () {
        A.go('files', '/');
        await wait(function () { return $('#vb .list.files'); }, 5000, 'files list');
        q('[data-act=mkdir]').click();
        await confirmModal('Test: Folder?');
        await wait(async function () { return (await listNames('/')).indexOf('Test- Folder-') >= 0; }, 5000, 'folder created');
        A.go('files', '/Test- Folder-');
        await wait(function () { return D.querySelector('.crumbs').textContent.indexOf('Test- Folder-') >= 0; }, 3000, 'navigated');
        A.addFiles([await sample('cover.jpg'), new W.File(['hello'], 'notes.txt', { type: 'text/plain' })], 'files', true);
        await wait(async function () { var n = await listNames('/Test- Folder-'); return n.indexOf('cover.jpg') >= 0 && n.indexOf('notes.txt') >= 0; }, 10000, 'raw uploads');
        A.addFiles([await sample('cover.jpg')], 'files', true);
        await wait(async function () { return (await listNames('/Test- Folder-')).indexOf('cover (2).jpg') >= 0; }, 10000, 'cover (2).jpg');
        var raw = await (await fetch('/api/file?path=' + encodeURIComponent('/Test- Folder-/cover.jpg'))).arrayBuffer();
        var orig = await (await sample('cover.jpg')).arrayBuffer();
        if (raw.byteLength !== orig.byteLength) {
            throw new Error('raw upload changed the file');
        }
        await wait(function () { return $(sel('/Test- Folder-/notes.txt') + '[data-act=ren]'); }, 8000, 'rename button');
        q(sel('/Test- Folder-/notes.txt') + '[data-act=ren]').click();
        await confirmModal('renamed.txt');
        await wait(async function () { return (await listNames('/Test- Folder-')).indexOf('renamed.txt') >= 0; }, 5000, 'renamed');
        var dl = await fetch('/api/file?dl=1&path=' + encodeURIComponent('/Test- Folder-/renamed.txt'));
        var cd = dl.headers.get('Content-Disposition') || '';
        A.go('files', '/');
        await wait(function () { return $(sel('/Test- Folder-') + '[data-act=del]'); }, 5000, 'delete button');
        q(sel('/Test- Folder-') + '[data-act=del]').click();
        await confirmModal();
        await wait(async function () { return (await listNames('/')).indexOf('Test- Folder-') < 0; }, 5000, 'folder deleted');
        return 'download header: ' + cd;
    }],
    ['photos: delete from the grid', async function () {
        A.go('photos');
        await wait(function () { return $(sel('/photos/alpha.jpg') + '[data-act=del]'); }, 8000, 'photo tile');
        q(sel('/photos/alpha.jpg') + '[data-act=del]').click();
        await confirmModal();
        await wait(async function () { var l = await api('library'); return l.ready !== false && !l.photos.find(function (p) { return p.path === '/photos/alpha.jpg'; }); }, 8000, 'photo gone');
        await wait(function () { return !$(sel('/photos/alpha.jpg')); }, 5000, 'tile gone');
        return 'ok';
    }],
    ['device: save and forget home Wi-Fi', async function () {
        A.go('device');
        await wait(function () { return $('#wifi-form'); }, 5000, 'form');
        type(q('#wifi-form [name=ssid]'), 'HomeNet');
        type(q('#wifi-form [name=password]'), 'secret123');
        q('#wifi-form [type=submit]').click();
        await wait(async function () { return (await api('wifi')).ssid === 'HomeNet'; }, 5000, 'saved');
        await wait(function () { return $('[data-act=forget]'); }, 5000, 'forget button');
        q('[data-act=forget]').click();
        await confirmModal();
        await wait(async function () { return (await api('wifi')).ssid === ''; }, 5000, 'forgotten');
        return 'ok';
    }],
    ['device unreachable: banner, Sync disabled, recovery', async function () {
        var realFetch = W.fetch;
        W.fetch = function () { return Promise.reject(new TypeError('Failed to fetch')); };
        try {
            await A.refresh();
            await wait(function () { return !$('#banner').hidden && $('#banner').textContent.indexOf("Can't reach Nucleo") >= 0; }, 3000, 'banner');
            if (!q('#dock [data-act=sync]').disabled && !A.state.syncing) {
                throw new Error('Sync enabled while offline');
            }
        } finally {
            W.fetch = realFetch;
        }
        q('#banner [data-act=reconnect]').click();
        await wait(function () { return $('#banner').hidden && A.state.online; }, 5000, 'recovered');
        return 'ok';
    }],
    ['card full: preflight and server 507', async function () {
        await A.refresh();
        var free = A.state.info.sd.free;
        if (free > 200e6) {
            return 'skipped (run websim with --total small to test)';
        }
        A.go('files', '/');
        var big = new W.File([new Uint8Array(free + 1e6)], 'big.bin');
        A.addFiles([big], 'files', true);
        var it = items('files').find(function (x) { return x.file === big; });
        await wait(function () { return it.warn === 'Card full'; }, 5000, 'preflight card full');
        await A.refresh();
        A.state.info.sd.free = 1e12;            /* il controllo locale passa: risponde il server */
        var puts = 0, X = W.XMLHttpRequest.prototype, open = X.open;
        X.open = function (m) {
            if (m === 'PUT') {
                puts++;
            }
            return open.apply(this, arguments);
        };
        it.el.querySelector('[data-act=qretry]').click();
        await wait(function () { return puts > 0; }, 5000, 'PUT sent');
        await wait(function () { return it.state === 'ready' && it.warn === 'Card full'; }, 20000, 'server 507');
        var toasts = D.querySelector('#toasts').textContent;
        it.el.querySelector('[data-act=qdel]').click();
        X.open = open;
        return 'PUTs ' + puts + ', toast: ' + toasts;
    }]
];

async function run() {
    await new Promise(function (r) {
        if (F.contentWindow && F.contentWindow.NucleoApp) {
            r();
        } else {
            F.addEventListener('load', r);
        }
    });
    W = F.contentWindow;
    D = W.document;
    A = W.NucleoApp;
    for (var s of STEPS) {
        var t0 = Date.now(), rec = { name: s[0] };
        report.steps.push(rec);
        log('== ' + s[0]);
        try {
            rec.result = await s[1]();
            rec.ok = true;
            log('   OK ' + (rec.result || ''), 'ok');
        } catch (e) {
            rec.ok = false;
            rec.error = e.message;
            log('   FAIL ' + e.message, 'bad');
            /* coda pulita per il passo successivo */
            items().forEach(function (x) { x.el.querySelector('[data-act=qdel]').click(); });
        }
        rec.ms = Date.now() - t0;
    }
    await fetch('/__report?name=' + encodeURIComponent(qs.get('report') || 'ui.json'), { method: 'POST', body: JSON.stringify(report, null, 1) });
    document.title = 'DONE';
}

run().catch(function (e) {
    fetch('/__report?name=' + encodeURIComponent(qs.get('report') || 'ui.json'), { method: 'POST', body: JSON.stringify({ fatal: String(e && e.stack || e) }) });
});
})();
