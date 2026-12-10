// Snake: a typical generated game, to measure memory with a bigger script
const COLS = 15;
const ROWS = 17;
const CELL = 14;
const OX = (W - COLS * CELL) / 2;
const OY = 48;

let snake = [];
let dir = { x: 1, y: 0 };
let nextDir = { x: 1, y: 0 };
let food = { x: 5, y: 5 };
let score = 0;
let best = load("best", 0);
let state = "ready"; // ready, playing, over
let stepTime = 0;
let speed = 0.16;
let touchStart = null;

function reset() {
  snake = [];
  for (let i = 0; i < 4; i++) {
    snake.push({ x: 7 - i, y: 8 });
  }
  dir = { x: 1, y: 0 };
  nextDir = { x: 1, y: 0 };
  score = 0;
  speed = 0.16;
  placeFood();
}

function placeFood() {
  while (true) {
    const f = { x: Math.floor(Math.random() * COLS), y: Math.floor(Math.random() * ROWS) };
    if (!snake.some(s => s.x === f.x && s.y === f.y)) {
      food = f;
      return;
    }
  }
}

function start() {
  reset();
}

function turn(x, y) {
  if (x !== 0 && dir.x === 0) nextDir = { x: x, y: 0 };
  if (y !== 0 && dir.y === 0) nextDir = { x: 0, y: y };
}

function touch(type, x, y) {
  if (type === "down") {
    touchStart = { x: x, y: y };
  } else if (type === "up" && touchStart) {
    const dx = x - touchStart.x;
    const dy = y - touchStart.y;
    if (Math.abs(dx) > 20 || Math.abs(dy) > 20) {
      if (Math.abs(dx) > Math.abs(dy)) turn(dx > 0 ? 1 : -1, 0);
      else turn(0, dy > 0 ? 1 : -1);
    }
    touchStart = null;
  }
}

function step() {
  dir = nextDir;
  const head = snake[0];
  const nx = head.x + dir.x;
  const ny = head.y + dir.y;
  if (nx < 0 || ny < 0 || nx >= COLS || ny >= ROWS || snake.some(s => s.x === nx && s.y === ny)) {
    state = "over";
    if (score > best) {
      best = score;
      save("best", best);
    }
    return;
  }
  snake.unshift({ x: nx, y: ny });
  if (nx === food.x && ny === food.y) {
    score += 10;
    speed = Math.max(0.07, speed - 0.005);
    placeFood();
  } else {
    snake.pop();
  }
}

function update(dt) {
  if (state !== "playing") return;
  stepTime += dt;
  while (stepTime >= speed && state === "playing") {
    stepTime -= speed;
    step();
  }
}

function drawBoard() {
  rect(OX - 2, OY - 2, COLS * CELL + 4, ROWS * CELL + 4, CARD, 8);
  circle(OX + food.x * CELL + CELL / 2, OY + food.y * CELL + CELL / 2, CELL / 2 - 1, RED);
  for (let i = 0; i < snake.length; i++) {
    const s = snake[i];
    const c = i === 0 ? GREEN : rgb(40, 160, 70);
    rect(OX + s.x * CELL + 1, OY + s.y * CELL + 1, CELL - 2, CELL - 2, c, 3);
  }
}

function draw() {
  clear();
  text("Snake", 12, 12, TEXT, "title");
  text(`Score ${score}`, 228, 10, TEXT, "small", "right");
  text(`Best ${best}`, 228, 26, DIM, "small", "right");
  drawBoard();
  if (state === "ready" || state === "over") {
    rect(30, 120, 180, 100, BG, 14, 0.85);
    text(state === "over" ? "Game over" : "Swipe to steer", 120, 136, TEXT, "body", "center");
    if (button(state === "over" ? "Play again" : "Start", 50, 166, 140, 40, ACCENT)) {
      reset();
      state = "playing";
      stepTime = 0;
    }
  }
}

function pause() {
  if (state === "playing") state = "ready";
}
