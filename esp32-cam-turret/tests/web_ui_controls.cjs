// Run from the project root: Get-Content -Raw tests/web_ui_controls.cjs | node
const assert = require("assert");
const fs = require("fs");
const vm = require("vm");

const html = fs.readFileSync("components/web_ui/index.html", "utf8");
const script = html.split("<script>")[1].split("</script>")[0];

function setup() {
  let now = 0;
  let nextTimer = 0;
  const timers = new Map();
  class Element {
    constructor() { this.handlers = {}; this.attributes = {}; this.children = []; }
    addEventListener(name, callback) { (this.handlers[name] ||= []).push(callback); }
    emit(name, event = {}) { for (const fn of this.handlers[name] || []) fn(event); }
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
  const buttons = ["left", "right"].map(direction => {
    const button = new Element();
    button.dataset = { direction };
    return button;
  });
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
  class Socket extends Element {
    static OPEN = 1;
    static connections = [];
    constructor(url) { super(); this.url = url; this.readyState = 0; this.sent = []; Socket.connections.push(this); }
    send(data) { assert.equal(this.readyState, Socket.OPEN); this.sent.push(data); }
    close() { this.readyState = 2; }
    open() { this.readyState = 1; this.emit("open"); }
    finishClose(code = 1006) { this.readyState = 3; this.emit("close", { code }); }
    message(value) { this.emit("message", { data: JSON.stringify(value) }); }
  }
  const context = vm.createContext({ document, window, WebSocket: Socket, Date, Intl });
  vm.runInContext(script, context);
  const logs = [];
  context.recordLog = text => logs.push(text);
  vm.runInContext("addLog = recordLog;", context);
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
  return { document, window, buttons, elements, Socket, logs, timers, advance, press, release };
}

{
  const app = setup();
  const socket = app.Socket.connections[0];
  socket.open();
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
  socket.open();
  for (let i = 0; i < 3; i++) { app.press(); app.release(); }
  // All presses and stops are sent before ANY acknowledgement arrives.
  assert.deepStrictEqual(socket.sent, ["0", "10", "0", "10", "0", "10", "0"]);
  assert.equal(app.timers.size, 0, "movement must not depend on a browser timer");
  assert(!app.logs.some(text => text.includes("Stop requested")));
  socket.message({ angle_percent: 10 });
  assert(!app.logs.some(text => text.includes("confirmed")), "released motion must not be shown as current");
  socket.message({ angle_percent: 0 });
  assert.equal(app.elements.get("base-value").textContent, "Stopped");
}

{
  const app = setup();
  const socket = app.Socket.connections[0];
  socket.open();
  const button = app.buttons[1];
  button.emit("keydown", { key: "Enter", repeat: false, preventDefault() {} });
  for (let i = 0; i < 30; i++) button.emit("keydown", { key: "Enter", repeat: true, preventDefault() {} });
  assert.deepStrictEqual(socket.sent, ["0", "10"]);
  socket.message({ angle_percent: 0, reason: "motion_limit" });
  assert.equal(app.elements.get("base-value").textContent, "Stopped");
  button.emit("keydown", { key: "Enter", repeat: true, preventDefault() {} });
  assert.deepStrictEqual(socket.sent, ["0", "10"], "key repeat must not restart motion after the limit");
  button.emit("keyup", { key: "Enter" });
  app.press();
  assert.equal(socket.sent.at(-1), "10");
}

{
  const app = setup();
  const old = app.Socket.connections[0];
  old.open();
  app.press();
  old.finishClose();
  assert(app.buttons.every(button => button.disabled));
  app.advance(1000);
  const next = app.Socket.connections[1];
  next.open();
  assert.deepStrictEqual(next.sent, ["0"], "reconnection must not replay movement");
  old.message({ angle_percent: 10 });
  assert.equal(app.elements.get("base-value").textContent, "Disconnected");
}

{
  const app = setup();
  const socket = app.Socket.connections[0];
  socket.open();
  const toggle = app.elements.get("camera-toggle");
  const image = app.elements.get("camera-stream");
  toggle.emit("click");
  const first = image.src;
  assert(first.includes(":81/stream?id="));
  const firstId = new URL(first).searchParams.get("id");
  app.advance(5000);
  assert.equal(image.src, first, "stream must stay connected instead of polling individual frames");
  image.emit("load");
  assert.equal(app.timers.size, 0);
  socket.message({ camera: "stats", id: firstId, fps: 19.6, frame_age_ms: 42 });
  assert(app.elements.get("camera-status").textContent.includes("19.6 FPS"));
  assert(app.elements.get("camera-status").textContent.includes("Frame age at ESP32 send: 42 ms"));
  image.emit("load");
  assert(app.elements.get("camera-status").textContent.includes("19.6 FPS"));
  app.press();
  app.release();
  assert.deepStrictEqual(socket.sent.slice(-2), ["10", "0"], "stream statistics must not delay control");
  socket.message({ camera: "ended", id: "old-stream" });
  assert.equal(app.timers.size, 0, "old stream notices must not reconnect the current stream");
  socket.message({ camera: "ended", id: firstId });
  assert.equal(app.timers.size, 1, "server closure must reconnect even if img emits no error");
  app.advance(1000);
  assert.notEqual(image.src, first);
  socket.message({ camera: "ended", id: firstId });
  assert.equal(app.timers.size, 0);
  toggle.emit("click");
  app.advance(5000);
  assert(!image.hasAttribute("src"), "Stop feed must cancel the next frame");
  toggle.emit("click");
  image.emit("error");
  assert.equal(app.timers.size, 1);
  app.press();
  app.document.hidden = true;
  app.document.emit("visibilitychange");
  assert.equal(socket.sent.at(-1), "0", "hiding the page must send stop");
  assert.equal(socket.readyState, 2);
  assert.equal(app.timers.size, 0);
  assert(!image.hasAttribute("src"));
  app.document.hidden = false;
  app.document.emit("visibilitychange");
  assert.equal(app.Socket.connections.length, 2);
  assert(!image.hasAttribute("src"), "camera must wait until control is connected again");
  app.Socket.connections[1].open();
  assert(image.src.includes(":81/stream?id="));
}

{
  const app = setup();
  const socket = app.Socket.connections[0];
  const toggle = app.elements.get("camera-toggle");
  const image = app.elements.get("camera-stream");
  toggle.emit("click");
  assert(!image.hasAttribute("src"), "do not start camera without a live control connection");
  socket.open();
  assert(image.src.includes(":81/stream?id="));
  socket.finishClose();
  assert(!image.hasAttribute("src"));
  app.advance(1000);
  const next = app.Socket.connections[1];
  next.open();
  assert(image.src.includes(":81/stream?id="));
  assert.deepStrictEqual(next.sent, ["0"]);
  next.finishClose(1008);
  app.advance(5000);
  assert(!image.hasAttribute("src"), "another controller must also release the camera");
}

console.log("PASS: immediate controls, motion limit, stream stats, ended-stream retry, stale notices, hidden-page cleanup, reconnect");
