/*
 * Nucleo site: dot matrix, language, accent, benchmark chart, home screen with apps that open from
 * their tiles, the working lock screen (os/main/lock.c) and the water (os/main/water.c).
 */
{
'use strict';
const N = window.N;
const { Spring, loop, clamp, lerp, smooth, reduced, hex, mix } = N;
const $ = (s, r = document) => r.querySelector(s), $$ = (s, r = document) => [...r.querySelectorAll(s)];
const store = { get(k) { try { return localStorage.getItem(k); } catch (e) { return null; } }, set(k, v) { try { localStorage.setItem(k, v); } catch (e) { /* private mode */ } } };

/* ---------------------------------------------------------------- dot matrix (gfx.c: 5x7, bit 4 = left) */
const GLYPHS = {
  '0': [5, 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E], '1': [5, 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E], '2': [5, 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F],
  '3': [5, 0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E], '4': [5, 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02], '5': [5, 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E],
  '6': [5, 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E], '7': [5, 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08], '8': [5, 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E],
  '9': [5, 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C], ':': [1, 0, 0x10, 0x10, 0, 0x10, 0x10, 0], '.': [1, 0, 0, 0, 0, 0, 0, 0x10], ' ': [3, 0, 0, 0, 0, 0, 0, 0],
  '-': [3, 0, 0, 0, 0x1C, 0, 0, 0], 'A': [5, 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11], 'B': [5, 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E],
  'C': [5, 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E], 'D': [5, 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E], 'E': [5, 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F],
  'F': [5, 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10], 'G': [5, 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F], 'H': [5, 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11],
  'I': [3, 0x1C, 0x08, 0x08, 0x08, 0x08, 0x08, 0x1C], 'J': [5, 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C], 'K': [5, 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11],
  'L': [5, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F], 'M': [5, 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11], 'N': [5, 0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11],
  'O': [5, 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E], 'P': [5, 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10], 'Q': [5, 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D],
  'R': [5, 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11], 'S': [5, 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E], 'T': [5, 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04],
  'U': [5, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E], 'V': [5, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04], 'W': [5, 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A],
  'X': [5, 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11], 'Y': [5, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04], 'Z': [5, 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F],
};
const glyph = ch => GLYPHS[ch.toUpperCase()] || GLYPHS[' '];
function dotSVG(text, pitch, r, ghost) {
  let col = 0, out = '';
  const chars = [...text];
  chars.forEach((ch, n) => {
    const g = glyph(ch), w = g[0];
    for (let c = 0; c < w; c++, col++) {
      let dots = '';
      for (let row = 0; row < 7; row++) {
        const on = (g[row + 1] >> (4 - c)) & 1;
        if (on || ghost) dots += `<circle cx="${((col + .5) * pitch).toFixed(2)}" cy="${((row + .5) * pitch).toFixed(2)}" r="${r}"${on ? '' : ' class="g"'}/>`;
      }
      out += `<g style="--i:${col}"${ch === ':' ? ' class="colon"' : ''}>${dots}</g>`;
    }
    if (n < chars.length - 1) col++;
  });
  const W = (col * pitch).toFixed(2), H = (7 * pitch).toFixed(2);
  return `<svg class="dt" viewBox="0 0 ${W} ${H}" width="${W}" height="${H}" aria-hidden="true">${out}</svg>`;
}
for (const el of $$('[data-dot]')) {
  el.innerHTML = dotSVG(el.dataset.dot, +el.dataset.pitch || 3, +el.dataset.r || 1.2, el.dataset.ghost === '1');
  el.classList.add('rv');
}
const revealIO = new IntersectionObserver(es => { for (const e of es) if (e.isIntersecting) { e.target.classList.add('on'); revealIO.unobserve(e.target); } }, { threshold: .2 });
$$('.rv').forEach(el => reduced ? el.classList.add('on') : revealIO.observe(el));

/* clock and icons (7x7, bit 6 = left) */
$('#clock').innerHTML = dotSVG('09:41', 13, 4.8, true);
const ICONS = {
  '3D': [0x0F, 0x13, 0x7D, 0x45, 0x46, 0x7C, 0x00], Water: [0x1C, 0x22, 0x49, 0x55, 0x49, 0x22, 0x1C], Piano: [0x0C, 0x0A, 0x09, 0x08, 0x38, 0x78, 0x30],
  Photos: [0x77, 0x77, 0x77, 0x00, 0x77, 0x77, 0x77], Files: [0x00, 0x70, 0x7F, 0x41, 0x41, 0x41, 0x7F], Spotify: [0x00, 0x7E, 0x00, 0x3C, 0x00, 0x18, 0x00],
  Music: [0x1F, 0x11, 0x11, 0x11, 0x11, 0x77, 0x77], Video: [0x7F, 0x41, 0x49, 0x4D, 0x49, 0x41, 0x7F], Glyph: [0x08, 0x2A, 0x1C, 0x7F, 0x1C, 0x2A, 0x08],
  Timer: [0x1C, 0x22, 0x49, 0x4D, 0x41, 0x22, 0x1C], System: [0x2A, 0x7F, 0x22, 0x6B, 0x22, 0x7F, 0x2A], Settings: [0x1C, 0x22, 0x49, 0x5D, 0x49, 0x22, 0x1C],
};
function iconSVG(rows, pitch, r) {
  let d = '';
  rows.forEach((bits, y) => { for (let x = 0; x < 7; x++) if ((bits >> (6 - x)) & 1) d += `<circle cx="${(x + .5) * pitch}" cy="${(y + .5) * pitch}" r="${r}"/>`; });
  return `<svg class="dt" viewBox="0 0 ${7 * pitch} ${7 * pitch}" width="${7 * pitch}" height="${7 * pitch}" aria-hidden="true">${d}</svg>`;
}
$('#icons').innerHTML = Object.entries(ICONS).map(([n, rows]) => `<span title="${n}">${iconSVG(rows, 6, 2.3)}</span>`).join('');

/* ---------------------------------------------------------------- language */
const html = document.documentElement;
function setLang(l) { html.classList.toggle('l-it', l === 'it'); html.lang = l; store.set('nucleo-lang', l); }
setLang(store.get('nucleo-lang') || ((navigator.language || '').toLowerCase().startsWith('it') ? 'it' : 'en'));
$('#lang').addEventListener('click', () => setLang(html.lang === 'it' ? 'en' : 'it'));
const it = () => html.lang === 'it';

/* ---------------------------------------------------------------- accent (Settings > Accent) */
function setAccent(c) {
  html.style.setProperty('--accent', c);
  N.accent = hex(c);
  $$('[data-accent-set]').forEach(b => b.setAttribute('aria-checked', String(b.dataset.accentSet === c)));
  store.set('nucleo-accent', c);
}
$$('[data-accent-set]').forEach(b => b.addEventListener('click', () => setAccent(b.dataset.accentSet)));
const savedAccent = store.get('nucleo-accent');
if (savedAccent && $(`[data-accent-set="${savedAccent}"]`)) setAccent(savedAccent);

/* ---------------------------------------------------------------- nav: current section */
const navIO = new IntersectionObserver(es => {
  for (const e of es) if (e.isIntersecting) $$('.links a').forEach(a => a.classList.toggle('on', a.getAttribute('href') === '#' + e.target.id));
}, { rootMargin: '-45% 0px -50% 0px' });
$$('main > section[id]').forEach(s => navIO.observe(s));

/* ---------------------------------------------------------------- benchmark: slowest frame per scene, 240 MHz (tools/bench.sh) */
const BENCH = [["Boot","Avvio",12.46],["Home: fling and bounce","Home: lancio e rimbalzo",12.21],["3D: open","3D: apertura",13.29],["3D points: rotate","3D punti: rotazione",6.54],["3D points: change shape","3D punti: cambio forma",6.49],["3D: page","3D: pagina",11.05],["3D solid","3D solido",8.03],["3D waves","3D onde",8.98],["App close","Chiusura app",13.57],["Water: open","Water: apertura",12.7],["Water: drop","Water: goccia",12.52],["Water: trail","Water: scia",12.36],["Water: settling","Water: ritorno alla calma",10.89],["Piano: open","Piano: apertura",12.52],["Piano: notes and glissando","Piano: note e glissando",9.7],["Home: slow scroll","Home: scorrimento lento",12.38],["Settings: open","Settings: apertura",11.85],["Settings: scroll","Settings: scroll",11.13],["Control center","Centro di controllo",12.55],["Glyph","Glyph",12.7],["Music: open","Music: apertura",12.38],["Music: start a track","Music: avvio brano",12.06],["Music: playback","Music: riproduzione",5.79],["Music: next track","Music: brano successivo",10.03],["Music: pause and resume","Music: pausa e ripresa",5.07],["Music: seek","Music: salto nel brano",6.83],["Music: library","Music: libreria",11.75],["Home with music playing","Home con la musica",12.6],["Video: open","Video: apertura",12.71],["Video: playback","Video: riproduzione",12.5],["Video: controls","Video: comandi",12.5],["Video: pause and resume","Video: pausa e ripresa",12.5],["Video: scrubbing","Video: trascinamento",12.47],["Video: after a seek","Video: dopo il salto",12.57],["Video: next video","Video: video successivo",13.14],["Video: second video","Video: secondo video",13.2],["Home: back to top","Home: ritorno in cima",12.18],["Photos: open","Photos: apertura",13.19],["Photos: thumbnails","Photos: miniature",0.0],["Photos: viewer","Photos: visore",12.36],["Photos: swiping","Photos: scorrimento",11.83],["Photos: rotated","Photos: girata",11.97],["Lock: lock","Lock: blocco",13.76],["Lock: point cloud","Lock: nuvola di punti",8.72],["Lock: to the keypad","Lock: verso il codice",13.06],["Lock: passcode","Lock: codice",12.82],["Lock: unlock","Lock: sblocco",12.98]];
const bars = $('#bars');
const worst = Math.max(...BENCH.map(b => b[2]));
bars.innerHTML = BENCH.map((b, i) => `<i style="--i:${i};--h:${Math.max(1.2, b[2] / 16.67 * 100).toFixed(1)}%"${b[2] === worst ? ' class="max"' : ''} data-n="${i}"></i>`).join('');
bars.addEventListener('pointerover', e => { const n = e.target.dataset.n; if (n !== undefined) { const b = BENCH[n]; e.target.title = `${it() ? b[1] : b[0]} · ${b[2].toFixed(2)} ms`; } });
new IntersectionObserver((es, o) => { if (es[0].isIntersecting) { bars.classList.add('on'); o.disconnect(); } }, { threshold: .3 }).observe(bars);

/* ---------------------------------------------------------------- the home screen: tiles that open apps */
const APPS = [
  ['3D', 'media/screen-3d-points.png'], ['Water', 'site/water.png'], ['Piano', 'media/screen-piano.png'], ['Photos', 'media/screen-photos.png'],
  ['Files', 'media/screen-files.png'], ['Spotify', 'media/screen-spotify.png'], ['Music', 'media/screen-music-library.png'], ['Video', 'media/screen-videos.png'],
  ['Glyph', 'media/screen-glyph.png'], ['Timer', 'media/screen-timer.png'], ['System', 'media/screen-system.png'], ['Settings', 'media/screen-settings.png'],
];
const tilesEl = $('#tiles'), homeEl = $('#home'), win = $('#win'), winImg = $('img', win);
tilesEl.innerHTML = APPS.map(([n], i) => `<button class="tile" type="button" data-i="${i}" aria-label="${n}"><span class="ic">${iconSVG(ICONS[n], 4.6, 1.7)}</span><span class="nm">${n}</span></button>`).join('');
const tiles = $$('.tile', tilesEl), press = tiles.map(() => new Spring(1, .2, 1));
const W8 = { p: new Spring(0, .36, .88), from: null, open: -1 };
tiles.forEach((t, i) => {
  t.addEventListener('pointerdown', () => press[i].params(.2, 1).to(.95));
  const rel = () => press[i].params(.38, .58).to(1);
  t.addEventListener('pointerup', rel); t.addEventListener('pointerleave', rel); t.addEventListener('pointercancel', rel);
  t.addEventListener('click', () => openApp(i));
});
function openApp(i) {
  const hr = homeEl.getBoundingClientRect(), tr = tiles[i].getBoundingClientRect();
  W8.from = { x: tr.left - hr.left, y: tr.top - hr.top, w: tr.width, h: tr.height };
  W8.open = i; winImg.src = APPS[i][1]; winImg.alt = APPS[i][0];
  win.hidden = false;
  W8.p.params(.36, .88).to(1);
}
function closeApp() { if (W8.open >= 0) W8.p.params(.34, .9).to(0); }
win.addEventListener('click', closeApp);
addEventListener('keydown', e => { if (e.key === 'Escape') { closeApp(); closeFilm(); } });
loop.add(homeEl, dt => {
  tiles.forEach((t, i) => { if (press[i].step(dt) || press[i].x !== 1) t.style.transform = `scale(${press[i].x.toFixed(4)})`; else t.style.transform = ''; });
  if (W8.open < 0) return;
  W8.p.step(dt);
  const p = W8.p.x, f = W8.from, H = homeEl.clientHeight, Wd = homeEl.clientWidth;
  const x = lerp(f.x, 0, p), y = lerp(f.y, 0, p), w = lerp(f.w, Wd, p), h = lerp(f.h, H, p);
  win.style.cssText = `left:${x}px;top:${y}px;width:${w}px;height:${h}px;border-radius:${lerp(f.w * .25, 0, clamp(p, 0, 1))}px`;
  winImg.style.opacity = smooth(.3, .8, p);
  tilesEl.style.opacity = 1 - .55 * clamp(p, 0, 1);
  if (W8.p.target === 0 && p < .002) { win.hidden = true; W8.open = -1; tilesEl.style.opacity = ''; }
});

/* ---------------------------------------------------------------- drawing helpers for the device canvases */
function fit(canvas) {
  const d = Math.min(devicePixelRatio || 1, 2), w = Math.round(canvas.clientWidth * d), h = Math.round(canvas.clientHeight * d);
  if (canvas.width !== w || canvas.height !== h) { canvas.width = w; canvas.height = h; }
  return canvas.clientWidth / 172 * d;
}
const css = c => `rgb(${c[0] * 255 | 0},${c[1] * 255 | 0},${c[2] * 255 | 0})`;
const C_TILE = hex('161616'), C_TILE2 = hex('262626'), C_TEXT2 = hex('8E8E8E');
function dot(g, x, y, d, c, a) { if (a <= .004) return; g.globalAlpha = a; g.fillStyle = css(c); g.beginPath(); g.arc(x, y, d / 2, 0, Math.PI * 2); g.fill(); }
function dottext(g, x, y, pitch, d, text, c, a, ghost) {
  let col = 0;
  [...text].forEach((ch, n, all) => {
    const gl = glyph(ch);
    for (let k = 0; k < gl[0]; k++, col++) for (let row = 0; row < 7; row++) {
      const on = (gl[row + 1] >> (4 - k)) & 1;
      if (on) dot(g, x + (col + .5) * pitch, y + (row + .5) * pitch, d, c, a); else if (ghost) dot(g, x + (col + .5) * pitch, y + (row + .5) * pitch, d, c, a * ghost);
    }
    if (n < all.length - 1) col++;
  });
}
const dotw = (t, pitch) => { let c = 0; [...t].forEach((ch, n, a) => { c += glyph(ch)[0] + (n < a.length - 1 ? 1 : 0); }); return c * pitch; };
function label(g, x, y, text, c, a, track, size = 8.4) {
  g.globalAlpha = a; g.fillStyle = css(c); g.font = `500 ${size}px "Space Grotesk", sans-serif`;
  const w = [...text].reduce((s, ch) => s + g.measureText(ch).width + track, -track);
  let cx = x - w / 2;
  for (const ch of text) { g.fillText(ch, cx, y); cx += g.measureText(ch).width + track; }
}

/* ---------------------------------------------------------------- the lock screen (lock.c) */
function Lock(canvas, video, cloud) {
  const NP = 300, GA = 2.39996323, P = [], order = [], depth = new Float32Array(NP);
  for (let i = 0; i < NP; i++) { const y = 1 - 2 * (i + .5) / NP, r = Math.sqrt(1 - y * y), t = GA * i; P.push([Math.cos(t) * r, y, Math.sin(t) * r]); order.push(i); }
  const KX = [38, 86, 134], KY0 = 172, KDY = 38, KR = 17;
  const L = { state: 'locked', ry: 0, rx: .38, spin: 0, now: 0, entry: '', red: 0,
    pin: new Spring(0, .42, .86), lift: new Spring(0, .36, .82), pulse: new Spring(0, .18, .45), shake: new Spring(0, .22, .18), ex: new Spring(0, .5, 1),
    keys: Array.from({ length: 12 }, () => new Spring(1, .3, .6)), drag: false };
  const boot = $('#boot'), hint = $('#lock-hint');
  /* the film starts on its own lock screen: after the unlock only the part from the home on plays, in a loop */
  const HOME_T = 6.4, END_T = 97.5;
  video.addEventListener('timeupdate', () => { if (!video.paused && (video.currentTime < HOME_T - .3 || video.currentTime > END_T)) video.currentTime = HOME_T; });
  canvas.tabIndex = 0;
  const toLogical = e => { const r = canvas.getBoundingClientRect(); return [(e.clientX - r.left) / r.width * 172, (e.clientY - r.top) / r.height * 320]; };
  const keyAt = (x, y) => { const oy = (1 - clamp(L.pin.x, 0, 1)) * 60; for (let k = 0; k < 12; k++) { const dx = x - KX[k % 3], dy = y - (oy + KY0 + Math.floor(k / 3) * KDY); if (dx * dx + dy * dy < (KR + 3) ** 2) return k; } return -1; };
  function toPin() { L.state = 'pin'; L.pin.params(.42, .86).to(1); L.lift.to(0); }
  function press(k) {
    if (L.state !== 'pin') return;
    L.keys[k].params(.2, 1).set(.88); L.keys[k].params(.38, .58).to(1);
    if (k === 9) { L.entry = ''; L.state = 'locked'; L.pin.to(0); return; }
    if (k === 11) { L.entry = L.entry.slice(0, -1); return; }
    if (L.entry.length >= 4) return;
    L.entry += k === 10 ? '0' : String(k + 1);
    L.pulse.v = 6; L.pulse.to(0); cloud && cloud.beat();
    if (L.entry.length === 4) setTimeout(done, 120);
  }
  function done() {
    if (L.entry === '1234') { L.state = 'unlocking'; L.ex.params(.5, 1).set(0).to(1); cloud && cloud.burst(); }
    else { L.shake.v = 900; L.shake.to(0); L.red = L.now + .7; L.entry = ''; }
  }
  function unlocked() {
    L.state = 'open'; canvas.classList.add('gone'); hint.hidden = true; boot.hidden = false;
    const go = () => { video.currentTime = HOME_T; video.play().catch(() => {}); };
    if (video.readyState >= 1) go(); else video.addEventListener('loadedmetadata', go, { once: true });
    setTimeout(() => cloud && cloud.reform(), 900);
  }
  boot.addEventListener('click', () => {
    video.pause(); canvas.classList.remove('gone'); boot.hidden = true; hint.hidden = false;
    L.state = 'locked'; L.entry = ''; L.pin.set(0); L.ex.set(0); L.lift.set(0); canvas.focus({ preventScroll: true });
  });
  N.drag(canvas, {
    down(e) { const [x, y] = toLogical(e); if (L.state === 'pin') { const k = keyAt(x, y); if (k >= 0 && k !== 9 && k !== 11) L.keys[k].params(.2, 1).to(.88); } L.drag = true; },
    move(dx, dy, e) {
      const r = canvas.getBoundingClientRect(), s = 320 / r.height;
      if (L.state === 'locked') { L.lift.set(Math.min(0, L.lift.x + dy * s)); }
      else if (L.state === 'pin') { L.ry += dx * s * .02; }
      if (Math.abs(dx) > Math.abs(dy)) L.spin += dx * s * .004;
    },
    up(vx, vy, tap, e) {
      L.drag = false;
      const [x, y] = toLogical(e), s = 320 / canvas.getBoundingClientRect().height;
      if (L.state === 'locked') { if (L.lift.x < -46 || vy * s < -420 || (tap && y > 250)) toPin(); else L.lift.params(.36, .82).to(0); return; }
      if (L.state === 'pin') { L.keys.forEach(k => k.to(1)); if (tap) { const k = keyAt(x, y); if (k >= 0) press(k); } }
    },
  });
  canvas.addEventListener('keydown', e => {
    if (L.state === 'locked' && (e.key === 'Enter' || e.key === ' ' || e.key === 'ArrowUp' || /^[0-9]$/.test(e.key))) { toPin(); if (!/^[0-9]$/.test(e.key)) { e.preventDefault(); return; } }
    if (L.state !== 'pin') return;
    if (/^[0-9]$/.test(e.key)) press(e.key === '0' ? 10 : +e.key - 1);
    else if (e.key === 'Backspace') press(11);
    else if (e.key === 'Escape') press(9);
  });
  function cloudDraw(g, cx, cy, rad) {
    const cxr = Math.cos(L.rx), sxr = Math.sin(L.rx), cyr = Math.cos(L.ry), syr = Math.sin(L.ry), ex = L.ex.x, burst = 1 + 5.5 * ex * ex, pulse = L.pulse.x;
    const red = clamp((L.red - L.now) / .7, 0, 1), k = rad / 70, fade = 1 - ex, sx = [], sy = [];
    if (fade < .01) return;
    for (let i = 0; i < NP; i++) {
      const p = P[i], r = (1 + .055 * Math.sin(L.now * 2.1 + p[1] * 4) + .16 * pulse) * burst, x = p[0] * r, y = p[1] * r, z = p[2] * r;
      const x1 = x * cyr + z * syr, z1 = -x * syr + z * cyr, y2 = y * cxr - z1 * sxr, z2 = y * sxr + z1 * cxr, s = 250 / (3.4 - z2 * .85) * (rad / 73.5);
      sx[i] = cx + x1 * s; sy[i] = cy - y2 * s; depth[i] = z2;
    }
    order.sort((a, b) => depth[a] - depth[b]);
    for (const i of order) {
      const near = clamp((depth[i] / Math.max(1, burst) + 1) * .5, 0, 1), band = P[i][1] > -.08 && P[i][1] < .08;
      let c = band ? N.accent : mix(N.TEXT3, N.TEXT, .2 + .8 * near);
      if (pulse > .02 && !band) c = mix(c, N.accent, clamp(pulse * 2.2, 0, .7));
      if (red > 0) c = mix(c, N.RED, red);
      dot(g, sx[i], sy[i], (1.5 + 2.7 * near) * k * (1 + ex), c, fade * (.3 + .7 * near));
    }
  }
  loop.add(canvas, (dt, now) => {
    L.now = now;
    L.ry += (reduced ? .1 : .45 + L.spin) * dt; L.spin *= Math.exp(-dt * 1.6); L.rx = .38 + .06 * Math.sin(now * .7);
    L.pin.step(dt); if (!L.drag) L.lift.step(dt); L.pulse.step(dt); L.shake.step(dt); L.ex.step(dt); L.keys.forEach(k => k.step(dt));
    if (L.state === 'unlocking' && L.ex.x > .985) unlocked();
    if (L.state === 'open') return;
    const sc = fit(canvas), g = canvas.getContext('2d');
    g.setTransform(1, 0, 0, 1, 0, 0); g.globalAlpha = 1; g.fillStyle = '#000'; g.fillRect(0, 0, canvas.width, canvas.height);
    g.setTransform(sc, 0, 0, sc, 0, 0);
    const ex = L.ex.x, p = clamp(L.pin.x, 0, 1), lift = L.lift.x, gone = L.state === 'unlocking' ? 1 - clamp(ex * 2, 0, 1) : 1;
    if (L.state === 'unlocking') { g.globalAlpha = clamp(ex * 1.4, 0, 1); g.fillStyle = '#0b0b0b'; g.fillRect(0, 0, 172, 320); }
    cloudDraw(g, 86, lerp(198, 64, p) + lift * (1 - p) * .6, lerp(60, 30, p));
    const aIdle = (1 - p) * gone;
    if (aIdle > .01) {
      const cy = lift * .35 - p * 40, pitch = 6.2, wg = dotw('00', pitch), x0 = (172 - (wg * 2 + pitch * 3)) / 2;
      dottext(g, x0, cy + 46, pitch, 4.6, '09', N.TEXT, aIdle, .1);
      dottext(g, x0 + wg + pitch, cy + 46, pitch, 4.6, ':', N.accent, aIdle * (.35 + .65 * (.5 + .5 * Math.cos((now % 1) * Math.PI * 2))));
      dottext(g, x0 + wg + pitch * 3, cy + 46, pitch, 4.6, '41', N.TEXT, aIdle, .1);
      label(g, 86, cy + 112, 'SUN  06  DEC', C_TEXT2, aIdle, 2);
      const b = 4 * Math.sin(now * 3);
      for (let i = -2; i <= 2; i++) dot(g, 86 + i * 3.2, 286 + Math.abs(i) * 2.4 - 4 + b + lift, 3, C_TEXT2, aIdle);
      label(g, 86, 306 + lift, 'SWIPE UP TO ENTER PASSCODE', C_TEXT2, aIdle, .8);
    }
    const aPin = p * gone;
    if (aPin > .01) {
      const oy = (1 - p) * 60, red = L.now < L.red;
      label(g, 86, oy + 122, red ? 'WRONG PASSCODE' : 'ENTER PASSCODE', red ? N.RED : C_TEXT2, aPin, 1.2);
      for (let i = 0; i < 4; i++) {
        const x = 86 - 33 + i * 22 + L.shake.x * .35, y = oy + 140;
        if (i < L.entry.length) dot(g, x, y, 12, N.accent, aPin); else { dot(g, x, y, 12, N.TEXT3, aPin); dot(g, x, y, 8, [0, 0, 0], aPin); }
      }
      for (let k = 0; k < 12; k++) {
        const x = KX[k % 3], y = oy + KY0 + Math.floor(k / 3) * KDY, s = L.keys[k].x;
        if (k === 9) { label(g, x, y + 4, 'CANCEL', C_TEXT2, aPin, .6); continue; }
        if (k === 11) { if (L.entry) { for (let i = -2; i <= 2; i++) dot(g, x - 3 + Math.abs(i) * 2.6 * s, y + i * 2.6 * s, 3 * s, N.TEXT, aPin); g.globalAlpha = aPin; g.fillStyle = css(N.TEXT); g.fillRect(x - 3, y - 1.2, 12 * s, 2.4); } continue; }
        dot(g, x, y, KR * 2 * s, s < .97 ? C_TILE2 : C_TILE, aPin);
        dottext(g, x - 4.6 * s, y - 7.5 * s, 2.3 * s, 1.9 * s, k === 10 ? '0' : String(k + 1), N.TEXT, aPin);
      }
    }
  });
}

/* ---------------------------------------------------------------- the water (water.c, integers) */
function Water(canvas, src) {
  const W = 172, H = 320, SW = 86, SH = 160, ST = SW + 2, CELLS = ST * (SH + 2);
  let a = new Int32Array(CELLS), b = new Int32Array(CELLS), photo = null, drops = [], lx = 0, ly = 0, first = true;
  const out = new ImageData(W, H), img = new Image();
  img.onload = () => { const c = document.createElement('canvas'); c.width = W; c.height = H; const g = c.getContext('2d'); g.drawImage(img, 0, 0); photo = g.getImageData(0, 0, W, H).data; };
  img.src = src;
  const drop = (x, y, r, s) => drops.push([x, y, r, s]);
  function apply([x, y, rr, s]) {
    const cx = x * .5, cy = y * .5, r = rr * .5;
    for (let j = Math.floor(cy - r); j <= Math.ceil(cy + r); j++) {
      if (j < 0 || j >= SH) continue;
      for (let i = Math.floor(cx - r); i <= Math.ceil(cx + r); i++) {
        if (i < 0 || i >= SW) continue;
        const dx = i + .5 - cx, dy = j + .5 - cy, d2 = (dx * dx + dy * dy) / (r * r);
        if (d2 < 1) { const k = (1 - d2) * (1 - d2), o = (j + 1) * ST + i + 1; a[o] = Math.max(-8000, a[o] - (s * k | 0)); }
      }
    }
  }
  function step() {
    for (let j = 0; j < SH; j++) {
      const row = (j + 1) * ST + 1;
      for (let i = 0; i < SW; i++) { const o = row + i; let n = ((a[o - 1] + a[o + 1] + a[o - ST] + a[o + ST]) >> 1) - b[o]; n -= n >> 5; b[o] = n; }
    }
    const t = a; a = b; b = t;
  }
  const local = e => { const r = canvas.getBoundingClientRect(); return [(e.clientX - r.left) / r.width * W, (e.clientY - r.top) / r.height * H]; };
  canvas.addEventListener('pointerdown', e => { const [x, y] = local(e); drop(x, y, 8, 2200); lx = x; ly = y; });
  canvas.addEventListener('pointermove', e => {
    const [x, y] = local(e), dx = x - lx, dy = y - ly, n = Math.min(8, Math.floor(Math.hypot(dx, dy) / 4));
    for (let k = 1; k <= n; k++) drop(lx + dx * k / n, ly + dy * k / n, 6, e.buttons ? 700 : 380);
    if (n > 0) { lx = x; ly = y; }
  });
  canvas.addEventListener('pointerleave', () => { lx = ly = -100; });
  const g = canvas.getContext('2d');
  loop.add(canvas, now => {
    if (!photo) return;
    if (first) { first = false; drop(W / 2, H * .42, 9, 2600); }
    for (const d of drops) apply(d);
    drops = [];
    step(); step();
    const px = out.data;
    for (let y = 0; y < H; y++) {
      const r = ((y >> 1) + 1) * ST + 1;
      for (let x = 0; x < W; x++) {
        const ci = x >> 1, gx = a[r + ci - 1] - a[r + ci + 1], gy = a[r + ci - ST] - a[r + ci + ST];
        const qx = clamp(x + (gx >> 6), 0, W - 2), qy = clamp(y + (gy >> 6), 0, H - 2), q = (qy * W + qx) * 4, o = (y * W + x) * 4;
        let s = (gx + gy) >> 4; s = s > 20 ? 20 : s < -14 ? -14 : s;
        for (let c = 0; c < 3; c++) { const v = photo[q + c]; px[o + c] = s > 0 ? v + ((255 - v) * s >> 5) : v * (32 + s) >> 5; }
        px[o + 3] = 255;
      }
    }
    g.putImageData(out, 0, 0);
    g.globalAlpha = .75; g.fillStyle = '#F4F4F4'; g.font = '500 8.4px "Space Grotesk", sans-serif';
    let cx = 12; for (const ch of 'BAHAMAS  NASA ISS') { g.fillText(ch, cx, 22); cx += g.measureText(ch).width + 1.2; }
    g.globalAlpha = 1;
  });
}

/* ---------------------------------------------------------------- start everything */
const video = $('#hero-video');
const cloud = N.Cloud($('#cloud'), $('#hero-device'));
Lock($('#lock'), video, cloud);
Water($('#water-c'), 'site/water.png');
const pagerBtns = $$('#pager button');
N.Three($('#gl3d'), pagerBtns, p => pagerBtns.forEach((b, i) => b.setAttribute('aria-selected', String(i === p))));

/* apps rail */
const rail = $('#rail');
$$('[data-rail]').forEach(b => b.addEventListener('click', () => rail.scrollBy({ left: +b.dataset.rail * (rail.firstElementChild.clientWidth + 28), behavior: reduced ? 'auto' : 'smooth' })));
rail.addEventListener('keydown', e => { if (e.key === 'ArrowRight' || e.key === 'ArrowLeft') { e.preventDefault(); rail.scrollBy({ left: (e.key === 'ArrowRight' ? 1 : -1) * 264, behavior: 'smooth' }); } });

/* film */
const film = $('#film'), filmV = $('#film-video');
function closeFilm() { if (!film.hidden) { filmV.pause(); film.hidden = true; } }
$$('[data-film]').forEach(b => b.addEventListener('click', () => { film.hidden = false; filmV.currentTime = 0; filmV.play().catch(() => {}); $('#film-x').focus(); }));
$('#film-x').addEventListener('click', closeFilm);
film.addEventListener('click', e => { if (e.target === film) closeFilm(); });

/* copy */
$('#copy').addEventListener('click', async e => {
  const b = e.currentTarget, text = $('#cmds').textContent;
  try { await navigator.clipboard.writeText(text); b.classList.add('ok'); setTimeout(() => b.classList.remove('ok'), 1400); }
  catch (err) { const r = document.createRange(); r.selectNodeContents($('#cmds')); const s = getSelection(); s.removeAllRanges(); s.addRange(r); }
});
}
