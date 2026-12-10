// Dadi: uno o piu', con la somma e gli ultimi lanci salvati
let count = load("count", 2);
let dice = [];
let history = load("history", []);
let rolling = 0;

function roll() {
  dice = [];
  for (let i = 0; i < count; i++) dice.push(1 + Math.floor(Math.random() * 6));
  const sum = dice.reduce((a, b) => a + b, 0);
  history.unshift(sum);
  if (history.length > 5) history.pop();
  save("history", history);
  rolling = 0.4;
}

function start() {
  roll();
}

function update(dt) {
  if (rolling > 0) rolling -= dt;
}

const PIPS = { 1: [[0, 0]], 2: [[-1, -1], [1, 1]], 3: [[-1, -1], [0, 0], [1, 1]],
  4: [[-1, -1], [1, -1], [-1, 1], [1, 1]], 5: [[-1, -1], [1, -1], [0, 0], [-1, 1], [1, 1]],
  6: [[-1, -1], [1, -1], [-1, 0], [1, 0], [-1, 1], [1, 1]] };

function drawDie(x, y, s, v) {
  rect(x, y, s, s, WHITE, 10);
  for (const p of PIPS[v]) circle(x + s / 2 + p[0] * s * 0.27, y + s / 2 + p[1] * s * 0.27, s * 0.08, BLACK);
}

function draw() {
  clear();
  text("Dice", 16, 12, TEXT, "title");
  if (button(count + " dice", 150, 10, 74, 30)) {
    menu("How many dice?", ["1", "2", "3", "4"], i => { if (i >= 0) { count = i + 1; save("count", count); roll(); } });
  }
  const s = count > 2 ? 64 : 84;
  const gap = 10;
  const w = dice.length * s + (dice.length - 1) * gap;
  for (let i = 0; i < dice.length; i++) {
    const shake = rolling > 0 ? Math.sin(now() * 60 + i) * 4 : 0;
    drawDie(120 - w / 2 + i * (s + gap) + shake, 80, s, rolling > 0 ? 1 + Math.floor(Math.random() * 6) : dice[i]);
  }
  const sum = dice.reduce((a, b) => a + b, 0);
  text("Total " + sum, 120, 186, ACCENT, "title", "center");
  text("Last: " + history.join("  "), 120, 216, DIM, "small", "center");
  if (button("Roll", 20, 240, 200, 48, ACCENT)) roll();
}
