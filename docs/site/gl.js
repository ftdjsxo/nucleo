/*
 * Nucleo site: shared motion (springs, frame loop) and the WebGL scenes.
 * The point cloud is ported from os/main/lock.c, the 3D pages from os/main/app3d.c:
 * same Fibonacci sphere, same projection (focal 250, camera 3.4), same colours and sizes.
 */
(() => {
'use strict';
const TAU = Math.PI * 2;
const clamp = (x, a, b) => x < a ? a : x > b ? b : x;
const lerp = (a, b, t) => a + (b - a) * t;
const smooth = (a, b, x) => { const t = clamp((x - a) / (b - a), 0, 1); return t * t * (3 - 2 * t); };
const reduced = matchMedia('(prefers-reduced-motion: reduce)').matches;

/* spring as in motion.c: response = undamped period (s), damping = fraction of critical, Euler at 480 Hz */
class Spring {
  constructor(x, response, damping) { this.x = this.target = x; this.v = 0; this.params(response, damping); }
  params(r, d) { const w = TAU / r; this.k = w * w; this.c = 2 * d * w; return this; }
  to(t) { this.target = t; return this; }
  set(x) { this.x = this.target = x; this.v = 0; return this; }
  step(dt) {
    if (this.x === this.target && this.v === 0) return false;
    if (reduced) { this.set(this.target); return false; }
    const n = Math.max(1, Math.ceil(dt * 480)), h = dt / n;
    for (let i = 0; i < n; i++) { const a = -this.k * (this.x - this.target) - this.c * this.v; this.v += a * h; this.x += this.v * h; }
    const s = Math.max(1, Math.abs(this.target));
    if (Math.abs(this.x - this.target) < 5e-4 * s && Math.abs(this.v) < .01 * s) { this.set(this.target); return false; }
    return true;
  }
}

/* one frame loop for the whole page; each animation runs only while on screen */
const items = [];
const io = new IntersectionObserver(es => { for (const e of es) { const it = items.find(i => i.el === e.target); if (it) it.on = e.isIntersecting; } }, { rootMargin: '120px' });
let last = 0;
function tick(t) {
  const now = t / 1000, dt = Math.min(.05, last ? now - last : 1 / 60);
  last = now;
  for (const it of items) if (it.on) { try { it.frame(dt, now); } catch (e) { it.on = false; console.error(e); } }
  requestAnimationFrame(tick);
}
requestAnimationFrame(tick);
const loop = { add(el, frame) { const it = { el, frame, on: false }; items.push(it); io.observe(el); return it; } };

/* colours */
const hex = h => { h = h.replace('#', ''); return [parseInt(h.slice(0, 2), 16) / 255, parseInt(h.slice(2, 4), 16) / 255, parseInt(h.slice(4, 6), 16) / 255]; };
const mix = (a, b, t) => [a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t];
const TEXT = hex('F4F4F4'), TEXT3 = hex('3C3C3C'), RED = hex('E8192C');
const N = window.N = { Spring, loop, clamp, lerp, smooth, reduced, hex, mix, TEXT, TEXT3, RED, accent: hex('FF5A1F') };

/* ---------------------------------------------------------------- WebGL */
const VS_PT = 'attribute vec2 aP;attribute float aS;attribute vec4 aC;uniform vec2 uR;varying vec4 vC;varying float vS;' +
  'void main(){vec2 c=aP/uR*2.0-1.0;gl_Position=vec4(c.x,-c.y,0.0,1.0);gl_PointSize=aS;vC=aC;vS=aS;}';
const FS_PT = 'precision mediump float;varying vec4 vC;varying float vS;' +
  'void main(){vec2 p=gl_PointCoord*2.0-1.0;float r=length(p);float a=1.0-smoothstep(1.0-2.0/max(vS,1.0),1.0,r);if(a<=0.0)discard;gl_FragColor=vec4(vC.rgb,vC.a*a);}';
const VS_TRI = 'attribute vec2 aP;attribute vec4 aC;uniform vec2 uR;varying vec4 vC;' +
  'void main(){vec2 c=aP/uR*2.0-1.0;gl_Position=vec4(c.x,-c.y,0.0,1.0);vC=aC;}';
const FS_TRI = 'precision mediump float;varying vec4 vC;void main(){gl_FragColor=vC;}';

class GL {
  constructor(canvas) {
    this.c = canvas;
    const gl = this.gl = canvas.getContext('webgl', { antialias: true, alpha: false, premultipliedAlpha: false });
    if (!gl) return;
    const mk = (vs, fs) => {
      const p = gl.createProgram();
      for (const [t, s] of [[gl.VERTEX_SHADER, vs], [gl.FRAGMENT_SHADER, fs]]) {
        const sh = gl.createShader(t); gl.shaderSource(sh, s); gl.compileShader(sh);
        if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(sh));
        gl.attachShader(p, sh);
      }
      gl.linkProgram(p);
      return p;
    };
    this.pp = mk(VS_PT, FS_PT); this.tp = mk(VS_TRI, FS_TRI);
    this.buf = gl.createBuffer();
    this.pts = new Float32Array(7 * 1024); this.np = 0;
    this.tri = new Float32Array(6 * 3 * 512); this.nt = 0;
  }
  get ok() { return !!this.gl; }
  begin() {
    const gl = this.gl, c = this.c, d = Math.min(devicePixelRatio || 1, 2);
    const w = Math.round(c.clientWidth * d), h = Math.round(c.clientHeight * d);
    if (c.width !== w || c.height !== h) { c.width = w; c.height = h; }
    this.d = d; this.w = c.clientWidth; this.h = c.clientHeight;
    gl.viewport(0, 0, w, h);
    gl.clearColor(0, 0, 0, 1); gl.clear(gl.COLOR_BUFFER_BIT);
    gl.enable(gl.BLEND); gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
    this.np = 0; this.nt = 0;
  }
  dot(x, y, size, c, a) {           /* centre in CSS px, diameter in CSS px */
    if (this.np >= 1024) return;
    const o = this.np++ * 7, d = this.d, p = this.pts;
    p[o] = x * d; p[o + 1] = y * d; p[o + 2] = Math.max(1, size * d); p[o + 3] = c[0]; p[o + 4] = c[1]; p[o + 5] = c[2]; p[o + 6] = a;
  }
  triangle(x0, y0, x1, y1, x2, y2, c, a) {
    if (this.nt >= 512) return;
    const d = this.d, t = this.tri;
    let o = this.nt++ * 18;
    for (const [x, y] of [[x0, y0], [x1, y1], [x2, y2]]) { t[o++] = x * d; t[o++] = y * d; t[o++] = c[0]; t[o++] = c[1]; t[o++] = c[2]; t[o++] = a; }
  }
  ellipse(cx, cy, rx, ry, c, a) {
    const n = 28;
    for (let i = 0; i < n; i++) {
      const a0 = i / n * TAU, a1 = (i + 1) / n * TAU;
      this.triangle(cx, cy, cx + Math.cos(a0) * rx, cy + Math.sin(a0) * ry, cx + Math.cos(a1) * rx, cy + Math.sin(a1) * ry, c, a);
    }
  }
  flushTris() {
    if (!this.nt) return;
    const gl = this.gl, p = this.tp;
    gl.useProgram(p);
    gl.bindBuffer(gl.ARRAY_BUFFER, this.buf);
    gl.bufferData(gl.ARRAY_BUFFER, this.tri.subarray(0, this.nt * 18), gl.DYNAMIC_DRAW);
    const aP = gl.getAttribLocation(p, 'aP'), aC = gl.getAttribLocation(p, 'aC');
    gl.enableVertexAttribArray(aP); gl.vertexAttribPointer(aP, 2, gl.FLOAT, false, 24, 0);
    gl.enableVertexAttribArray(aC); gl.vertexAttribPointer(aC, 4, gl.FLOAT, false, 24, 8);
    gl.uniform2f(gl.getUniformLocation(p, 'uR'), this.c.width, this.c.height);
    gl.drawArrays(gl.TRIANGLES, 0, this.nt * 3);
    gl.disableVertexAttribArray(aC);
    this.nt = 0;
  }
  flushDots() {
    if (!this.np) return;
    const gl = this.gl, p = this.pp;
    gl.useProgram(p);
    gl.bindBuffer(gl.ARRAY_BUFFER, this.buf);
    gl.bufferData(gl.ARRAY_BUFFER, this.pts.subarray(0, this.np * 7), gl.DYNAMIC_DRAW);
    const aP = gl.getAttribLocation(p, 'aP'), aS = gl.getAttribLocation(p, 'aS'), aC = gl.getAttribLocation(p, 'aC');
    gl.enableVertexAttribArray(aP); gl.vertexAttribPointer(aP, 2, gl.FLOAT, false, 28, 0);
    gl.enableVertexAttribArray(aS); gl.vertexAttribPointer(aS, 1, gl.FLOAT, false, 28, 8);
    gl.enableVertexAttribArray(aC); gl.vertexAttribPointer(aC, 4, gl.FLOAT, false, 28, 12);
    gl.uniform2f(gl.getUniformLocation(p, 'uR'), this.c.width, this.c.height);
    gl.drawArrays(gl.POINTS, 0, this.np);
    gl.disableVertexAttribArray(aS); gl.disableVertexAttribArray(aC);
    this.np = 0;
  }
}

/* shared geometry, as built by app3d.c / lock.c */
const NP = 300, GA = 2.39996323;
function fib() { const a = []; for (let i = 0; i < NP; i++) { const y = 1 - 2 * (i + .5) / NP, r = Math.sqrt(1 - y * y), t = GA * i; a.push([Math.cos(t) * r, y, Math.sin(t) * r]); } return a; }
function torus() { const a = []; for (let i = 0; i < NP; i++) { const u = (i % 20) * TAU / 20, v = Math.floor(i / 20) * TAU / 15, R = .72, r = .32; a.push([(R + r * Math.cos(v)) * Math.cos(u), r * Math.sin(v), (R + r * Math.cos(v)) * Math.sin(u)]); } return a; }
function cube() {
  const a = [], s = .78;
  for (let i = 0; i < NP; i++) {
    const f = Math.floor(i / 50), k = i % 50, u = ((k % 7) + .5) / 7 * 2 - 1, v = (Math.floor(k / 7) + .5) / 7.2 * 2 - 1;
    a.push([[s, u * s, v * s], [-s, u * s, v * s], [u * s, s, v * s], [u * s, -s, v * s], [u * s, v * s, s], [u * s, v * s, -s]][f]);
  }
  return a;
}
function geodesic() {
  const t = 1.618034, V = [], F = [];
  const canon = [[-1, t, 0], [1, t, 0], [-1, -t, 0], [1, -t, 0], [0, -1, t], [0, 1, t], [0, -1, -t], [0, 1, -t], [t, 0, -1], [t, 0, 1], [-t, 0, -1], [-t, 0, 1]];
  const ifc = [[0, 11, 5], [0, 5, 1], [0, 1, 7], [0, 7, 10], [0, 10, 11], [1, 5, 9], [5, 11, 4], [11, 10, 2], [10, 7, 6], [7, 1, 8], [3, 9, 4], [3, 4, 2], [3, 2, 6], [3, 6, 8], [3, 8, 9], [4, 9, 5], [2, 4, 11], [6, 2, 10], [8, 6, 7], [9, 8, 1]];
  const vert = (x, y, z) => {
    const n = 1 / Math.hypot(x, y, z); x *= n; y *= n; z *= n;
    for (let i = 0; i < V.length; i++) if ((V[i][0] - x) ** 2 + (V[i][1] - y) ** 2 + (V[i][2] - z) ** 2 < 1e-6) return i;
    V.push([x, y, z]); return V.length - 1;
  };
  for (const f of ifc) {
    const v = f.map(k => vert(...canon[k])), m = [0, 1, 2].map(k => { const a = V[v[k]], b = V[v[(k + 1) % 3]]; return vert(a[0] + b[0], a[1] + b[1], a[2] + b[2]); });
    F.push([v[0], m[0], m[2]], [v[1], m[1], m[0]], [v[2], m[2], m[1]], [m[0], m[1], m[2]]);
  }
  return { V, F };
}
/* R = Rx * Ry, as rot_xy() */
function rot(rx, ry) { const cx = Math.cos(rx), sx = Math.sin(rx), cy = Math.cos(ry), sy = Math.sin(ry); return [cy, 0, sy, sx * sy, cx, -sx * cy, -cx * sy, sx, cx * cy]; }
const xf = (m, p) => [m[0] * p[0] + m[1] * p[1] + m[2] * p[2], m[3] * p[0] + m[4] * p[1] + m[5] * p[2], m[6] * p[0] + m[7] * p[1] + m[8] * p[2]];

/* drag with velocity, the way the system tracks a finger (last ~80 ms) */
function drag(el, h) {
  let id = null, x0 = 0, y0 = 0, lx = 0, ly = 0, hist = [], t0 = 0;
  el.addEventListener('pointerdown', e => {
    id = e.pointerId; x0 = lx = e.clientX; y0 = ly = e.clientY; t0 = performance.now(); hist = [[t0, lx, ly]];
    el.setPointerCapture(id); h.down && h.down(e);
  });
  el.addEventListener('pointermove', e => {
    if (e.pointerId !== id) { h.hover && h.hover(e); return; }
    const t = performance.now(); hist.push([t, e.clientX, e.clientY]); while (hist.length > 2 && t - hist[0][0] > 80) hist.shift();
    h.move && h.move(e.clientX - lx, e.clientY - ly, e); lx = e.clientX; ly = e.clientY;
  });
  const up = e => {
    if (e.pointerId !== id) return;
    id = null;
    const a = hist[0], b = hist[hist.length - 1], dt = Math.max(1, b[0] - a[0]) / 1000;
    const vx = (b[1] - a[1]) / dt, vy = (b[2] - a[2]) / dt;
    const tap = Math.hypot(e.clientX - x0, e.clientY - y0) < 8 && performance.now() - t0 < 400;
    h.up && h.up(vx, vy, tap, e);
  };
  el.addEventListener('pointerup', up); el.addEventListener('pointercancel', up);
}

/* ---------------------------------------------------------------- hero: the lock-screen cloud */
function Cloud(canvas, anchor) {
  const g = new GL(canvas);
  if (!g.ok) return null;
  const P = fib(), order = P.map((_, i) => i), depth = new Float32Array(NP), sx = new Float32Array(NP), sy = new Float32Array(NP), band = P.map(p => p[1] > -.08 && p[1] < .08);
  const S = { ry: 0, rx: .38, spin: 0, ex: new Spring(0, .5, 1), pulse: new Spring(0, .18, .45), scroll: 0 };
  drag(canvas, { move: dx => { S.ry += dx * .006; }, up: vx => { S.spin = clamp(vx * .0025, -6, 6); } });
  const api = {
    burst() { S.ex.params(.5, 1).to(1); },
    reform() { S.ex.params(1.1, 1).to(0); },
    beat() { S.pulse.v = 6; S.pulse.to(0); },
  };
  addEventListener('scroll', () => { const h = canvas.clientHeight || 1; S.scroll = clamp((scrollY - h * .25) / (h * .75), 0, 1); }, { passive: true });
  loop.add(canvas, (dt, now) => {
    S.ry += (reduced ? .08 : .45 + S.spin) * dt;
    S.spin *= Math.exp(-dt * 1.6);
    S.rx = .38 + .06 * Math.sin(now * .7);
    S.ex.step(dt); S.pulse.step(dt);
    g.begin();
    const cr = canvas.getBoundingClientRect(), ar = anchor.getBoundingClientRect();
    const cx = ar.left + ar.width / 2 - cr.left, cy = ar.top + ar.height / 2 - cr.top;
    const rad = Math.min(cr.width * .42, Math.max(ar.height * .6, 190));
    const ex = Math.max(S.ex.x, S.scroll * S.scroll), burst = 1 + 5.5 * ex * ex, fade = 1 - ex;
    if (fade > .01) {
      const cxr = Math.cos(S.rx), sxr = Math.sin(S.rx), cyr = Math.cos(S.ry), syr = Math.sin(S.ry), k = rad / 70 * .5, pulse = S.pulse.x;
      for (let i = 0; i < NP; i++) {
        const p = P[i], r = (1 + .055 * Math.sin(now * 2.1 + p[1] * 4) + .16 * pulse) * burst;
        const x = p[0] * r, y = p[1] * r, z = p[2] * r;
        const x1 = x * cyr + z * syr, z1 = -x * syr + z * cyr, y2 = y * cxr - z1 * sxr, z2 = y * sxr + z1 * cxr;
        const s = 250 / (3.4 - z2 * .85) * (rad / 73.5);
        sx[i] = cx + x1 * s; sy[i] = cy - y2 * s; depth[i] = z2;
      }
      order.sort((a, b) => depth[a] - depth[b]);
      for (const i of order) {
        const near = clamp((depth[i] / Math.max(1, burst) + 1) * .5, 0, 1);
        let col = band[i] ? N.accent : mix(TEXT3, TEXT, .2 + .8 * near);
        if (S.pulse.x > .02 && !band[i]) col = mix(col, N.accent, clamp(S.pulse.x * 2.2, 0, .7));
        g.dot(sx[i], sy[i], (1.5 + 2.7 * near) * k * (1 + ex), col, fade * (.3 + .7 * near) * .8);
      }
    }
    g.flushDots();
  });
  return api;
}

/* ---------------------------------------------------------------- 3D: points, solid, waves (app3d.c) */
function Three(canvas, pager, onPage) {
  const g = new GL(canvas);
  if (!g.ok) return null;
  const shapes = [fib(), torus(), cube()], geo = geodesic(), WG = 15;
  const order = shapes[0].map((_, i) => i), depth = new Float32Array(NP);
  const S = { page: new Spring(0, .42, .88), target: 0, rx: .35, ry: .6, vx: 0, vy: .6, pulse: new Spring(1, .45, .45), morph: new Spring(1, .9, 1), from: 0, to: 0, rip: [], drag: false, now: 0 };
  let sc = 1, CX = 0, CY = 0;
  const go = p => { S.target = clamp(p, 0, 2); S.page.to(S.target); S.vy = .5; onPage(S.target); };
  pager.forEach(b => b.addEventListener('click', () => go(+b.dataset.page)));
  drag(canvas, {
    down() { S.drag = true; S.vx = S.vy = 0; },
    move(dx, dy) { S.ry += dx / sc * .012; S.rx += dy / sc * .012; },
    up(vx, vy, tap, e) {
      S.drag = false;
      const ox = vx / sc, oy = vy / sc;
      if (!tap && Math.abs(ox) > 700 && Math.abs(ox) > 2 * Math.abs(oy)) { S.page.v = -ox / 172 * .4; go(S.target + (ox < 0 ? 1 : -1)); return; }
      if (!tap) { S.vy = ox * .012; S.vx = oy * .012; return; }
      const r = canvas.getBoundingClientRect(), x = (e.clientX - r.left - CX) / sc, y = (e.clientY - r.top - CY) / sc;
      if (S.target === 0) { S.from = S.to; S.to = (S.to + 1) % 3; S.morph.set(0).to(1); }
      else if (S.target === 1) { S.pulse.v = 3.5; }
      else { if (S.rip.length === 6) S.rip.shift(); S.rip.push({ x: x / 60, z: y / 45, t: S.now }); }
    },
  });
  addEventListener('keydown', e => {
    if (!document.activeElement || !canvas.parentElement.contains(document.activeElement)) return;
    if (e.key === 'ArrowRight') go(S.target + 1); else if (e.key === 'ArrowLeft') go(S.target - 1);
  });
  const proj = (q, ox) => { const s = 250 * sc / (3.4 - q[2]); return [ox + CX + q[0] * s, CY - q[1] * s]; };

  function points(ox) {
    const r = rot(S.rx, S.ry), A = shapes[S.from], B = shapes[S.to], m = S.morph.x, px = new Float32Array(NP), py = new Float32Array(NP), eq = [];
    for (let i = 0; i < NP; i++) {
      const k = smooth(0, 1, m * 1.6 - i / NP * .6), p = [lerp(A[i][0], B[i][0], k), lerp(A[i][1], B[i][1], k), lerp(A[i][2], B[i][2], k)], q = xf(r, p);
      [px[i], py[i]] = proj(q, ox); depth[i] = q[2]; eq[i] = p[1] > -.07 && p[1] < .07;
    }
    order.sort((a, b) => depth[a] - depth[b]);
    for (const i of order) {
      const near = clamp((depth[i] + 1) * .5, 0, 1);
      g.dot(px[i], py[i], (1.6 + 2.6 * near) * sc, eq[i] ? N.accent : mix(TEXT3, TEXT, .25 + .75 * near), .35 + .65 * near);
    }
  }
  function solid(ox) {
    const r = rot(S.rx, S.ry), pu = S.pulse.x, tv = geo.V.map(v => xf(r, [v[0] * .88 * pu, v[1] * .88 * pu, v[2] * .88 * pu])), pp = tv.map(q => proj(q, ox));
    for (let k = 0; k < 3; k++) g.ellipse(ox + CX, CY + 100 * sc, (120 - k * 26) / 2 * sc, (14 - k * 3) / 2 * sc, [.102, .102, .102], .5 + k * .2);
    const vis = [];
    for (const f of geo.F) {
      const a = pp[f[0]], b = pp[f[1]], c = pp[f[2]];
      if ((b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]) < 0) vis.push([f, tv[f[0]][2] + tv[f[1]][2] + tv[f[2]][2]]);
    }
    vis.sort((a, b) => a[1] - b[1]);
    const L = [-.45, .62, .64], hn = Math.hypot(L[0], L[1], L[2] + 1), H = [L[0] / hn, L[1] / hn, (L[2] + 1) / hn];
    for (const [f] of vis) {
      const a = tv[f[0]], b = tv[f[1]], c = tv[f[2]];
      let n = [a[0] + b[0] + c[0], a[1] + b[1] + c[1], a[2] + b[2] + c[2]]; const il = 1 / Math.hypot(...n); n = n.map(v => v * il);
      const diff = Math.max(0, n[0] * L[0] + n[1] * L[1] + n[2] * L[2]), sp = Math.max(0, n[0] * H[0] + n[1] * H[1] + n[2] * H[2]) ** 16, rim = (1 - n[2]) ** 2;
      const lum = clamp(.10 + .62 * diff + .55 * sp, 0, 1);
      g.triangle(pp[f[0]][0], pp[f[0]][1], pp[f[1]][0], pp[f[1]][1], pp[f[2]][0], pp[f[2]][1], mix([lum, lum, lum], N.accent, clamp(rim * .85, 0, .85)), 1);
    }
    g.flushTris();
  }
  function waves(ox) {
    const r = rot(.62 + S.rx * .3, S.ry), amp = [], front = [];
    for (const p of S.rip) { const age = S.now - p.t; front.push(age * 1.3); amp.push(.22 * Math.exp(-age * .9)); }
    const pts = [];
    for (let j = 0; j < WG; j++) for (let i = 0; i < WG; i++) {
      const x = (i - (WG - 1) / 2) / ((WG - 1) / 2) * .95, z = (j - (WG - 1) / 2) / ((WG - 1) / 2) * .95, d = Math.hypot(x, z);
      let h = .07 * Math.sin(d * 4 - S.now * 2.4);
      S.rip.forEach((p, k) => { const gg = (Math.hypot(x - p.x, z - p.z) - front[k]) * 5; if (gg > -3 && gg < 3) h += amp[k] * Math.exp(-gg * gg) * Math.cos(gg * 1.6); });
      const q = xf(r, [x, h, z]), [px, py] = proj(q, ox);
      pts.push([px, py, q[2], h]);
    }
    pts.sort((a, b) => a[2] - b[2]);
    for (const [px, py, pz, h] of pts) {
      const near = clamp((pz + 1.1) / 2.2, 0, 1), crest = clamp(h * 6, 0, 1);
      g.dot(px, py, (1.4 + 3 * near + 2 * crest) * sc, mix(mix(TEXT3, TEXT, .3 + .7 * near), N.accent, crest), .4 + .6 * near);
    }
  }
  loop.add(canvas, (dt, now) => {
    S.now = now;
    S.page.step(dt); S.pulse.step(dt); S.morph.step(dt);
    if (!S.drag) { const k = Math.exp(-dt * 2); S.vy = .5 + (S.vy - .5) * k; S.vx *= k; S.ry += S.vy * dt * (reduced ? .2 : 1); S.rx += S.vx * dt; }
    S.rx = clamp(S.rx, -1.3, 1.3);
    while (S.rip.length && now - S.rip[0].t > 4) S.rip.shift();
    g.begin();
    sc = Math.min(g.h / 320 * 1.45, g.w / 230); CX = g.w / 2; CY = g.h * .47;
    const pg = S.page.x;
    for (let p = 0; p < 3; p++) {
      const off = (p - pg) * g.w;
      if (Math.abs(off) >= g.w) continue;
      if (p === 0) points(off); else if (p === 1) solid(off); else waves(off);
      g.flushDots();
    }
  });
  return { go };
}

N.Cloud = Cloud;
N.Three = Three;
N.drag = drag;
})();
