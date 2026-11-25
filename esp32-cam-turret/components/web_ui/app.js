// Page lifecycle and coordination. Feature state stays inside each factory.
const log = createLog();
let pageActive = true;
const isPageActive = () => pageActive && !document.hidden;
const addLog = message => log.add(message);

const connection = createConnection({
  isPageActive,
  addLog,
  onConnect() {
    servo.onConnect();
    addLog("Servo control connected.");
    camera.resume();
  },
  onMessage(message) {
    if (message.camera) camera.handleMessage(message);
    else servo.handleMessage(message);
  },
  onDisconnect(takenOver) {
    servo.onDisconnect();
    if (takenOver) {
      camera.stop("Camera stopped; another page has control.");
      addLog("Control moved to another page. Reload this page to take control again.");
    } else {
      camera.pause("Camera paused while reconnecting control...");
    }
  },
  onError: () => servo.stop()
});
const servo = createServo({ sendCommand: connection.send, addLog, onSyncError: connection.close });
const camera = createCamera({ isPageActive, isConnected: connection.isConnected });

function pausePage() {
  servo.stop();
  camera.pause("Camera paused while page is hidden.");
  connection.close();
  servo.disable();
}

function resumePage() {
  connection.connect();
  camera.resume();
}

window.addEventListener("blur", servo.stop);
window.addEventListener("pagehide", () => {
  pageActive = false;
  pausePage();
});
window.addEventListener("pageshow", () => {
  pageActive = true;
  resumePage();
});
document.addEventListener("visibilitychange", () => {
  if (document.hidden) pausePage();
  else resumePage();
});

addLog("Connecting to base control...");
connection.connect();
