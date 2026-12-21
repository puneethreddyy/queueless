/* ==========================================================
   QueueLess — Phase 3 Staff Operations Dashboard Logic
   Connects cleanly to:
     - GET  /api/queue
     - POST /api/call-next
     - POST /api/serve?token=QL001
     - POST /api/skip?token=QL001
     - POST /api/cancel?token=QL001
     - POST /api/pause
     - POST /api/resume
   ========================================================== */

const STAFF_KEY_STORAGE = "queueless_staff_key_v1";

const el = {
    queueStatePill: document.getElementById("queueStatePill"),
    lockBtn: document.getElementById("lockBtn"),

    authGate: document.getElementById("authGate"),
    authForm: document.getElementById("authForm"),
    staffKeyInput: document.getElementById("staffKeyInput"),
    authErrorHint: document.getElementById("authErrorHint"),
    unlockBtn: document.getElementById("unlockBtn"),

    staffContent: document.getElementById("staffContent"),
    callNextBtn: document.getElementById("callNextBtn"),
    pauseToggleBtn: document.getElementById("pauseToggleBtn"),
    refreshBtn: document.getElementById("refreshBtn"),

    kpiWaiting: document.getElementById("kpiWaiting"),
    kpiNext: document.getElementById("kpiNext"),
    kpiSkipped: document.getElementById("kpiSkipped"),
    kpiCompleted: document.getElementById("kpiCompleted"),
    kpiCompletedBreakdown: document.getElementById("kpiCompletedBreakdown"),
    kpiBacklog: document.getElementById("kpiBacklog"),
    kpiAvgTime: document.getElementById("kpiAvgTime"),

    lastSyncedText: document.getElementById("lastSyncedText"),
    authModeLabel: document.getElementById("authModeLabel"),

    tabButtons: Array.from(document.querySelectorAll(".tab-btn")),
    tabCountActive: document.getElementById("tabCountActive"),
    tabCountSkipped: document.getElementById("tabCountSkipped"),
    tabCountCompleted: document.getElementById("tabCountCompleted"),

    panelActive: document.getElementById("panel-active"),
    panelSkipped: document.getElementById("panel-skipped"),
    panelCompleted: document.getElementById("panel-completed"),

    activeTableBody: document.getElementById("activeTableBody"),
    skippedTableBody: document.getElementById("skippedTableBody"),
    completedTableBody: document.getElementById("completedTableBody"),

    activeEmpty: document.getElementById("activeEmpty"),
    skippedEmpty: document.getElementById("skippedEmpty"),
    completedEmpty: document.getElementById("completedEmpty"),

    staffCancelBanner: document.getElementById("staffCancelBanner"),
    staffCancelToken: document.getElementById("staffCancelToken"),
    staffConfirmCancelBtn: document.getElementById("staffConfirmCancelBtn"),
    staffDismissCancelBtn: document.getElementById("staffDismissCancelBtn"),

    staffConnIndicator: document.getElementById("staffConnIndicator"),
    staffConnText: document.getElementById("staffConnText"),
    toastContainer: document.getElementById("toastContainer")
};

let lastSnapshot = null;
let pendingCancelToken = null;
let isBusy = false;
let liveSocket = null;
let wsReconnectDelay = 2000;
let wsReconnectTimer = null;
let fallbackPollTimer = null;
let isUnlocked = false;

/* ---------- Staff key helpers (sessionStorage clears when tab closes) ---------- */
function getStaffKey() {
    try {
        return sessionStorage.getItem(STAFF_KEY_STORAGE) || "";
    } catch {
        return "";
    }
}

function setStaffKey(key) {
    try {
        if (key) sessionStorage.setItem(STAFF_KEY_STORAGE, key);
        else sessionStorage.removeItem(STAFF_KEY_STORAGE);
    } catch {
        // Ignore storage restrictions
    }
}

function authHeaders() {
    const key = getStaffKey();
    return key ? { "X-Staff-Key": key } : {};
}

/* ---------- UI Helpers ---------- */
function setConnectionState(state) {
    if (state === "online" && liveSocket && liveSocket.readyState === WebSocket.OPEN) {
        return;
    }
    el.staffConnIndicator.classList.remove("online", "offline");
    if (state === "live") {
        el.staffConnIndicator.classList.add("online");
        el.staffConnText.textContent = "Live (WebSocket)";
    } else if (state === "polling") {
        el.staffConnIndicator.classList.add("online");
        el.staffConnText.textContent = "Live (Polling fallback)";
    } else if (state === "online") {
        el.staffConnIndicator.classList.add("online");
        el.staffConnText.textContent = "Server connected";
    } else if (state === "offline") {
        el.staffConnIndicator.classList.add("offline");
        el.staffConnText.textContent = "Server unreachable";
    } else {
        el.staffConnText.textContent = "Ready";
    }
}

function showToast(title, message, type = "info") {
    const toast = document.createElement("div");
    toast.className = "toast toast-" + type;
    toast.setAttribute("role", "status");

    const dot = document.createElement("span");
    dot.className = "toast-dot";
    dot.setAttribute("aria-hidden", "true");

    const body = document.createElement("div");
    body.className = "toast-body";

    const strong = document.createElement("strong");
    strong.textContent = title;

    const span = document.createElement("span");
    span.textContent = message;

    body.appendChild(strong);
    body.appendChild(span);
    toast.appendChild(dot);
    toast.appendChild(body);
    el.toastContainer.appendChild(toast);

    window.setTimeout(() => {
        toast.style.opacity = "0";
        toast.style.transform = "translateY(8px)";
        toast.style.transition = "opacity 0.25s ease, transform 0.25s ease";
        window.setTimeout(() => toast.remove(), 260);
    }, 3600);
}

function showAuthGate(message) {
    isUnlocked = false;
    el.authGate.classList.remove("hidden");
    el.staffContent.classList.add("hidden");
    el.lockBtn.classList.add("hidden");
    el.authErrorHint.textContent = message || "";
    el.authErrorHint.classList.toggle("error", Boolean(message));
}

function showDashboard() {
    isUnlocked = true;
    el.authGate.classList.add("hidden");
    el.staffContent.classList.remove("hidden");
}

function setBusy(busy) {
    isBusy = busy;
    el.refreshBtn.disabled = busy;
    el.pauseToggleBtn.disabled = busy;
    el.staffConfirmCancelBtn.disabled = busy;
    el.callNextBtn.disabled = busy || !lastSnapshot || lastSnapshot.counts.waiting === 0;
}

function createBadge(status) {
    const badge = document.createElement("span");
    badge.className = "status-badge";
    if (status === "waiting") {
        badge.classList.add("badge-waiting");
        badge.textContent = "Waiting";
    } else if (status === "skipped") {
        badge.classList.add("badge-skipped");
        badge.textContent = "Skipped";
    } else if (status === "served") {
        badge.classList.add("badge-served");
        badge.textContent = "Served";
    } else {
        badge.classList.add("badge-cancelled");
        badge.textContent = "Cancelled";
    }
    return badge;
}

function makeActionBtn(label, className, onClick) {
    const btn = document.createElement("button");
    btn.type = "button";
    btn.className = "btn btn-sm " + className;
    btn.textContent = label;
    btn.addEventListener("click", onClick);
    return btn;
}

function clearElement(node) {
    while (node.firstChild) {
        node.removeChild(node.firstChild);
    }
}

/* ---------- Render Snapshot ---------- */
function renderSnapshot(data) {
    lastSnapshot = data;
    showDashboard();

    const waiting = data.counts.waiting || 0;
    const served = data.counts.served || 0;
    const cancelled = data.counts.cancelled || 0;
    const skipped = data.counts.skipped || 0;
    const completed = served + cancelled;
    const avg = data.avgServiceTime || 3;

    // Header state pill + pause button
    el.queueStatePill.classList.remove("state-open", "state-paused");
    if (data.paused) {
        el.queueStatePill.classList.add("state-paused");
        el.queueStatePill.textContent = "Paused";
        el.pauseToggleBtn.textContent = "Resume Queue";
    } else {
        el.queueStatePill.classList.add("state-open");
        el.queueStatePill.textContent = "Open";
        el.pauseToggleBtn.textContent = "Pause Queue";
    }

    // Show Lock button only when backend auth is enabled
    el.lockBtn.classList.toggle("hidden", !data.authRequired);
    el.authModeLabel.textContent = data.authRequired
        ? "Auth mode: Staff key enabled"
        : "Auth mode: Local dev (no key set)";

    // KPIs
    el.kpiWaiting.textContent = String(waiting);
    el.kpiNext.textContent = data.activeQueue.length > 0 ? data.activeQueue[0].token : "—";
    el.kpiSkipped.textContent = String(skipped);
    el.kpiCompleted.textContent = String(completed);
    el.kpiCompletedBreakdown.textContent = `${served} served · ${cancelled} cancelled`;
    el.kpiBacklog.textContent = `${waiting * avg} min`;
    el.kpiAvgTime.textContent = `${avg} min per person`;

    // Call Next button label
    if (data.activeQueue.length > 0) {
        el.callNextBtn.textContent = `Call Next (${data.activeQueue[0].token})`;
        el.callNextBtn.disabled = false;
    } else {
        el.callNextBtn.textContent = "Queue Empty";
        el.callNextBtn.disabled = true;
    }

    // Tab counts
    el.tabCountActive.textContent = String(waiting);
    el.tabCountSkipped.textContent = String(skipped);
    el.tabCountCompleted.textContent = String(completed);

    el.lastSyncedText.textContent = new Date().toLocaleTimeString([], {
        hour: "2-digit",
        minute: "2-digit",
        second: "2-digit"
    });

    // Active Queue Table
    clearElement(el.activeTableBody);
    el.activeEmpty.classList.toggle("hidden", data.activeQueue.length > 0);
    data.activeQueue.forEach((item) => {
        const tr = document.createElement("tr");

        const tdPos = document.createElement("td");
        tdPos.className = "pos-cell";
        tdPos.textContent = "#" + item.position;

        const tdToken = document.createElement("td");
        tdToken.className = "token-cell";
        tdToken.textContent = item.token;

        const tdAhead = document.createElement("td");
        tdAhead.textContent = String(item.peopleAhead);

        const tdWait = document.createElement("td");
        tdWait.textContent = item.estimatedWait + " min";

        const tdStatus = document.createElement("td");
        tdStatus.appendChild(createBadge("waiting"));

        const tdActions = document.createElement("td");
        const wrap = document.createElement("div");
        wrap.className = "row-actions";
        wrap.appendChild(makeActionBtn("Serve", "btn-primary", () => runTokenAction("serve", item.token)));
        wrap.appendChild(makeActionBtn("Skip", "btn-amber", () => runTokenAction("skip", item.token)));
        wrap.appendChild(makeActionBtn("Cancel", "btn-coral", () => requestCancelConfirm(item.token)));
        tdActions.appendChild(wrap);

        tr.appendChild(tdPos);
        tr.appendChild(tdToken);
        tr.appendChild(tdAhead);
        tr.appendChild(tdWait);
        tr.appendChild(tdStatus);
        tr.appendChild(tdActions);
        el.activeTableBody.appendChild(tr);
    });

    // Skipped Table
    clearElement(el.skippedTableBody);
    el.skippedEmpty.classList.toggle("hidden", data.skipped.length > 0);
    data.skipped.forEach((item) => {
        const tr = document.createElement("tr");

        const tdToken = document.createElement("td");
        tdToken.className = "token-cell";
        tdToken.textContent = item.token;

        const tdStatus = document.createElement("td");
        tdStatus.appendChild(createBadge("skipped"));

        const tdActions = document.createElement("td");
        const wrap = document.createElement("div");
        wrap.className = "row-actions";
        wrap.appendChild(makeActionBtn("Serve", "btn-primary", () => runTokenAction("serve", item.token)));
        wrap.appendChild(makeActionBtn("Cancel", "btn-coral", () => requestCancelConfirm(item.token)));
        tdActions.appendChild(wrap);

        tr.appendChild(tdToken);
        tr.appendChild(tdStatus);
        tr.appendChild(tdActions);
        el.skippedTableBody.appendChild(tr);
    });

    // Completed Table
    clearElement(el.completedTableBody);
    el.completedEmpty.classList.toggle("hidden", data.completed.length > 0);
    data.completed.forEach((item) => {
        const tr = document.createElement("tr");

        const tdToken = document.createElement("td");
        tdToken.className = "token-cell";
        tdToken.textContent = item.token;

        const tdStatus = document.createElement("td");
        tdStatus.appendChild(createBadge(item.status));

        tr.appendChild(tdToken);
        tr.appendChild(tdStatus);
        el.completedTableBody.appendChild(tr);
    });
}

/* ---------- API Operations ---------- */
async function loadQueue(silent = false) {
    try {
        const response = await fetch("/api/queue", { headers: authHeaders() });
        const data = await response.json();
        setConnectionState("online");

        if (response.status === 401) {
            showAuthGate(getStaffKey() ? "Invalid staff key. Please try again." : "");
            return false;
        }

        if (!response.ok || !data.success) {
            if (!silent) showToast("Error loading queue", data.error || "Please try again.", "error");
            return false;
        }

        renderSnapshot(data);
        return true;
    } catch (error) {
        console.error("Load Queue Error:", error);
        setConnectionState("offline");
        if (!silent) {
            showToast("Connection error", "Unable to reach the QueueLess server.", "error");
        }
        return false;
    }
}

async function callNext() {
    if (isBusy) return;
    setBusy(true);
    try {
        const response = await fetch("/api/call-next", {
            method: "POST",
            headers: authHeaders()
        });
        const data = await response.json();
        setConnectionState("online");

        if (response.status === 401) {
            showAuthGate("Session expired or staff key required.");
            return;
        }

        if (!response.ok || !data.success) {
            showToast("Could not call next", data.error || "No waiting tokens.", "error");
        } else {
            showToast(`Now serving ${data.token}`, "Token marked as served.", "success");
        }
        await loadQueue(true);
    } catch (error) {
        console.error("Call Next Error:", error);
        setConnectionState("offline");
        showToast("Connection error", "Unable to reach the QueueLess server.", "error");
    } finally {
        setBusy(false);
    }
}

async function runTokenAction(action, token) {
    if (isBusy) return;
    setBusy(true);
    try {
        const response = await fetch(`/api/${action}?token=${encodeURIComponent(token)}`, {
            method: "POST",
            headers: authHeaders()
        });
        const data = await response.json();
        setConnectionState("online");

        if (response.status === 401) {
            showAuthGate("Staff authorization required.");
            return;
        }

        if (!response.ok || !data.success) {
            showToast("Action failed", data.error || `Could not ${action} ${token}.`, "error");
        } else {
            const label = action === "serve" ? "Served" : (action === "skip" ? "Skipped" : "Cancelled");
            const type = action === "serve" ? "success" : "info";
            showToast(`${token} — ${label}`, data.message || `Updated successfully.`, type);
        }

        hideCancelConfirm();
        await loadQueue(true);
    } catch (error) {
        console.error(`Action ${action} Error:`, error);
        setConnectionState("offline");
        showToast("Connection error", "Unable to reach the QueueLess server.", "error");
    } finally {
        setBusy(false);
    }
}

async function togglePause() {
    if (isBusy || !lastSnapshot) return;
    const action = lastSnapshot.paused ? "resume" : "pause";
    setBusy(true);
    try {
        const response = await fetch(`/api/${action}`, {
            method: "POST",
            headers: authHeaders()
        });
        const data = await response.json();
        setConnectionState("online");

        if (response.status === 401) {
            showAuthGate("Staff authorization required.");
            return;
        }

        if (!response.ok || !data.success) {
            showToast("Action failed", data.error || "Could not update queue state.", "error");
        } else {
            showToast(
                data.paused ? "Queue Paused" : "Queue Resumed",
                data.paused
                    ? "New students cannot join until you resume."
                    : "Students can join the queue again.",
                data.paused ? "info" : "success"
            );
        }
        await loadQueue(true);
    } catch (error) {
        console.error("Pause Toggle Error:", error);
        setConnectionState("offline");
        showToast("Connection error", "Unable to reach the QueueLess server.", "error");
    } finally {
        setBusy(false);
    }
}

/* ---------- Inline cancel confirmation ---------- */
function requestCancelConfirm(token) {
    pendingCancelToken = token;
    el.staffCancelToken.textContent = token;
    el.staffCancelBanner.classList.remove("hidden");
}

function hideCancelConfirm() {
    pendingCancelToken = null;
    el.staffCancelBanner.classList.add("hidden");
}

/* ---------- Tab switching ---------- */
function switchTab(targetTab) {
    el.tabButtons.forEach((btn) => {
        const isActive = btn.dataset.tab === targetTab;
        btn.classList.toggle("active", isActive);
        btn.setAttribute("aria-selected", String(isActive));
    });

    el.panelActive.classList.toggle("hidden", targetTab !== "active");
    el.panelSkipped.classList.toggle("hidden", targetTab !== "skipped");
    el.panelCompleted.classList.toggle("hidden", targetTab !== "completed");
}

/* ---------- Bind events ---------- */
function bindEvents() {
    el.authForm.addEventListener("submit", async (event) => {
        event.preventDefault();
        const key = el.staffKeyInput.value.trim();
        if (!key) {
            el.authErrorHint.textContent = "Please enter the staff key.";
            el.authErrorHint.classList.add("error");
            return;
        }
        setStaffKey(key);
        el.unlockBtn.disabled = true;
        const ok = await loadQueue(false);
        el.unlockBtn.disabled = false;
        if (ok) {
            el.staffKeyInput.value = "";
            showToast("Unlocked", "Staff operations console ready.", "success");
        }
    });

    el.lockBtn.addEventListener("click", () => {
        setStaffKey("");
        lastSnapshot = null;
        showAuthGate("Dashboard locked.");
    });

    el.callNextBtn.addEventListener("click", callNext);
    el.pauseToggleBtn.addEventListener("click", togglePause);
    el.refreshBtn.addEventListener("click", () => loadQueue(false));

    el.tabButtons.forEach((btn) => {
        btn.addEventListener("click", () => switchTab(btn.dataset.tab));
    });

    el.staffConfirmCancelBtn.addEventListener("click", () => {
        if (pendingCancelToken) {
            runTokenAction("cancel", pendingCancelToken);
        }
    });

    el.staffDismissCancelBtn.addEventListener("click", hideCancelConfirm);
}

/* ---------- Real-time WebSocket + polling fallback ---------- */
function startFallbackPolling() {
    if (fallbackPollTimer !== null) return;
    fallbackPollTimer = window.setInterval(() => {
        if (document.hidden || !isUnlocked || isBusy) return;
        loadQueue(true);
    }, 6000);
}

function stopFallbackPolling() {
    if (fallbackPollTimer !== null) {
        window.clearInterval(fallbackPollTimer);
        fallbackPollTimer = null;
    }
}

function scheduleReconnect() {
    if (wsReconnectTimer !== null) return;
    wsReconnectTimer = window.setTimeout(() => {
        wsReconnectTimer = null;
        wsReconnectDelay = Math.min(wsReconnectDelay * 2, 10000);
        connectLiveUpdates();
    }, wsReconnectDelay);
}

function connectLiveUpdates() {
    if (typeof WebSocket === "undefined") {
        setConnectionState("polling");
        startFallbackPolling();
        return;
    }

    const protocol = window.location.protocol === "https:" ? "wss:" : "ws:";
    const wsUrl = `${protocol}//${window.location.host}/ws`;

    try {
        liveSocket = new WebSocket(wsUrl);
    } catch {
        setConnectionState("polling");
        startFallbackPolling();
        scheduleReconnect();
        return;
    }

    liveSocket.addEventListener("open", () => {
        wsReconnectDelay = 2000;
        stopFallbackPolling();
        setConnectionState("live");
    });

    liveSocket.addEventListener("message", (event) => {
        try {
            const msg = JSON.parse(event.data);
            if (msg.type === "queue_updated" && isUnlocked && !isBusy) {
                loadQueue(true);
            }
        } catch {
            // Ignore malformed socket frames
        }
    });

    liveSocket.addEventListener("close", () => {
        liveSocket = null;
        setConnectionState("polling");
        startFallbackPolling();
        scheduleReconnect();
    });

    liveSocket.addEventListener("error", () => {
        if (liveSocket) liveSocket.close();
    });
}

bindEvents();
loadQueue(true);
connectLiveUpdates();
