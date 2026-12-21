/* ==========================================================
   QueueLess — Admin Analytics & Audit Log Dashboard
   Connects to GET /api/analytics, POST /api/auth/login, WS /ws
   ========================================================== */

const STAFF_KEY_STORAGE = "queueless_staff_key_v1";

const el = {
    adminLockBtn: document.getElementById("adminLockBtn"),
    adminAuthGate: document.getElementById("adminAuthGate"),
    adminLoginForm: document.getElementById("adminLoginForm"),
    adminEmailInput: document.getElementById("adminEmailInput"),
    adminPasswordInput: document.getElementById("adminPasswordInput"),
    adminKeyForm: document.getElementById("adminKeyForm"),
    adminKeyInput: document.getElementById("adminKeyInput"),
    adminAuthError: document.getElementById("adminAuthError"),
    adminContent: document.getElementById("adminContent"),
    adminRefreshBtn: document.getElementById("adminRefreshBtn"),

    anWaiting: document.getElementById("anWaiting"),
    anJoinedToday: document.getElementById("anJoinedToday"),
    anServedToday: document.getElementById("anServedToday"),
    anCancelledToday: document.getElementById("anCancelledToday"),
    anTotalServed: document.getElementById("anTotalServed"),
    anAllTimeSub: document.getElementById("anAllTimeSub"),
    anUpdatedAt: document.getElementById("anUpdatedAt"),

    anServicesGrid: document.getElementById("anServicesGrid"),
    hourlyChart: document.getElementById("hourlyChart"),
    auditFilterSelect: document.getElementById("auditFilterSelect"),
    auditTableBody: document.getElementById("auditTableBody"),
    auditEmpty: document.getElementById("auditEmpty"),

    adminConnIndicator: document.getElementById("adminConnIndicator"),
    adminConnText: document.getElementById("adminConnText"),
    toastContainer: document.getElementById("toastContainer")
};

let liveSocket = null;
let isUnlocked = false;
let fallbackTimer = null;

function getStaffKey() {
    try { return sessionStorage.getItem(STAFF_KEY_STORAGE) || ""; } catch { return ""; }
}

function setStaffKey(key) {
    try {
        if (key) sessionStorage.setItem(STAFF_KEY_STORAGE, key);
        else sessionStorage.removeItem(STAFF_KEY_STORAGE);
    } catch {}
}

function authHeaders() {
    const key = getStaffKey();
    return key ? { "X-Staff-Key": key } : {};
}

function clearElement(node) {
    while (node.firstChild) node.removeChild(node.firstChild);
}

function setConnectionState(state) {
    if (state === "online" && liveSocket && liveSocket.readyState === WebSocket.OPEN) return;
    el.adminConnIndicator.classList.remove("online", "offline");
    if (state === "live") {
        el.adminConnIndicator.classList.add("online");
        el.adminConnText.textContent = "Live (WebSocket)";
    } else if (state === "polling") {
        el.adminConnIndicator.classList.add("online");
        el.adminConnText.textContent = "Live (Polling fallback)";
    } else if (state === "online") {
        el.adminConnIndicator.classList.add("online");
        el.adminConnText.textContent = "Server connected";
    } else if (state === "offline") {
        el.adminConnIndicator.classList.add("offline");
        el.adminConnText.textContent = "Server unreachable";
    } else {
        el.adminConnText.textContent = "Ready";
    }
}

function showToast(title, message, type = "info") {
    const toast = document.createElement("div");
    toast.className = "toast toast-" + type;
    const dot = document.createElement("span");
    dot.className = "toast-dot";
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
    window.setTimeout(() => toast.remove(), 3500);
}

function showAuthGate(message) {
    isUnlocked = false;
    el.adminAuthGate.classList.remove("hidden");
    el.adminContent.classList.add("hidden");
    el.adminLockBtn.classList.add("hidden");
    el.adminAuthError.textContent = message || "";
    el.adminAuthError.classList.toggle("error", Boolean(message));
}

function showContent() {
    isUnlocked = true;
    el.adminAuthGate.classList.add("hidden");
    el.adminContent.classList.remove("hidden");
}

function auditBadgeClass(action) {
    if (action === "auth_failed" || action === "verify_failed" || action === "cancel") return "warn";
    if (action === "join" || action === "serve" || action === "call_next" || action === "register") return "ok";
    return "info";
}

function renderAnalytics(data) {
    showContent();
    el.adminLockBtn.classList.toggle("hidden", !data.authRequired);

    const s = data.summary;
    el.anWaiting.textContent = String(s.totalWaiting);
    el.anJoinedToday.textContent = String(s.joinedToday);
    el.anServedToday.textContent = String(s.servedToday);
    el.anCancelledToday.textContent = String(s.cancelledToday);
    el.anTotalServed.textContent = String(s.totalServed);
    el.anAllTimeSub.textContent = `${s.totalCancelled} cancelled · ${s.totalSkipped} skipped`;
    el.anUpdatedAt.textContent = "Synced " + new Date().toLocaleTimeString([], {
        hour: "2-digit", minute: "2-digit", second: "2-digit"
    });

    // Per-service breakdown cards
    clearElement(el.anServicesGrid);
    data.services.forEach((svc) => {
        const card = document.createElement("div");
        card.className = "breakdown-card";

        const head = document.createElement("div");
        head.className = "breakdown-head";
        const name = document.createElement("strong");
        name.textContent = svc.name;
        const badge = document.createElement("span");
        badge.className = "svc-prefix";
        badge.textContent = svc.paused ? `${svc.prefix} · PAUSED` : svc.prefix;
        head.appendChild(name);
        head.appendChild(badge);

        const stats = document.createElement("div");
        stats.className = "breakdown-stats";
        [
            ["Waiting", svc.waiting],
            ["Served Today", svc.servedToday],
            ["Joined Today", svc.joinedToday],
            ["All Served", svc.served]
        ].forEach(([lbl, val]) => {
            const sp = document.createElement("span");
            const st = document.createElement("strong");
            st.textContent = String(val);
            sp.appendChild(st);
            sp.appendChild(document.createTextNode(lbl));
            stats.appendChild(sp);
        });

        const foot = document.createElement("div");
        foot.className = "breakdown-foot";
        const src = svc.estimateSource === "historical"
            ? `${svc.avgMinutes.toFixed(1)}m avg (${svc.sampleCount} samples)`
            : `${svc.avgMinutes.toFixed(1)}m baseline`;
        foot.textContent = `${svc.activeCounters} counter${svc.activeCounters === 1 ? "" : "s"} · ${src}`;

        card.appendChild(head);
        card.appendChild(stats);
        card.appendChild(foot);
        el.anServicesGrid.appendChild(card);
    });

    // Hourly chart
    clearElement(el.hourlyChart);
    const maxVal = Math.max(1, ...data.hourly.map((h) => Math.max(h.joins, h.serves)));
    data.hourly.forEach((h) => {
        const col = document.createElement("div");
        col.className = "hour-col";
        col.title = `${String(h.hour).padStart(2, "0")}:00 — ${h.joins} joined, ${h.serves} served`;

        const pair = document.createElement("div");
        pair.className = "bar-pair";

        const bj = document.createElement("div");
        bj.className = "bar bar-join";
        bj.style.height = h.joins > 0 ? Math.max(8, Math.round((h.joins / maxVal) * 100)) + "%" : "2%";

        const bs = document.createElement("div");
        bs.className = "bar bar-serve";
        bs.style.height = h.serves > 0 ? Math.max(8, Math.round((h.serves / maxVal) * 100)) + "%" : "2%";

        pair.appendChild(bj);
        pair.appendChild(bs);

        const lbl = document.createElement("span");
        lbl.className = "hour-label";
        lbl.textContent = String(h.hour).padStart(2, "0");

        col.appendChild(pair);
        col.appendChild(lbl);
        el.hourlyChart.appendChild(col);
    });

    // Audit log table
    clearElement(el.auditTableBody);
    el.auditEmpty.classList.toggle("hidden", data.auditLogs.length > 0);
    data.auditLogs.forEach((entry) => {
        const tr = document.createElement("tr");

        const tdTime = document.createElement("td");
        tdTime.textContent = new Date(entry.createdAt * 1000).toLocaleTimeString([], {
            hour: "2-digit", minute: "2-digit", second: "2-digit"
        });

        const tdAct = document.createElement("td");
        const pill = document.createElement("span");
        pill.className = "audit-pill " + auditBadgeClass(entry.action);
        pill.textContent = entry.action;
        tdAct.appendChild(pill);

        const tdActor = document.createElement("td");
        tdActor.textContent = entry.actor;

        const tdSvc = document.createElement("td");
        tdSvc.textContent = entry.service || "—";

        const tdTok = document.createElement("td");
        tdTok.className = "token-cell";
        tdTok.textContent = entry.token || "—";

        const tdDet = document.createElement("td");
        tdDet.textContent = entry.details || "";

        tr.appendChild(tdTime);
        tr.appendChild(tdAct);
        tr.appendChild(tdActor);
        tr.appendChild(tdSvc);
        tr.appendChild(tdTok);
        tr.appendChild(tdDet);
        el.auditTableBody.appendChild(tr);
    });
}

async function loadAnalytics(silent = false) {
    try {
        const action = encodeURIComponent(el.auditFilterSelect.value || "all");
        const response = await fetch(`/api/analytics?action=${action}`, {
            headers: authHeaders()
        });
        const data = await response.json();
        setConnectionState("online");

        if (response.status === 401) {
            showAuthGate("Please sign in as staff or enter the staff key.");
            return false;
        }
        if (!response.ok || !data.success) {
            if (!silent) showToast("Error", data.error || "Could not load analytics.", "error");
            return false;
        }

        renderAnalytics(data);
        return true;
    } catch {
        setConnectionState("offline");
        if (!silent) showToast("Connection error", "Unable to reach QueueLess server.", "error");
        return false;
    }
}

el.adminLoginForm.addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
        const resp = await fetch("/api/auth/login", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({
                email: el.adminEmailInput.value.trim(),
                password: el.adminPasswordInput.value
            })
        });
        const data = await resp.json();
        if (!resp.ok || !data.success) {
            el.adminAuthError.textContent = data.error || "Invalid credentials.";
            el.adminAuthError.classList.add("error");
            return;
        }
        el.adminPasswordInput.value = "";
        const ok = await loadAnalytics(false);
        if (ok) showToast("Signed in", `Welcome, ${data.user.name}.`, "success");
    } catch {
        el.adminAuthError.textContent = "Unable to connect to server.";
        el.adminAuthError.classList.add("error");
    }
});

el.adminKeyForm.addEventListener("submit", async (e) => {
    e.preventDefault();
    const key = el.adminKeyInput.value.trim();
    if (!key) return;
    setStaffKey(key);
    const ok = await loadAnalytics(false);
    if (ok) {
        el.adminKeyInput.value = "";
        showToast("Unlocked", "Analytics unlocked via staff key.", "success");
    }
});

el.adminLockBtn.addEventListener("click", async () => {
    setStaffKey("");
    await fetch("/api/auth/logout", { method: "POST" }).catch(() => {});
    window.location.href = "index.html?role=staff";
});

el.adminRefreshBtn.addEventListener("click", () => loadAnalytics(false));
el.auditFilterSelect.addEventListener("change", () => loadAnalytics(false));

function connectLive() {
    if (typeof WebSocket === "undefined") {
        setConnectionState("polling");
        fallbackTimer = window.setInterval(() => { if (!document.hidden && isUnlocked) loadAnalytics(true); }, 6000);
        return;
    }
    const proto = window.location.protocol === "https:" ? "wss:" : "ws:";
    try {
        liveSocket = new WebSocket(`${proto}//${window.location.host}/ws`);
    } catch {
        setConnectionState("polling");
        return;
    }
    liveSocket.addEventListener("open", () => {
        if (fallbackTimer) { window.clearInterval(fallbackTimer); fallbackTimer = null; }
        setConnectionState("live");
    });
    liveSocket.addEventListener("message", (event) => {
        try {
            const msg = JSON.parse(event.data);
            if (msg.type === "queue_updated" && isUnlocked) loadAnalytics(true);
        } catch {}
    });
    liveSocket.addEventListener("close", () => {
        liveSocket = null;
        setConnectionState("polling");
        if (!fallbackTimer) {
            fallbackTimer = window.setInterval(() => { if (!document.hidden && isUnlocked) loadAnalytics(true); }, 6000);
        }
    });
}

loadAnalytics(true);
connectLive();
