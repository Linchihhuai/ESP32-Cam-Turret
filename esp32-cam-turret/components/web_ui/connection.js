function createConnection({ isPageActive, onConnect, onMessage, onDisconnect, onError, addLog }) {
  let socket = null;
  let retryTimer = null;
  let takenOver = false;

  function isConnected() {
    return socket !== null && socket.readyState === WebSocket.OPEN;
  }

  function close() {
    if (retryTimer !== null) window.clearTimeout(retryTimer);
    retryTimer = null;
    if (socket) socket.close();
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

  function connect() {
    if (takenOver || !isPageActive() || (socket && socket.readyState <= WebSocket.OPEN)) return;
    if (retryTimer !== null) window.clearTimeout(retryTimer);
    retryTimer = null;
    const protocol = window.location.protocol === "https:" ? "wss:" : "ws:";
    const current = new WebSocket(`${protocol}//${window.location.host}/control`);
    socket = current;
    current.addEventListener("open", () => {
      if (socket !== current || !isPageActive()) {
        current.close();
        return;
      }
      onConnect();
    });
    current.addEventListener("message", event => {
      if (socket !== current || !isPageActive()) return;
      try {
        onMessage(JSON.parse(event.data));
      } catch (error) {
        addLog(`Control error: ${error.message}`);
        onError();
        current.close();
      }
    });
    current.addEventListener("close", event => {
      if (socket !== current) return;
      socket = null;
      takenOver = event.code === 1008;
      onDisconnect(takenOver);
      if (takenOver || !isPageActive()) return;
      addLog("Control disconnected; reconnecting. Motion will not resume automatically.");
      retryTimer = window.setTimeout(() => {
        retryTimer = null;
        connect();
      }, 1000);
    });
    // Browsers follow WebSocket errors with a close event, which handles recovery.
    current.addEventListener("error", () => current.close());
  }

  return { connect, close, send, isConnected };
}
