function createLog() {
  const logList = document.getElementById("log-list");
  function addLog(message) {
    const emptyMessage = logList.querySelector(".log-empty");
    if (emptyMessage) emptyMessage.remove();

    const entry = document.createElement("div");
    entry.className = "log-entry";
    const time = document.createElement("time");
    time.className = "log-time";
    time.dateTime = new Date().toISOString();
    time.textContent = new Intl.DateTimeFormat(undefined, {
      hour: "2-digit",
      minute: "2-digit",
      second: "2-digit",
      hour12: false
    }).format(new Date());
    const text = document.createElement("div");
    text.className = "log-message";
    text.textContent = message;
    entry.append(time, text);
    logList.prepend(entry);

    while (logList.children.length > 50) {
      logList.lastElementChild.remove();
    }
  }

  document.getElementById("clear-log").addEventListener("click", () => {
    logList.replaceChildren();
    const emptyMessage = document.createElement("p");
    emptyMessage.className = "log-empty";
    emptyMessage.textContent = "No activity yet. Hold a base direction button to begin.";
    logList.append(emptyMessage);
  });

  return { add: addLog };
}
