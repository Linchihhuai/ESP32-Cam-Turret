function createServo({ sendCommand, addLog, onSyncError }) {
  const directionButtons = [...document.querySelectorAll('.direction-button[data-axis]')];
  const axes = { base: ["left", "right"], tilt: ["up", "down"] };
  const activeAngles = { base: 0, tilt: 0 };
  const positionalAxes = { tilt: { min: -50, max: 50, step: 2, interval: 50 } };
  const heldButtons = {};
  const repeatTimers = {};
  const pendingTargets = {};
  let connected = false;
  let ready = false;
  let syncGeneration = 0;
  let syncTimer = null;
  function renderAxis(axis, anglePercent) {
    if (positionalAxes[axis]) {
      document.getElementById(`${axis}-value`).textContent = `Target ${anglePercent}%`;
      return;
    }
    document.getElementById(`${axis}-value`).textContent = anglePercent === 0
      ? "Stopped" : `Turning ${axes[axis][anglePercent < 0 ? 0 : 1]}`;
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
    if (positionalAxes[axis]) pendingTargets[axis] = true;
    if (anglePercent !== 0) addLog(`${axis} command ${anglePercent}% requested.`);
  }
  function stopAxis(axis) {
    window.clearTimeout(repeatTimers[axis]);
    delete repeatTimers[axis];
    delete heldButtons[axis];
    if (!positionalAxes[axis]) setAxisAnglePercent(axis, 0);
  }
  function stop() {
    Object.keys(axes).forEach(stopAxis);
  }
  function advancePosition(axis) {
    const button = heldButtons[axis];
    if (!button || !connected || !ready) return;
    const config = positionalAxes[axis];
    if (!pendingTargets[axis]) {
      const target = Math.max(config.min, Math.min(config.max,
        activeAngles[axis] + Math.sign(Number(button.dataset.anglePercent)) * config.step));
      if (target === activeAngles[axis]) return;
      setAxisAnglePercent(axis, target);
    }
    repeatTimers[axis] = window.setTimeout(() => advancePosition(axis), config.interval);
  }
  async function onConnect() {
    connected = true;
    ready = false;
    const generation = ++syncGeneration;
    Object.keys(axes).forEach(axis => {
      window.clearTimeout(repeatTimers[axis]);
      delete heldButtons[axis];
      delete pendingTargets[axis];
      activeAngles[axis] = 0;
      if (!positionalAxes[axis]) sendCommand(`${axis}:0`);
    });
    enableControls(false);
    // A lost HTTP response must not leave every button disabled forever.
    const syncTimeout = window.setTimeout(() => {
      if (!connected || generation !== syncGeneration) return;
      addLog("Servo state request timed out; reconnecting.");
      onSyncError();
    }, 5000);
    syncTimer = syncTimeout;
    try {
      const response = await fetch("/api/servo", { cache: "no-store" });
      if (!response.ok) throw new Error(`HTTP ${response.status}`);
      const state = await response.json();
      if (!connected || generation !== syncGeneration) return;
      if (!Object.keys(axes).every(axis => Number.isInteger(state[`${axis}_angle_percent`]) &&
          Math.abs(state[`${axis}_angle_percent`]) <= 100)) {
        throw new Error("Invalid servo state");
      }
      Object.keys(axes).forEach(axis => {
        activeAngles[axis] = state[`${axis}_angle_percent`];
        renderAxis(axis, activeAngles[axis]);
      });
      ready = true;
      enableControls(true);
    } catch (error) {
      if (!connected || generation !== syncGeneration) return;
      addLog(`Servo state could not be loaded: ${error.message}`);
      onSyncError();
    } finally {
      window.clearTimeout(syncTimeout);
    }
  }
  function onDisconnect() {
    window.clearTimeout(syncTimer);
    connected = false;
    stop();
    ready = false;
    ++syncGeneration;
    Object.keys(axes).forEach(axis => {
      activeAngles[axis] = 0;
      document.getElementById(`${axis}-value`).textContent = "Disconnected";
    });
    enableControls(false);
  }
  function handleMessage(result) {
    if (result.error) throw new Error(result.error);
    if (!ready) return;
    const axis = result.axis ?? "base";
    if (!Object.hasOwn(axes, axis) || !Number.isInteger(result.angle_percent) ||
        result.angle_percent < -100 || result.angle_percent > 100) {
      throw new Error("Invalid servo acknowledgement");
    }
    if (result.reason === "motion_limit") {
      activeAngles[axis] = 0;
      addLog(`${axis}: 10-second motion limit reached; release and press again.`);
    }
    // Ignore acknowledgements for a direction already released or changed.
    if (result.angle_percent !== activeAngles[axis]) return;
    delete pendingTargets[axis];
    renderAxis(axis, result.angle_percent);
    if (result.angle_percent !== 0) addLog(`${axis} angle command ${result.angle_percent}% confirmed.`);
  }

  function handleDirectionInput(event) {
    const button = event.currentTarget;
    const { axis, anglePercent } = button.dataset;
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
      stopAxis(axis);
      heldButtons[axis] = button;
      if (positionalAxes[axis]) {
        advancePosition(axis);
        return;
      }
      const target = Number(anglePercent);
      setAxisAnglePercent(axis, Math.max(-100, Math.min(100, target)));
    } else if (heldButtons[axis] === button) {
      stopAxis(axis);
    }
  }

  directionButtons.forEach(button => {
    for (const type of ["pointerdown", "pointerup", "pointercancel", "lostpointercapture", "keydown", "keyup", "blur"]) {
      button.addEventListener(type, handleDirectionInput);
    }
  });

  enableControls(false);
  function disable() {
    window.clearTimeout(syncTimer);
    stop();
    ready = false;
    ++syncGeneration;
    enableControls(false);
  }
  return { onConnect, onDisconnect, handleMessage, stop, disable };
}
