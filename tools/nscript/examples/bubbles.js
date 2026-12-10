// Una prova di tutto il runtime: animazione, tocchi, pulsanti, salvataggio, testo a capo
let bubbles = [];
let popped = load("popped", 0);
let best = load("best", 0);
let paused = false;

function spawn() {
  bubbles.push({ x: 20 + Math.random() * 200, y: 300, r: 8 + Math.random() * 14,
                 v: 20 + Math.random() * 40, c: [RED, GREEN, BLUE, YELLOW, PURPLE][Math.floor(Math.random() * 5)] });
}

function start() {
  for (let i = 0; i < 5; i++) spawn();
}

function update(dt) {
  if (paused) return;
  for (const b of bubbles) b.y -= b.v * dt;
  bubbles = bubbles.filter(b => b.y + b.r > 60);
  while (bubbles.length < 6) spawn();
}

function touch(type, x, y) {
  if (type != "down") return;
  for (let i = bubbles.length - 1; i >= 0; i--) {
    const b = bubbles[i];
    if (Math.hypot(b.x - x, b.y - y) < b.r + 6) {
      bubbles.splice(i, 1);
      popped++;
      if (popped > best) best = popped;
      return;
    }
  }
}

function draw() {
  clear();
  text("Bubbles", 16, 12, TEXT, "title");
  text(`${popped} popped - best ${best}`, 224, 18, DIM, "small", "right");
  line(16, 44, 224, 44, FAINT, 1);
  for (const b of bubbles) {
    circle(b.x, b.y, b.r, b.c, 0.85);
    circle(b.x - b.r / 3, b.y - b.r / 3, b.r / 4, WHITE, 0.6);
  }
  if (paused) {
    rect(20, 90, 200, 110, CARD, 14);
    paragraph("Paused. Tap the bubbles as they rise; your best score is kept.", 32, 102, 176, TEXT, "body", "center");
  }
  if (button(paused ? "Play" : "Pause", 16, 248, 100, 40, ACCENT)) paused = !paused;
  if (button("Reset", 124, 248, 100, 40)) {
    confirm("Reset?", "Start counting from zero.", ok => { if (ok) popped = 0; });
  }
}

function pause() {
  save("popped", popped);
  save("best", best);
}
