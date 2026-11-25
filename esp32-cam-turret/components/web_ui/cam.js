function createCamera({ isPageActive, isConnected }) {
  const cameraStream = document.getElementById("camera-stream");
  const cameraStatus = document.getElementById("camera-status");
  const cameraToggle = document.getElementById("camera-toggle");
  let cameraActive = false;
  let cameraTimer = null;
  let cameraStreamId = null;
  let cameraHasStats = false;
  let cameraAttempt = 0;
  function clearCameraConnection() {
    if (cameraTimer !== null) window.clearTimeout(cameraTimer);
    cameraTimer = null;
    cameraStreamId = null;
    cameraHasStats = false;
    cameraStream.removeAttribute("src");
  }

  function requestCameraStream() {
    if (!cameraActive || !isPageActive() || cameraStreamId !== null) return;
    if (!isConnected()) {
      cameraStatus.textContent = "Waiting for control connection...";
      return;
    }
    cameraStreamId = `${Date.now()}-${++cameraAttempt}`;
    cameraStatus.textContent = "Connecting to camera...";
    cameraStream.src = `${window.location.protocol}//${window.location.hostname}:81/stream?id=${cameraStreamId}`;
  }

  function retryCameraStream() {
    if (!cameraActive || !isPageActive() || cameraTimer !== null) return;
    clearCameraConnection();
    cameraStatus.textContent = "Camera interrupted; reconnecting...";
    cameraTimer = window.setTimeout(() => {
      cameraTimer = null;
      requestCameraStream();
    }, 1000);
  }

  function handleCameraMessage(result) {
    if (!cameraActive || cameraStreamId === null || result.id !== cameraStreamId) return;
    if (result.camera === "ended") {
      retryCameraStream();
    } else if (result.camera === "stats" && Number.isFinite(result.fps)) {
      cameraHasStats = true;
      const age = Number.isFinite(result.frame_age_ms)
        ? ` Frame age at ESP32 send: ${result.frame_age_ms} ms.` : "";
      cameraStatus.textContent = `Live camera: ${result.fps.toFixed(1)} FPS at 320x240 (uncapped).${age}`;
    }
  }

  cameraStream.addEventListener("load", () => {
    if (cameraActive && cameraStreamId !== null && !cameraHasStats && isPageActive()) {
      cameraStatus.textContent = "Camera connected; measuring frame rate...";
    }
  });
  cameraStream.addEventListener("error", () => {
    if (cameraStreamId !== null) retryCameraStream();
  });
  cameraToggle.addEventListener("click", () => {
    cameraActive = !cameraActive;
    clearCameraConnection();
    cameraToggle.textContent = cameraActive ? "Stop feed" : "Start feed";
    cameraToggle.setAttribute("aria-pressed", String(cameraActive));
    cameraStatus.textContent = cameraActive ? "Connecting to camera..." : "Camera feed stopped.";
    if (cameraActive) requestCameraStream();
  });

  function pause(message) {
    clearCameraConnection();
    if (cameraActive) cameraStatus.textContent = message;
  }
  function stop(message) {
    cameraActive = false;
    clearCameraConnection();
    cameraToggle.textContent = "Start feed";
    cameraToggle.setAttribute("aria-pressed", "false");
    cameraStatus.textContent = message;
  }
  return { resume: requestCameraStream, pause, stop, handleMessage: handleCameraMessage };
}
