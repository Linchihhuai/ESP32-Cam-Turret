// Run from the project root: Get-Content -Raw tests/web_ui_controls.cjs | node
const assert = require("assert");
const fs = require("fs");
const vm = require("vm");

const html = fs.readFileSync("components/web_ui/index.html", "utf8");
assert(html.includes('<link rel="stylesheet" href="styles.css">'));
assert(html.includes('<script src="app.js"></script>'));
const scriptNames = [...html.matchAll(/<script src="([^"]+)"><\/script>/g)].map(match => match[1]);
assert.deepStrictEqual(scriptNames, ["log.js", "connection.js", "servo.js", "cam.js", "app.js"]);
const scripts = scriptNames.map(name => fs.readFileSync(`components/web_ui/${name}`, "utf8"));
for (const name of ["index.html", "styles.css", ...scriptNames]) {
  const file = `components/web_ui/${name}`;
  assert.deepStrictEqual(require("zlib").gunzipSync(fs.readFileSync(`${file}.gz`)),
    fs.readFileSync(file), `${name}: embedded asset must match its source`);
}

function setup({ autoPong = true } = {}) {
  let now = 0;
  let nextTimer = 0;
  const timers = new Map();
  class Element {
    constructor() { this.handlers = {}; this.attributes = {}; this.children = []; }
    addEventListener(name, callback) { (this.handlers[name] ||= []).push(callback); }
    emit(name, event = {}) {
      for (const fn of this.handlers[name] || []) {
        fn({ type: name, currentTarget: this, preventDefault() {}, ...event });
      }
    }
    setAttribute(name, value) { this.attributes[name] = value; }
    removeAttribute(name) { delete this.attributes[name]; }
    hasAttribute(name) { return name in this.attributes; }
    set src(value) { this.attributes.src = value; }
    get src() { return this.attributes.src; }
    setPointerCapture() {}
    querySelector() { return null; }
    append(...nodes) { this.children.push(...nodes); }
    prepend(node) { this.children.unshift(node); }
    replaceChildren() { this.children = []; }
  }
  const elements = new Map();
  const buttons = [...html.matchAll(/<button\b[^>]*data-axis="([^"]+)"[^>]*data-direction="([^"]+)"[^>]*data-angle-percent="([^"]+)"[^>]*>/g)].map(match => {
    const button = new Element();
    button.dataset = { axis: match[1], direction: match[2], anglePercent: match[3],
      mode: match[0].includes('data-mode="step"') ? "step" : undefined };
    return button;
  }).sort((a, b) => ["left", "right", "up", "down"].indexOf(a.dataset.direction) -
                   ["left", "right", "up", "down"].indexOf(b.dataset.direction));
  assert.equal(buttons.length, 4, "all directions must declare their axis and angle");
  const document = new Element();
  document.hidden = false;
  document.getElementById = id => {
    if (!elements.has(id)) elements.set(id, new Element());
    return elements.get(id);
  };
  document.querySelectorAll = () => buttons;
  document.createElement = () => new Element();
  const window = new Element();
  window.location = { protocol: "http:", host: "turret", hostname: "turret" };
  window.setTimeout = (fn, delay) => {
    timers.set(++nextTimer, { fn, at: now + delay });
    return nextTimer;
  };
  window.clearTimeout = id => timers.delete(id);
  const requests = [];
  const fetch = (url, options) => new Promise(resolve => requests.push({ url, options, resolve }));
  async function replyState(state = { base_angle_percent: 0, tilt_angle_percent: 0 }, index = requests.length - 1, ok = true) {
    assert.equal(requests[index].url, "/api/servo");
    assert.equal(requests[index].options.cache, "no-store");
    requests[index].resolve({ ok, status: ok ? 200 : 500, json: async () => state });
    for (let i = 0; i < 5; i++) await Promise.resolve();
  }
  class Socket extends Element {
    static OPEN = 1;
    static connections = [];
    constructor(url) { super(); this.url = url; this.readyState = 0; this.sent = []; Socket.connections.push(this); }
    send(data) { assert.equal(this.readyState, Socket.OPEN); this.sent.push(data); if (data === "ping" && autoPong) window.setTimeout(() => this.message({ pong: true }), 0); }
    close() { this.readyState = 2; }
    async open(autoReply = true) {
      this.readyState = 1;
      this.emit("open");
      if (autoReply) await replyState();
    }
    finishClose(code = 1006) { this.readyState = 3; this.emit("close", { code }); }
    message(value) { this.emit("message", { data: JSON.stringify(value) }); }
  }
  const context = vm.createContext({ document, window, WebSocket: Socket, Date, Intl, fetch });
  scripts.forEach((script, index) => vm.runInContext(script, context, { filename: scriptNames[index] }));
  const logs = [];
  context.recordLog = text => logs.push(text);
  vm.runInContext("log.add = recordLog;", context);
  function advance(ms) {
    const end = now + ms;
    while (true) {
      const due = [...timers].filter(([, item]) => item.at <= end).sort((a, b) => a[1].at - b[1].at)[0];
      if (!due) break;
      timers.delete(due[0]);
      now = due[1].at;
      due[1].fn();
    }
    now = end;
  }
  function press(button = buttons[1]) { button.emit("pointerdown", { button: 0, pointerId: 1, preventDefault() {} }); }
  function release(button = buttons[1]) { button.emit("pointerup"); }
  return { document, window, buttons, elements, Socket, logs, timers, advance, press, release, requests, replyState };
}

(async () => {
{
  const app = setup();
  const socket = app.Socket.connections[0];
  await socket.open();
  socket.finishClose(1008);
  app.advance(5000);
  app.document.hidden = true;
  app.document.emit("visibilitychange");
  app.document.hidden = false;
  app.document.emit("visibilitychange");
  assert.equal(app.Socket.connections.length, 1, "replaced controllers must not take over again automatically");
}

{
  const app = setup();
  const socket = app.Socket.connections[0];
  await socket.open();
  for (let i = 0; i < 3; i++) { app.press(); app.release(); }
  // All presses and stops are sent before ANY acknowledgement arrives.
  assert.deepStrictEqual(socket.sent, ["base:0", "base:10", "base:0", "base:10", "base:0", "base:10", "base:0"]);
  assert.equal(app.timers.size, 1, "only connection heartbeat remains; base movement uses no timer");
  assert(!app.logs.some(text => text.includes("Stop requested")));
  socket.message({ angle_percent: 10 });
  assert(!app.logs.some(text => text.includes("confirmed")), "released motion must not be shown as current");
  socket.message({ angle_percent: 0 });
  assert.equal(app.elements.get("base-value").textContent, "Stopped");
}

{
  const app = setup();
  const socket = app.Socket.connections[0];
  await socket.open();
  const button = app.buttons[1];
  button.emit("keydown", { key: "Enter", repeat: false, preventDefault() {} });
  for (let i = 0; i < 30; i++) button.emit("keydown", { key: "Enter", repeat: true, preventDefault() {} });
  assert.deepStrictEqual(socket.sent, ["base:0", "base:10"]);
  socket.message({ angle_percent: 0, reason: "motion_limit" });
  assert.equal(app.elements.get("base-value").textContent, "Stopped");
  button.emit("keydown", { key: "Enter", repeat: true, preventDefault() {} });
  assert.deepStrictEqual(socket.sent, ["base:0", "base:10"], "key repeat must not restart motion after the limit");
  button.emit("keyup", { key: "Enter" });
  app.press();
  assert.equal(socket.sent.at(-1), "base:10");
}

{
  const app = setup();
  const old = app.Socket.connections[0];
  await old.open();
  app.press();
  old.finishClose();
  assert(app.buttons.every(button => button.disabled));
  app.advance(1000);
  const next = app.Socket.connections[1];
  await next.open();
  assert.deepStrictEqual(next.sent, ["base:0"], "reconnection must not replay movement");
  old.message({ angle_percent: 10 });
  assert.equal(app.elements.get("base-value").textContent, "Stopped");
}

{
  const app = setup();
  const socket = app.Socket.connections[0];
  await socket.open();
  const toggle = app.elements.get("camera-toggle");
  const image = app.elements.get("camera-stream");
  toggle.emit("click");
  const first = image.src;
  assert(first.includes(":81/stream?id="));
  const firstId = new URL(first).searchParams.get("id");
  app.advance(5000);
  assert.equal(image.src, first, "stream must stay connected instead of polling individual frames");
  image.emit("load");
  assert.equal(app.timers.size, 1);
  socket.message({ camera: "stats", id: firstId, fps: 19.6, frame_age_ms: 42 });
  assert(app.elements.get("camera-status").textContent.includes("19.6 FPS"));
  assert(app.elements.get("camera-status").textContent.includes("Frame age at ESP32 send: 42 ms"));
  image.emit("load");
  assert(app.elements.get("camera-status").textContent.includes("19.6 FPS"));
  app.press();
  app.release();
  assert.deepStrictEqual(socket.sent.slice(-2), ["base:10", "base:0"], "stream statistics must not delay control");
  socket.message({ camera: "ended", id: "old-stream" });
  assert.equal(app.timers.size, 1, "old stream notices must not reconnect the current stream");
  socket.message({ camera: "ended", id: firstId });
  assert.equal(app.timers.size, 2, "server closure must reconnect even if img emits no error");
  app.advance(1000);
  assert.notEqual(image.src, first);
  socket.message({ camera: "ended", id: firstId });
  assert.equal(app.timers.size, 1);
  toggle.emit("click");
  app.advance(5000);
  assert(!image.hasAttribute("src"), "Stop feed must cancel the next frame");
  toggle.emit("click");
  image.emit("error");
  assert.equal(app.timers.size, 2);
  app.press();
  app.document.hidden = true;
  app.document.emit("visibilitychange");
  assert.equal(socket.sent.at(-1), "base:0", "hiding the page must send stop");
  assert.equal(socket.readyState, 2);
  assert.equal(app.timers.size, 0);
  assert(!image.hasAttribute("src"));
  app.document.hidden = false;
  app.document.emit("visibilitychange");
  assert.equal(app.Socket.connections.length, 2);
  assert(!image.hasAttribute("src"), "camera must wait until control is connected again");
  await app.Socket.connections[1].open();
  assert(image.src.includes(":81/stream?id="));
}

{
  const app = setup();
  const socket = app.Socket.connections[0];
  const toggle = app.elements.get("camera-toggle");
  const image = app.elements.get("camera-stream");
  toggle.emit("click");
  assert(!image.hasAttribute("src"), "do not start camera without a live control connection");
  await socket.open();
  assert(image.src.includes(":81/stream?id="));
  socket.finishClose();
  assert(!image.hasAttribute("src"));
  app.advance(1000);
  const next = app.Socket.connections[1];
  await next.open();
  assert(image.src.includes(":81/stream?id="));
  assert.deepStrictEqual(next.sent, ["base:0"]);
  next.finishClose(1008);
  app.advance(5000);
  assert(!image.hasAttribute("src"), "another controller must also release the camera");
}

{
  const app = setup();
  const socket = app.Socket.connections[0];
  const up = app.buttons[2];
  const down = app.buttons[3];
  await socket.open(false);
  app.press(up);
  assert.deepStrictEqual(socket.sent, ["base:0"]);
  await app.replyState();
  app.press();
  app.press(up);
  assert.equal(socket.sent.at(-1), "tilt:-2");
  app.advance(200);
  assert.equal(socket.sent.filter(x => x.startsWith("tilt:")).length, 1, "no backlog without acknowledgement");
  socket.message({ axis: "tilt", angle_percent: -2 });
  app.advance(50);
  assert.equal(socket.sent.at(-1), "tilt:-4");
  socket.message({ axis: "tilt", angle_percent: -4 });
  assert.equal(app.elements.get("tilt-value").textContent, "Target -4%");
  app.release(up);
  const releasedCount = socket.sent.length;
  app.advance(500);
  assert.equal(socket.sent.length, releasedCount, "release holds target without recentering or stopping base");
  app.press(down);
  assert.equal(socket.sent.at(-1), "tilt:-2", "down advances from last target");
  socket.message({ axis: "tilt", angle_percent: -2 });
  app.window.emit("blur");
  assert.equal(socket.sent.at(-1), "base:0");
  const blurredCount = socket.sent.length;
  app.advance(500);
  assert.equal(socket.sent.length, blurredCount, "focus loss cancels tilt updates");
  app.press(up);
  socket.message({ axis: "tilt", angle_percent: -4 });
  app.document.hidden = true;
  app.document.emit("visibilitychange");
  assert.equal(app.timers.size, 0, "hidden page cancels position updates");
  socket.finishClose();
  app.document.hidden = false;
  app.document.emit("visibilitychange");
  const next = app.Socket.connections[1];
  await next.open(false);
  await app.replyState({ base_angle_percent: 0, tilt_angle_percent: -4 });
  assert.deepStrictEqual(next.sent, ["base:0"], "reconnect preserves tilt target without replaying hold");
  app.press(up);
  for (let value = -6; value >= -50; value -= 2) {
    assert.equal(next.sent.at(-1), 'tilt:' + value);
    next.message({ axis: "tilt", angle_percent: value });
    app.advance(50);
  }
  assert.equal(next.sent.at(-1), "tilt:-50");
  assert.equal(app.timers.size, 1, "only heartbeat remains at the position limit");
  app.release(up);
  app.press(down);
  assert.equal(next.sent.at(-1), "tilt:-48", "can move away from limit");
  next.finishClose();
  assert.equal(app.timers.size, 1, "only reconnect timer remains after disconnect");

}

{
  const app = setup();
  const old = app.Socket.connections[0];
  await old.open(false);
  assert(app.buttons.every(button => button.disabled));
  old.finishClose();
  app.advance(1000);
  const next = app.Socket.connections[1];
  await next.open(false);
  await app.replyState({ base_angle_percent: 0, tilt_angle_percent: 80 }, 0);
  assert(app.buttons.every(button => button.disabled), "old HTTP responses cannot initialize a new connection");
  await app.replyState({ base_angle_percent: 0, tilt_angle_percent: -20 }, 1);
  assert.equal(app.elements.get("tilt-value").textContent, "Target -20%");
  assert(app.buttons.every(button => !button.disabled));
}
for (const [state, ok] of [[{ base_angle_percent: 0 }, true], [{ base_angle_percent: 101, tilt_angle_percent: 0 }, true], [{}, false]]) {
  const app = setup();
  const socket = app.Socket.connections[0];
  await socket.open(false);
  await app.replyState(state, 0, ok);
  assert(app.buttons.every(button => button.disabled), "invalid snapshots must not enable controls");
  assert.equal(socket.readyState, 2, "failed snapshots close the connection for recovery");
}
{
  const app = setup();
  await app.Socket.connections[0].open(false);
  app.document.hidden = true;
  app.document.emit("visibilitychange");
  await app.replyState();
  assert(app.buttons.every(button => button.disabled), "late HTTP response must not enable a hidden page");
}

{
  const app = setup({ autoPong: false });
  const old = app.Socket.connections[0];
  await old.open();
  app.press();
  app.advance(5000);
  assert.equal(old.sent.at(-1), "ping");
  // Camera messages do not substitute for a reply on the control heartbeat.
  old.message({ camera: "ended", id: "stale" });
  app.advance(5000);
  assert(app.buttons.every(button => button.disabled));
  app.advance(1000);
  const next = app.Socket.connections[1];
  await next.open();
  old.finishClose(1008);
  old.message({ pong: true });
  assert(app.buttons.every(button => !button.disabled), "late old events must not affect the new connection");
  assert.deepStrictEqual(next.sent, ["base:0"], "recovery must never replay held motion");
}
{
  const app = setup();
  const old = app.Socket.connections[0];
  app.advance(6000);
  assert.equal(app.Socket.connections.length, 2, "hung connection attempts must retry");
  old.finishClose();
  await app.Socket.connections[1].open();
  assert(app.buttons.every(button => !button.disabled));
}
{
  const app = setup();
  const old = app.Socket.connections[0];
  await old.open(false);
  app.advance(6000);
  assert.equal(app.Socket.connections.length, 2, "hung servo snapshot must reconnect");
  await app.Socket.connections[1].open(false);
  await app.replyState({ base_angle_percent: 0, tilt_angle_percent: -12 }, 1);
  await app.replyState({ base_angle_percent: 0, tilt_angle_percent: 30 }, 0);
  assert.equal(app.elements.get("tilt-value").textContent, "Target -12%");
}
{
  const app = setup();
  await app.Socket.connections[0].open();
  app.advance(30000);
  assert.equal(app.Socket.connections.length, 1, "healthy idle connection stays open");
  assert(app.buttons.every(button => !button.disabled));
}
console.log("PASS: combined servo snapshots, stale/error responses, controls, motion limit, camera recovery");
})().catch(error => { console.error(error); process.exitCode = 1; });
