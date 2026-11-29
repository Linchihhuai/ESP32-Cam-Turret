function createConnection({ isPageActive, onConnect, onMessage, onDisconnect, onError, addLog }) {
  const HEARTBEAT_INTERVAL_MS = 5000;
  const RESPONSE_TIMEOUT_MS = 5000;
  let socket = null;
  let retryTimer = null;
  let healthTimer = null;
  let takenOver = false;

  function isConnected() {
    return socket !== null && socket.readyState === WebSocket.OPEN;
  }

  function scheduleReconnect() {
    if (takenOver || !isPageActive() || retryTimer !== null) return;
    retryTimer = window.setTimeout(() => {
      retryTimer = null;
      connect();
    }, 1000);
  }

  function disconnect(current, code = 1006) {
    if (socket !== current) return;
    // Detach now: a dead network can delay the browser's close event indefinitely.
    socket = null;
    window.clearTimeout(healthTimer);
    healthTimer = null;
    takenOver = code === 1008;
    current.close();
    onDisconnect(takenOver);
    scheduleReconnect();
  }

  function close() {
    window.clearTimeout(retryTimer);
    retryTimer = null;
    if (socket) disconnect(socket);
  }

  function send(message) {
    if (!isConnected()) return false;
    try {
      socket.send(message);
      return true;
    } catch (error) {
      addLog(`Servo command could not be sent: ${error.message}`);
      close();
      return false;
    }
  }

  function scheduleHeartbeat(current) {
    window.clearTimeout(healthTimer);
    healthTimer = window.setTimeout(() => {
      if (socket !== current) return;
      if (!isPageActive()) {
        disconnect(current);
        return;
      }
      if (!send("ping")) return;
      healthTimer = window.setTimeout(() => {
        if (socket !== current) return;
        addLog("Control heartbeat timed out; reconnecting.");
        disconnect(current);
      }, RESPONSE_TIMEOUT_MS);
    }, HEARTBEAT_INTERVAL_MS);
  }

  function connect() {
    if (takenOver || !isPageActive() || socket) return;
    window.clearTimeout(retryTimer);
    retryTimer = null;
    const protocol = window.location.protocol === "https:" ? "wss:" : "ws:";
    const current = new WebSocket(`${protocol}//${window.location.host}/control`);
    socket = current;
    healthTimer = window.setTimeout(() => disconnect(current), RESPONSE_TIMEOUT_MS);
    current.addEventListener("open", () => {
      if (socket !== current || !isPageActive()) {
        current.close();
        return;
      }
      scheduleHeartbeat(current);
      onConnect();
    });
    current.addEventListener("message", event => {
      if (socket !== current || !isPageActive()) return;
      try {
        const message = JSON.parse(event.data);
        if (message.pong === true) scheduleHeartbeat(current);
        else onMessage(message);
      } catch (error) {
        addLog(`Control error: ${error.message}`);
        onError();
        disconnect(current);
      }
    });
    current.addEventListener("close", event => disconnect(current, event.code));
    current.addEventListener("error", () => disconnect(current));
  }

  return { connect, close, send, isConnected };
}
