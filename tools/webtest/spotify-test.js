/*
 * Prova del login Spotify (PKCE) senza Spotify vero: SHA-256 e code_challenge contro vettori noti
 * (RFC 7636 appendice B), lettura dell'indirizzo incollato, controllo dello state, poi i flussi
 * dell'interfaccia contro il finto Spotify di websim (/__fake_spotify, che verifica il verifier con
 * hashlib) e le API /api/spotify del finto dispositivo. Resoconto su /__report.
 */
(function () {
'use strict';
var F = document.getElementById('app'), W, D, SP;
var qs = new URLSearchParams(location.search);
var report = { ua: navigator.userAgent, steps: [] };
var CLIENT = '0123456789abcdef0123456789abcdef';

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
        if (Date.now() - t0 > (ms || 8000)) {
            throw new Error('timeout: ' + what);
        }
        await sleep(120);
    }
}

function eq(a, b, what) {
    if (a !== b) {
        throw new Error(what + ': got ' + JSON.stringify(a) + ', want ' + JSON.stringify(b));
    }
}

async function state() {
    return (await fetch('/api/spotify', { cache: 'no-store' })).json();
}

function load(url) {
    return new Promise(function (res) {
        F.onload = function () {
            W = F.contentWindow;
            D = W.document;
            SP = W.NucleoSpotify;
            /* il link di login si apre in una nuova scheda: qui lo si intercetta e si legge l'indirizzo */
            W.addEventListener('click', function (e) {
                var a = e.target.closest && e.target.closest('[data-act=sp-login]');
                if (a) {
                    W.__lastAuth = e.defaultPrevented ? null : a.href;
                    e.preventDefault();
                }
            });
            res();
        };
        F.src = url;
    });
}

function q(sel) {
    var e = D.querySelector(sel);
    if (!e) {
        throw new Error('missing ' + sel);
    }
    return e;
}

function type(el, v) {
    el.focus();
    el.value = v;
    el.dispatchEvent(new W.Event('input', { bubbles: true }));
}

async function clickLogin(kind) {
    W.__lastAuth = undefined;
    await wait(function () { return D.querySelector('[data-act=sp-login][data-kind=' + kind + ']'); }, 5000, kind + ' login button');
    q('[data-act=sp-login][data-kind=' + kind + ']').click();
    if (!W.__lastAuth) {
        throw new Error('no authorize URL (' + D.querySelector('#sp-' + (kind === 'speaker' ? 's' : 'r') + '-msg').textContent + ')');
    }
    var u = new URL(W.__lastAuth), p = u.searchParams;
    return { url: u, p: p, state: p.get('state'), challenge: p.get('code_challenge') };
}

async function paste(kind, url) {
    await wait(function () { return D.querySelector('#sp-paste-' + kind); }, 5000, 'paste box ' + kind);
    type(q('#sp-paste-' + kind), url);
    q('[data-act=sp-finish][data-kind=' + kind + ']').click();
}

function msg(kind) {
    var e = D.querySelector('#sp-' + (kind === 'speaker' ? 's' : 'r') + '-msg');
    return e ? e.textContent : '';
}

async function confirmModal() {
    await wait(function () { return !D.querySelector('#modal').hidden && D.querySelector('#modal [data-m="1"]'); }, 3000, 'modal');
    q('#modal [data-m="1"]').click();
}

var SHA = {
    '': 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855',
    'a': 'ca978112ca1bbdcafac231b39a23dc4da786eff8147c4e72b9807785afee48bb',
    'a*55': '9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318',
    'a*56': 'b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a',
    'a*57': 'f13b2d724659eb3bf47f2dd6af1accc87b81f09f59f2b75e5c0bed6589dfe8c6',
    'a*63': '7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34',
    'a*64': 'ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb',
    'a*65': '635361c48bb9eab14198e76ea8ab7f1a41685d6ad62aa9146d301d4f17eb0ae0',
    'a*119': '31eba51c313a5c08226adf18d4a359cfdfd8d2e816b13f4af952f7ea6584dcfb',
    'a*120': '2f3d335432c70b580af0e8e1b3674a7c020d683aa5f73aaaedfdc55af904c21c',
    'a*1000': '41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3',
    'abc': 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad',
    'abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq': '248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1',
    'utf8:Nücleo ✓': 'a9aa660015979d723a05a7d353402723eb9f602dc77589a8a3e16ebb83ff825a'
};

var STEPS = [
    ['SHA-256 vectors (padding boundaries, UTF-8)', async function () {
        var n = 0;
        Object.keys(SHA).forEach(function (k) {
            var text = /^a\*\d+$/.test(k) ? new Array(+k.slice(2) + 1).join('a') : k.replace(/^utf8:/, '');
            var h = Array.from(SP.sha256(new TextEncoder().encode(text))).map(function (b) { return (b < 16 ? '0' : '') + b.toString(16); }).join('');
            eq(h, SHA[k], 'sha256(' + k + ')');
            n++;
        });
        return n + ' vectors';
    }],
    ['PKCE code_challenge: RFC 7636 appendix B', async function () {
        eq(SP.challenge('dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk'), 'E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM', 'challenge');
        var a = SP.randomString(64), b = SP.randomString(64);
        if (!/^[A-Za-z0-9_-]{64}$/.test(a) || a === b) {
            throw new Error('verifier ' + a);
        }
        return 'E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM';
    }],
    ['pasted address parsing', async function () {
        var r = SP.parseRedirect('http://127.0.0.1:8080/?code=AQB-x_9&state=xyz');
        eq(r.code + '|' + r.state + '|' + r.path, 'AQB-x_9|xyz|/', 'plain');
        r = SP.parseRedirect('  127.0.0.1:8080/login?code=A%2FB&state=s1 \n');
        eq(r.code + '|' + r.state + '|' + r.path, 'A/B|s1|/login', 'no scheme, spaces, encoded');
        r = SP.parseRedirect('http://127.0.0.1:8080/?state=s2&code=C');
        eq(r.code + '|' + r.state, 'C|s2', 'order');
        var bad = [['', 'Paste the address'], ['http://127.0.0.1:8080/', 'no login code'], ['http://[bad', "doesn't look like"],
                   ['http://127.0.0.1:8080/?error=access_denied&state=s', 'cancelled'], ['http://127.0.0.1:8080/?error=server_error', 'server_error']];
        bad.forEach(function (c) {
            try {
                SP.parseRedirect(c[0]);
            } catch (e) {
                if (e.message.indexOf(c[1]) < 0) {
                    throw new Error('message for ' + JSON.stringify(c[0]) + ': ' + e.message);
                }
                return;
            }
            throw new Error('accepted ' + JSON.stringify(c[0]));
        });
        return '3 good, ' + bad.length + ' rejected';
    }],
    ['authorize URLs and stored attempts', async function () {
        W.localStorage.removeItem('nucleoSpotifyPkce');
        var u = new URL(SP.authUrl('remote', CLIENT), W.location.href), p = u.searchParams;
        eq(p.get('client_id'), CLIENT, 'client_id');
        eq(p.get('response_type'), 'code', 'response_type');
        eq(p.get('redirect_uri'), 'http://127.0.0.1:8080/', 'redirect_uri');
        eq(p.get('code_challenge_method'), 'S256', 'method');
        ['user-read-playback-state', 'user-modify-playback-state', 'user-read-currently-playing'].forEach(function (s) {
            if (p.get('scope').split(' ').indexOf(s) < 0) {
                throw new Error('scope ' + p.get('scope'));
            }
        });
        var att = SP.attempts()[p.get('state')];
        if (!att || SP.challenge(att.verifier) !== p.get('code_challenge') || att.verifier.length < 43) {
            throw new Error('stored attempt does not match');
        }
        var s = new URL(SP.authUrl('speaker', '65b708073fc0480ea92a077233ca87bd'), W.location.href).searchParams;
        eq(s.get('client_id'), '65b708073fc0480ea92a077233ca87bd', 'speaker client');
        eq(s.get('scope'), 'streaming', 'speaker scope');
        eq(s.get('redirect_uri'), 'http://127.0.0.1:8080/login', 'speaker redirect');
        W.localStorage.removeItem('nucleoSpotifyPkce');
        return u.origin + u.pathname + ' scope="' + p.get('scope') + '"';
    }],
    ['UI: logged out, internet note, Client ID required', async function () {
        await wait(function () { return D.querySelector('#sp-client'); }, 5000, 'remote card');
        if (!D.querySelector('.note-card') || D.querySelector('.note-card').textContent.indexOf('needs internet') < 0) {
            throw new Error('no internet note in AP mode');
        }
        q('[data-act=sp-login][data-kind=remote]').click();
        if (W.__lastAuth || msg('remote').indexOf('Client ID') < 0) {
            throw new Error('login allowed without a Client ID: ' + msg('remote'));
        }
        return msg('remote');
    }],
    ['UI: wrong state and cancelled login are refused', async function () {
        type(q('#sp-client'), CLIENT);
        await clickLogin('remote');
        await paste('remote', 'http://127.0.0.1:8080/?code=ok:abc&state=bogus');
        await wait(function () { return msg('remote').indexOf('older or different login') >= 0; }, 3000, 'state error');
        await paste('remote', 'http://127.0.0.1:8080/?error=access_denied&state=x');
        await wait(function () { return msg('remote').indexOf('cancelled') >= 0; }, 3000, 'cancel message');
        eq((await state()).logged_in, false, 'device logged in');
        return 'ok';
    }],
    ['UI: remote login by pasting the address', async function () {
        var a = await clickLogin('remote');
        await paste('remote', 'http://127.0.0.1:8080/?code=ok:' + a.challenge + '&state=' + a.state);
        var st = await wait(async function () { var s = await state(); return s.logged_in && s; }, 8000, 'device logged in');
        eq(st.user + '|' + st.product + '|' + st.client_id, 'Test User|premium|' + CLIENT, 'device state');
        await wait(function () { return D.querySelector('.who') && D.querySelector('.who').textContent.indexOf('Logged in as Test User') >= 0; }, 5000, 'logged-in UI');
        await wait(function () { return D.querySelector('#sp-r-st').textContent.indexOf('connected') >= 0; }, 5000, 'connected line');
        var tok = (await (await fetch('/__fake_spotify/log')).json()).pop();
        eq(tok.redirect_uri, 'http://127.0.0.1:8080/', 'token redirect_uri');
        eq(tok.client_id, CLIENT, 'token client_id');
        /* lo stesso indirizzo una seconda volta: il tentativo e' gia' consumato */
        if (Object.keys(SP.attempts()).some(function (k) { return k === a.state; })) {
            throw new Error('attempt not consumed');
        }
        return 'verifier ' + tok.code_verifier.length + ' chars accepted by the fake token endpoint';
    }],
    ['UI: log out', async function () {
        q('[data-act=sp-logout]').click();
        await confirmModal();
        await wait(async function () { return !(await state()).logged_in; }, 5000, 'logged out');
        await wait(function () { return D.querySelector('#sp-client'); }, 5000, 'login form back');
        eq(q('#sp-client').value, CLIENT, 'Client ID kept');
        return 'ok';
    }],
    ['UI: Free account warning, 403 account message', async function () {
        var a = await clickLogin('remote');
        await paste('remote', 'http://127.0.0.1:8080/?code=ok:' + a.challenge + ':free&state=' + a.state);
        await wait(async function () { return (await state()).product === 'free'; }, 8000, 'free account');
        await wait(function () { return D.querySelector('.warn-line') && D.querySelector('.warn-line').textContent.indexOf('Premium') >= 0; }, 5000, 'premium warning');
        var warn = D.querySelector('.warn-line').textContent;
        await fetch('/api/spotify', { method: 'DELETE' });
        await wait(function () { return D.querySelector('#sp-client'); }, 6000, 'form');
        a = await clickLogin('remote');
        await paste('remote', 'http://127.0.0.1:8080/?code=ok:' + a.challenge + ':forbidden&state=' + a.state);
        await wait(function () { return msg('remote').indexOf('User Management') >= 0; }, 5000, '403 message');
        eq((await state()).logged_in, false, 'device logged in after 403');
        return warn;
    }],
    ['UI: profile answers 429: the login still reaches Nucleo, without the name', async function () {
        var a = await clickLogin('remote');
        await paste('remote', 'http://127.0.0.1:8080/?code=ok:' + a.challenge + ':ratelimited&state=' + a.state);
        await wait(async function () { var s = await state(); return s.logged_in; }, 10000, 'logged in despite 429');
        var s = await state();
        eq(s.user, '', 'user left for Nucleo to fetch');
        await wait(function () { var w = D.querySelector('.who'); return w && w.textContent.indexOf('Logged in') >= 0; }, 5000, 'logged-in UI');
        eq(msg('remote'), '', 'no error message');
        await fetch('/api/spotify', { method: 'DELETE' });
        await wait(function () { return D.querySelector('#sp-client'); }, 6000, 'form');
        return 'ok';
    }],
    ['UI: experimental speaker login, state, forget', async function () {
        var a = await clickLogin('speaker');
        eq(a.p.get('client_id'), '65b708073fc0480ea92a077233ca87bd', 'speaker client_id');
        eq(a.p.get('scope'), 'streaming', 'speaker scope');
        await paste('speaker', 'http://127.0.0.1:8080/login?code=ok:' + a.challenge + '&state=' + a.state);
        /* per l'altoparlante il profilo non si chiede (il client desktop di Spotify risponde spesso 429) */
        await wait(async function () { var s = await state(); return s.speaker.logged_in; }, 8000, 'speaker logged in');
        await wait(function () { return D.body.textContent.indexOf('Speaker logged in') >= 0; }, 5000, 'speaker UI');
        await wait(function () { return D.querySelector('#sp-s-st').textContent.indexOf('Ready') >= 0; }, 8000, 'speaker ready');
        var line = D.querySelector('#sp-s-st').textContent;
        q('[data-act=sp-forget]').click();
        await confirmModal();
        await wait(async function () { return !(await state()).speaker.logged_in; }, 5000, 'speaker forgotten');
        return line;
    }],
    ['automatic finish on return (emulator): ?code on / and on /login, URL cleaned', async function () {
        var a = await clickLogin('remote');
        await load('/?code=ok:' + a.challenge + '&state=' + a.state + '#/spotify');
        await wait(async function () { return (await state()).logged_in; }, 8000, 'remote auto login');
        eq(W.location.search + '|' + W.location.pathname + '|' + W.location.hash, '|/|#/spotify', 'cleaned URL');
        await wait(function () { return D.querySelector('.who'); }, 5000, 'logged-in UI');
        var b = await clickLogin('speaker');
        await load('/login?code=ok:' + b.challenge + '&state=' + b.state);
        await wait(async function () { return (await state()).speaker.logged_in; }, 8000, 'speaker auto login');
        eq(W.location.search + '|' + W.location.pathname + '|' + W.location.hash, '|/|#/spotify', 'cleaned URL (speaker)');
        await fetch('/api/spotify', { method: 'DELETE' });
        await fetch('/api/spotify/speaker', { method: 'DELETE' });
        return 'ok';
    }]
];

async function run() {
    /* stessa origine dell'app: il finto Spotify al posto di accounts/api.spotify.com */
    localStorage.setItem('nucleoSpotifyTest', JSON.stringify({ accounts: '/__fake_spotify', api: '/__fake_spotify' }));
    localStorage.removeItem('nucleoSpotifyPkce');
    localStorage.removeItem('nucleoSpotifyClient');
    await load('/#/spotify');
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
        }
        rec.ms = Date.now() - t0;
    }
    localStorage.removeItem('nucleoSpotifyTest');
    await fetch('/__report?name=' + encodeURIComponent(qs.get('report') || 'spotify.json'), { method: 'POST', body: JSON.stringify(report, null, 1) });
    document.title = 'DONE';
}

run().catch(function (e) {
    fetch('/__report?name=' + encodeURIComponent(qs.get('report') || 'spotify.json'), { method: 'POST', body: JSON.stringify({ fatal: String(e && e.stack || e) }) });
});
})();
