function createServo({ sendCommand, addLog, onSyncError }) {
  const directionButtons = [...document.querySelectorAll('.direction-button[data-axis]')];
  const activeAngles = { base: 0, tilt: null };
  let connected = false;
  let ready = false;
  let syncGeneration = 0;
  function renderBaseAnglePercent(anglePercent) {
    document.getElementById("base-value").textContent =
      anglePercent < 0 ? "Turning left" : anglePercent > 0 ? "Turning right" : "Stopped";
  }

  function enableControls(enabled) {
    directionButtons.forEach(button => {
      button.disabled = !enabled || !connected || !ready;
    });
  }

  function setAxisAnglePercent(axis, anglePercent) {
    if (activeAngles[axis] === anglePercent) return;
    if (!sendCommand(`${axis}:${anglePercent}`)) return;
    activeAngles[axis] = anglePercent;
    if (anglePercent !== 0) addLog(`${axis} command ${anglePercent}% requested.`);
  }
  function stopBaseDrive() { setAxisAnglePercent("base", 0); }
  async function onConnect() {
    connected = true;
    ready = false;
    const generation = ++syncGeneration;
    activeAngles.base = 0;
    activeAngles.tilt = null;
    sendCommand("base:0");
    enableControls(false);
    try {
      const response = await fetch("/api/servo", { cache: "no-store" });
      if (!response.ok) throw new Error(`HTTP ${response.status}`);
      const state = await response.json();
      if (!connected || generation !== syncGeneration) return;
      const { base_angle_percent: base, tilt_angle_percent: tilt } = state;
      if (![base, tilt].every(value => Number.isInteger(value) && value >= -100 && value <= 100)) {
        throw new Error("Invalid servo state");
      }
      activeAngles.base = base;
      activeAngles.tilt = tilt;
      renderBaseAnglePercent(base);
      document.getElementById("tilt-value").textContent = `${tilt}%`;
      ready = true;
      enableControls(true);
    } catch (error) {
      if (!connected || generation !== syncGeneration) return;
      addLog(`Servo state could not be loaded: ${error.message}`);
      onSyncError();
    }
  }
  function onDisconnect() {
    connected = false;
    ready = false;
    ++syncGeneration;
    activeAngles.base = 0;
    activeAngles.tilt = null;
    enableControls(false);
    document.getElementById("base-value").textContent = "Disconnected";
    document.getElementById("tilt-value").textContent = "Disconnected";
  }
  function handleMessage(result) {
    if (result.error) throw new Error(result.error);
    if (!ready) return;
    const axis = result.axis ?? "base";
    if (!["base", "tilt"].includes(axis) || !Number.isInteger(result.angle_percent) ||
        result.angle_percent < -100 || result.angle_percent > 100) {
      throw new Error("Invalid servo acknowledgement");
    }
    if (result.reason === "motion_limit") {
      activeAngles[axis] = 0;
      addLog("10-second motion limit reached; release and press again.");
    }
    // Ignore acknowledgements for a direction already released or changed.
    if (result.angle_percent !== activeAngles[axis]) return;
    if (axis === "base") renderBaseAnglePercent(result.angle_percent);
    else document.getElementById("tilt-value").textContent = `${result.angle_percent}%`;
    if (result.angle_percent !== 0) addLog(`${axis} angle command ${result.angle_percent}% confirmed.`);
  }

  function handleDirectionInput(event) {
    const button = event.currentTarget;
    const { axis, mode, anglePercent } = button.dataset;
    const pressed = event.type === "pointerdown" || event.type === "keydown";
    if (event.type.startsWith("key")) {
      if (event.key !== " " && event.key !== "Enter") return;
      event.preventDefault();
      if (event.repeat) return;
    }
    if (pressed) {
      if (button.disabled || (event.type === "pointerdown" && event.button !== 0)) return;
      event.preventDefault();
      if (event.type === "pointerdown") button.setPointerCapture(event.pointerId);
      const target = Number(anglePercent) + (mode === "step" ? activeAngles[axis] : 0);
      setAxisAnglePercent(axis, Math.max(-100, Math.min(100, target)));
    } else if (mode !== "step") {
      setAxisAnglePercent(axis, 0);
    }
  }

  directionButtons.forEach(button => {
    for (const type of ["pointerdown", "pointerup", "pointercancel", "lostpointercapture", "keydown", "keyup", "blur"]) {
      button.addEventListener(type, handleDirectionInput);
    }
  });

  enableControls(false);
  function disable() {
    ready = false;
    ++syncGeneration;
    enableControls(false);
  }
  return { onConnect, onDisconnect, handleMessage, stop: stopBaseDrive, disable };
}
