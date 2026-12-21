/* ==========================================================
   QueueLess — Student Dashboard (Multi-Service + Live WS + Smart ETA)
   Connects to:
     - GET  /api/services
     - POST /api/join?service=<code>
     - GET  /api/status?token=<TOKEN>
     - POST /api/cancel?token=<TOKEN>
     - WS   /ws
   ========================================================== */

const STORAGE_KEY = "queueless_active_token_v1";
const TOKEN_REGEX = /^[A-Z]{2}\d{3,}$/;

const elements = {
    menuToggle: document.getElementById("menuToggle"),
    navLinks: document.getElementById("navLinks"),

    servicesStrip: document.getElementById("servicesStrip"),
    serviceSelect: document.getElementById("serviceSelect"),
    serviceHint: document.getElementById("serviceHint"),

    heroJoinBtn: document.getElementById("heroJoinBtn"),
    joinQueueBtn: document.getElementById("joinQueueBtn"),
    statusForm: document.getElementById("statusForm"),
    tokenInput: document.getElementById("tokenInput"),
    checkStatusBtn: document.getElementById("checkStatusBtn"),
    inputErrorHint: document.getElementById("inputErrorHint"),

    savedTokenBar: document.getElementById("savedTokenBar"),
    savedTokenText: document.getElementById("savedTokenText"),
    clearSavedBtn: document.getElementById("clearSavedBtn"),

    /* Hero ticket card */
    heroCardLabel: document.getElementById("heroCardLabel"),
    heroCardBadge: document.getElementById("heroCardBadge"),
    heroCardToken: document.getElementById("heroCardToken"),
    heroCardSubtitle: document.getElementById("heroCardSubtitle"),
    heroCardPosition: document.getElementById("heroCardPosition"),
    heroCardAhead: document.getElementById("heroCardAhead"),
    heroCardWait: document.getElementById("heroCardWait"),
    heroProgressLabel: document.getElementById("heroProgressLabel"),
    heroProgressPercent: document.getElementById("heroProgressPercent"),
    heroProgressTrack: document.getElementById("heroProgressTrack"),
    heroProgressFill: document.getElementById("heroProgressFill"),

    /* Dashboard right panel */
    emptyState: document.getElementById("emptyState"),
    tokenPanel: document.getElementById("tokenPanel"),
    panelToken: document.getElementById("panelToken"),
    copyTokenBtn: document.getElementById("copyTokenBtn"),
    panelStatusBadge: document.getElementById("panelStatusBadge"),
    panelMessage: document.getElementById("panelMessage"),
    panelServiceName: document.getElementById("panelServiceName"),
    statPosition: document.getElementById("statPosition"),
    statAhead: document.getElementById("statAhead"),
    statWait: document.getElementById("statWait"),
    panelProgressText: document.getElementById("panelProgressText"),
    panelProgressPercent: document.getElementById("panelProgressPercent"),
    panelProgressTrack: document.getElementById("panelProgressTrack"),
    panelProgressFill: document.getElementById("panelProgressFill"),
    panelProgressNote: document.getElementById("panelProgressNote"),
    lastCheckedText: document.getElementById("lastCheckedText"),
    refreshStatusBtn: document.getElementById("refreshStatusBtn"),
    cancelTokenBtn: document.getElementById("cancelTokenBtn"),
    cancelConfirmBanner: document.getElementById("cancelConfirmBanner"),
    confirmTokenLabel: document.getElementById("confirmTokenLabel"),
    confirmCancelBtn: document.getElementById("confirmCancelBtn"),
    dismissCancelBtn: document.getElementById("dismissCancelBtn"),

    /* Connection indicator + toasts */
    connectionIndicator: document.getElementById("connectionIndicator"),
    connectionText: document.getElementById("connectionText"),
    toastContainer: document.getElementById("toastContainer"),

    /* Receipt Code & Print */
    verifyTicketRow: document.getElementById("verifyTicketRow"),
    panelVerifyCode: document.getElementById("panelVerifyCode"),
    copyVerifyBtn: document.getElementById("copyVerifyBtn"),
    printTicketBtn: document.getElementById("printTicketBtn"),

    /* Canteen Menu (ONLY shown when Campus Canteen selected) */
    canteenMenuWrap: document.getElementById("canteenMenuWrap"),
    canteenMenuGrid: document.getElementById("canteenMenuGrid"),
    canteenTotalPrice: document.getElementById("canteenTotalPrice"),
    canteenSummaryText: document.getElementById("canteenSummaryText"),
    confirmCanteenOrderBtn: document.getElementById("confirmCanteenOrderBtn"),
    studentOrderBox: document.getElementById("studentOrderBox"),
    orderTotalBadge: document.getElementById("orderTotalBadge"),
    studentOrderItems: document.getElementById("studentOrderItems")
};

let servicesCache = [];
let currentTokenData = null;
let canteenMenuCache = [];
let canteenCart = {};
let countdownAnchor = null;
let countdownTimer = null;
let isBusy = false;
let liveSocket = null;
let wsReconnectDelay = 2000;
let wsReconnectTimer = null;
let fallbackPollTimer = null;

/* ---------- Storage helpers ---------- */
function loadSavedMeta() {
    try {
        const raw = localStorage.getItem(STORAGE_KEY);
        if (!raw) return null;
        const parsed = JSON.parse(raw);
        if (parsed && typeof parsed.token === "string" && TOKEN_REGEX.test(parsed.token)) {
            return {
                token: parsed.token,
                initialAhead: Number.isInteger(parsed.initialAhead) && parsed.initialAhead >= 0
                    ? parsed.initialAhead
                    : null
            };
        }
    } catch {
        // Ignore corrupted storage
    }
    return null;
}

function saveTokenMeta(token, peopleAhead) {
    const existing = loadSavedMeta();
    let initialAhead = peopleAhead;

    if (existing && existing.token === token && existing.initialAhead !== null) {
        initialAhead = Math.max(existing.initialAhead, peopleAhead);
    }

    try {
        localStorage.setItem(STORAGE_KEY, JSON.stringify({ token, initialAhead }));
    } catch {
        // Ignore private mode restrictions
    }

    updateSavedBar(token);
    return initialAhead;
}

function clearSavedMeta() {
    try {
        localStorage.removeItem(STORAGE_KEY);
    } catch {
        // Ignore
    }
    updateSavedBar(null);
}

function updateSavedBar(token) {
    if (token) {
        elements.savedTokenText.textContent = token;
        elements.savedTokenBar.classList.remove("hidden");
    } else {
        elements.savedTokenText.textContent = "";
        elements.savedTokenBar.classList.add("hidden");
    }
}

/* ---------- UI feedback helpers ---------- */
function setConnectionState(state) {
    if (state === "online" && liveSocket && liveSocket.readyState === WebSocket.OPEN) {
        return;
    }
    elements.connectionIndicator.classList.remove("online", "offline");
    if (state === "live") {
        elements.connectionIndicator.classList.add("online");
        elements.connectionText.textContent = "Live (WebSocket)";
    } else if (state === "polling") {
        elements.connectionIndicator.classList.add("online");
        elements.connectionText.textContent = "Live (Polling fallback)";
    } else if (state === "online") {
        elements.connectionIndicator.classList.add("online");
        elements.connectionText.textContent = "Server connected";
    } else if (state === "offline") {
        elements.connectionIndicator.classList.add("offline");
        elements.connectionText.textContent = "Server unreachable";
    } else {
        elements.connectionText.textContent = "Ready";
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
    elements.toastContainer.appendChild(toast);

    window.setTimeout(() => {
        toast.style.opacity = "0";
        toast.style.transform = "translateY(8px)";
        toast.style.transition = "opacity 0.25s ease, transform 0.25s ease";
        window.setTimeout(() => toast.remove(), 260);
    }, 3800);
}

function setInputError(message) {
    elements.inputErrorHint.textContent = message || "";
    elements.inputErrorHint.classList.toggle("error", Boolean(message));
}

function setBusy(busy, activeLabel) {
    isBusy = busy;
    elements.joinQueueBtn.disabled = busy;
    elements.heroJoinBtn.disabled = busy;
    elements.checkStatusBtn.disabled = busy;
    elements.refreshStatusBtn.disabled = busy;
    elements.cancelTokenBtn.disabled = busy || !currentTokenData ||
        (currentTokenData.status !== "waiting" &&
         currentTokenData.status !== "skipped" &&
         currentTokenData.status !== "preparing");
    elements.confirmCancelBtn.disabled = busy;

    const joinLabel = elements.joinQueueBtn.querySelector(".btn-label");
    if (joinLabel) {
        joinLabel.textContent = busy && activeLabel === "join"
            ? "Generating token..."
            : "Generate Queue Token";
    }
    elements.checkStatusBtn.textContent = busy && activeLabel === "check" ? "..." : "Check";
    elements.refreshStatusBtn.textContent = busy && activeLabel === "refresh" ? "Refreshing..." : "Refresh Status";
}

function formatTimeNow() {
    return new Date().toLocaleTimeString([], {
        hour: "2-digit",
        minute: "2-digit",
        second: "2-digit"
    });
}

function normalizeToken(raw) {
    return String(raw || "").trim().toUpperCase();
}

function clearElement(node) {
    while (node.firstChild) {
        node.removeChild(node.firstChild);
    }
}

/* ---------- Live services overview ---------- */
function updateServiceHint() {
    const selectedCode = elements.serviceSelect.value;
    const isCanteen = selectedCode === "canteen";
    if (elements.canteenMenuWrap) {
        elements.canteenMenuWrap.classList.toggle("hidden", !isCanteen);
        elements.joinQueueBtn.classList.toggle("hidden", isCanteen);
        if (isCanteen) loadCanteenMenu();
    }

    const selected = servicesCache.find((s) => s.code === selectedCode);
    if (!selected) return;

    if (isCanteen) {
        elements.serviceHint.textContent = `${selected.waiting} active order${selected.waiting === 1 ? "" : "s"} · Dynamic wait time based on your selected food items.${selected.paused ? " · PAUSED" : ""}`;
        return;
    }

    const src = selected.estimateSource === "historical"
        ? `Historical avg ${selected.avgMinutes.toFixed(1)} min (${selected.sampleCount} samples)`
        : `Baseline avg ${selected.baseAvgMinutes} min`;
    const counterText = `${selected.activeCounters} counter${selected.activeCounters === 1 ? "" : "s"}`;
    const pausedText = selected.paused ? " · PAUSED" : "";
    elements.serviceHint.textContent = `${counterText} · ${selected.waiting} waiting · ${src}${pausedText}`;
}

/* ---------- Student Canteen Menu (controlled catalogue) ---------- */
async function loadCanteenMenu() {
    try {
        const resp = await fetch("/api/canteen/menu");
        const data = await resp.json();
        if (resp.ok && data.success && Array.isArray(data.items)) {
            canteenMenuCache = data.items;
            // Remove unavailable items from cart automatically
            Object.keys(canteenCart).forEach((idStr) => {
                const it = canteenMenuCache.find((m) => String(m.id) === idStr);
                if (!it || !it.available) delete canteenCart[idStr];
            });
            renderCanteenMenu();
        }
    } catch {
        // Handled silently; existing toast shows if user tries to order offline
    }
}

function renderCanteenMenu() {
    if (!elements.canteenMenuGrid) return;
    clearElement(elements.canteenMenuGrid);

    canteenMenuCache.forEach((item) => {
        const qty = canteenCart[item.id] || 0;
        const card = document.createElement("div");
        card.className = "menu-item-card";
        if (!item.available) card.classList.add("unavailable");
        if (qty > 0) card.classList.add("selected");

        const info = document.createElement("div");
        info.className = "menu-item-info";

        const title = document.createElement("strong");
        title.textContent = item.name;

        const sub = document.createElement("div");
        sub.className = "menu-item-sub";

        const cat = document.createElement("span");
        cat.textContent = item.category;

        const price = document.createElement("span");
        price.textContent = `₹${Number(item.price).toFixed(0)}`;

        const avail = document.createElement("span");
        avail.className = "menu-item-avail" + (item.available ? "" : " off");
        avail.textContent = item.available ? "Available" : "Unavailable";

        sub.appendChild(cat);
        sub.appendChild(price);
        sub.appendChild(avail);
        info.appendChild(title);
        info.appendChild(sub);

        const stepper = document.createElement("div");
        stepper.className = "qty-stepper";

        const minus = document.createElement("button");
        minus.type = "button";
        minus.className = "qty-btn";
        minus.textContent = "-";
        minus.disabled = !item.available || qty <= 0;
        minus.addEventListener("click", () => {
            if (qty <= 1) delete canteenCart[item.id];
            else canteenCart[item.id] = qty - 1;
            renderCanteenMenu();
        });

        const val = document.createElement("span");
        val.className = "qty-val";
        val.textContent = String(qty);

        const plus = document.createElement("button");
        plus.type = "button";
        plus.className = "qty-btn";
        plus.textContent = "+";
        plus.disabled = !item.available || qty >= 25;
        plus.addEventListener("click", () => {
            canteenCart[item.id] = qty + 1;
            renderCanteenMenu();
        });

        stepper.appendChild(minus);
        stepper.appendChild(val);
        stepper.appendChild(plus);
        card.appendChild(info);
        card.appendChild(stepper);
        elements.canteenMenuGrid.appendChild(card);
    });

    updateCanteenSummary();
}

function updateCanteenSummary() {
    const entries = Object.keys(canteenCart)
        .map((idStr) => {
            const it = canteenMenuCache.find((m) => String(m.id) === idStr);
            return it ? { item: it, qty: canteenCart[idStr] } : null;
        })
        .filter(Boolean);

    const totalPrice = entries.reduce((sum, e) => sum + e.item.price * e.qty, 0);
    elements.canteenTotalPrice.textContent = `₹${totalPrice.toFixed(0)}`;

    if (entries.length === 0) {
        elements.canteenSummaryText.textContent = "Select one or more available food items above.";
        elements.confirmCanteenOrderBtn.disabled = true;
    } else {
        const desc = entries.map((e) => `${e.qty}× ${e.item.name}`).join(", ");
        elements.canteenSummaryText.textContent = desc;
        elements.confirmCanteenOrderBtn.disabled = false;
    }
}

function formatCountdown(totalSec) {
    const sec = Math.max(0, Math.round(totalSec));
    const mins = Math.floor(sec / 60);
    const rem = sec % 60;
    return `${mins}:${String(rem).padStart(2, "0")}`;
}

function tickCountdown() {
    if (!countdownAnchor || !currentTokenData || currentTokenData.service !== "canteen") return;
    if (currentTokenData.status !== "waiting" && currentTokenData.status !== "preparing") return;
    if (countdownAnchor.blocked) {
        elements.statWait.textContent = "Delayed";
        elements.heroCardWait.textContent = "Delayed";
        return;
    }
    const serverNowMs = Date.now() + countdownAnchor.offsetMs;
    const remSec = Math.max(0, Math.round((countdownAnchor.targetMs - serverNowMs) / 1000));
    const formatted = formatCountdown(remSec);
    elements.statWait.textContent = formatted;
    elements.heroCardWait.textContent = formatted;
    if (remSec === 0) {
        elements.panelProgressText.textContent = "Finishing up — check at counter";
    }
}

function syncCountdownFromData(data) {
    const isCanteenActive = data && data.service === "canteen" &&
        (data.status === "waiting" || data.status === "preparing");
    if (!isCanteenActive) {
        countdownAnchor = null;
        elements.statWait.classList.remove("countdown-live");
        elements.heroCardWait.classList.remove("countdown-live");
        return;
    }

    const readyAt = data.readyAt || data.foodReadyAt || 0;
    const offsetMs = data.serverNow ? (data.serverNow * 1000 - Date.now()) : 0;
    const blocked = data.foodReadyMinutes === -1;

    countdownAnchor = {
        token: data.token,
        targetMs: readyAt * 1000,
        offsetMs,
        blocked
    };
    elements.statWait.classList.add("countdown-live");
    elements.heroCardWait.classList.add("countdown-live");

    if (countdownTimer === null) {
        countdownTimer = window.setInterval(tickCountdown, 1000);
    }
    tickCountdown();
}

async function placeCanteenOrder() {
    if (isBusy) return;
    const items = Object.keys(canteenCart)
        .map((idStr) => ({ menuItemId: parseInt(idStr, 10), quantity: canteenCart[idStr] }))
        .filter((x) => x.quantity > 0);
    if (items.length === 0) {
        showToast("Select food items", "Add at least one available item before confirming.", "error");
        return;
    }

    setBusy(true, "join");
    elements.confirmCanteenOrderBtn.disabled = true;
    try {
        const resp = await fetch("/api/canteen/order", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ items })
        });
        const data = await resp.json();
        setConnectionState("online");

        if (!resp.ok || !data.success) {
            showToast("Order failed", data.error || "Please try again.", "error");
            loadCanteenMenu();
            return;
        }

        canteenCart = {};
        renderCanteenMenu();
        const initialAhead = saveTokenMeta(data.token, data.peopleAhead || 0);
        renderTokenData(data, initialAhead);
        loadServices();

        const etaText = data.foodReadyMinutes < 0
            ? "Delayed (kitchen unavailable)"
            : `Est. wait ${formatCountdown(data.remainingSeconds || data.foodReadyMinutes * 60)}`;
        showToast(`Order Confirmed! (${data.token})`, etaText, "success");
    } catch {
        setConnectionState("offline");
        showToast("Connection error", "Unable to reach the QueueLess server.", "error");
    } finally {
        setBusy(false);
        updateCanteenSummary();
    }
}

function renderServicesStrip() {
    if (!elements.servicesStrip) return;
    clearElement(elements.servicesStrip);

    const selectedCode = elements.serviceSelect.value;

    servicesCache.forEach((svc) => {
        const card = document.createElement("button");
        card.type = "button";
        card.className = "svc-card";
        if (svc.code === selectedCode) card.classList.add("selected");
        if (svc.paused) card.classList.add("is-paused");

        const top = document.createElement("div");
        top.className = "svc-card-top";

        const prefix = document.createElement("span");
        prefix.className = "svc-prefix";
        prefix.textContent = svc.prefix;

        const state = document.createElement("span");
        state.className = "svc-state" + (svc.paused ? " paused" : "");
        state.textContent = svc.paused
            ? "Paused"
            : `${svc.activeCounters} ctr`;

        top.appendChild(prefix);
        top.appendChild(state);

        const name = document.createElement("span");
        name.className = "svc-name";
        name.textContent = svc.name;

        const meta = document.createElement("div");
        meta.className = "svc-meta";

        const waitSpan = document.createElement("span");
        waitSpan.textContent = `${svc.waiting} waiting`;

        const etaSpan = document.createElement("span");
        etaSpan.textContent = svc.waiting === 0 ? "No wait" : `~${svc.nextWaitMinutes} min`;

        meta.appendChild(waitSpan);
        meta.appendChild(etaSpan);

        card.appendChild(top);
        card.appendChild(name);
        card.appendChild(meta);

        card.addEventListener("click", () => {
            elements.serviceSelect.value = svc.code;
            renderServicesStrip();
            updateServiceHint();
        });

        elements.servicesStrip.appendChild(card);
    });
}

async function loadServices() {
    try {
        const response = await fetch("/api/services");
        const data = await response.json();
        setConnectionState("online");

        if (response.ok && data.success && Array.isArray(data.services)) {
            servicesCache = data.services;
            renderServicesStrip();
            updateServiceHint();
            return Boolean(data.requireAuth);
        }
    } catch (error) {
        console.error("Load Services Error:", error);
        setConnectionState("offline");
    }
    return false;
}

/* ---------- Progress & Badges ---------- */
function computeProgress(data, initialAhead) {
    const status = data.status;
    const peopleAhead = data.peopleAhead || 0;
    const counters = data.activeCounters || 1;
    const avgLabel = data.estimateSource === "historical"
        ? `${Number(data.avgMinutes).toFixed(1)} min avg from ${data.sampleCount} recent serves`
        : `${Number(data.avgMinutes || 3).toFixed(1)} min baseline avg`;

    if (status === "preparing") {
        return {
            percent: 75,
            label: "Preparing your food",
            note: "Live countdown synced with the canteen kitchen."
        };
    }

    if (status === "ready") {
        return {
            percent: 98,
            label: "Ready for pickup!",
            note: "Please collect your order at the canteen counter."
        };
    }

    if (data.service === "canteen" && status === "waiting") {
        return {
            percent: peopleAhead === 0 ? 55 : Math.max(15, 50 - peopleAhead * 8),
            label: peopleAhead === 0 ? "Next up in kitchen" : "Waiting in canteen queue",
            note: "Live countdown synced with backend smart scheduling."
        };
    }

    if (status === "served") {
        const ctr = data.counterId > 0 ? ` at Counter ${data.counterId}` : "";
        return {
            percent: 100,
            label: "Completed",
            note: `This token has been served${ctr}.`
        };
    }

    if (status === "cancelled") {
        return {
            percent: 0,
            label: "Cancelled",
            note: "This token was cancelled and no longer holds a spot in line."
        };
    }

    if (status === "skipped") {
        return {
            percent: 45,
            label: "Skipped — check at counter",
            note: "Your turn was passed. Please visit the counter for assistance."
        };
    }

    if (peopleAhead === 0) {
        return {
            percent: 95,
            label: "You're next in line!",
            note: `Head to the counter (${counters} active counter${counters === 1 ? "" : "s"}).`
        };
    }

    if (initialAhead !== null && initialAhead > 0) {
        const ratio = (initialAhead - peopleAhead) / initialAhead;
        const clamped = Math.max(8, Math.min(90, Math.round(ratio * 100)));
        const moved = Math.max(0, initialAhead - peopleAhead);
        return {
            percent: clamped,
            label: moved > 0 ? `${moved} ahead served/cancelled` : "Waiting in queue",
            note: `Started with ${initialAhead} ahead · ${avgLabel} across ${counters} counter${counters === 1 ? "" : "s"}.`
        };
    }

    return {
        percent: 10,
        label: "Waiting in queue",
        note: `Estimated using ${avgLabel} across ${counters} counter${counters === 1 ? "" : "s"}.`
    };
}

function applyBadge(el, status) {
    el.classList.remove("badge-waiting", "badge-served", "badge-cancelled", "badge-skipped", "badge-preparing", "badge-ready");
    if (status === "waiting") {
        el.classList.add("badge-waiting");
        el.textContent = "Waiting";
    } else if (status === "preparing") {
        el.classList.add("badge-preparing");
        el.textContent = "Preparing";
    } else if (status === "ready") {
        el.classList.add("badge-ready");
        el.textContent = "Ready";
    } else if (status === "served") {
        el.classList.add("badge-served");
        el.textContent = "Served";
    } else if (status === "skipped") {
        el.classList.add("badge-skipped");
        el.textContent = "Skipped";
    } else {
        el.classList.add("badge-cancelled");
        el.textContent = "Cancelled";
    }
}

function applyProgressBar(fillEl, trackEl, percent, status) {
    fillEl.style.width = percent + "%";
    fillEl.classList.remove("is-served", "is-cancelled", "is-skipped");
    if (status === "served") fillEl.classList.add("is-served");
    if (status === "cancelled") fillEl.classList.add("is-cancelled");
    if (status === "skipped") fillEl.classList.add("is-skipped");
    trackEl.setAttribute("aria-valuenow", String(percent));
}

/* ---------- Render Token ---------- */
function renderTokenData(data, initialAhead) {
    currentTokenData = data;

    const isActiveOrder = data.status === "waiting" || data.status === "preparing" || data.status === "ready";
    const isWaiting = isActiveOrder;
    const isCanteenDelayed = data.service === "canteen" && data.foodReadyMinutes === -1;
    const positionText = isActiveOrder ? "#" + ((data.peopleAhead || 0) + 1) : "—";
    const aheadText = isActiveOrder ? String(data.peopleAhead || 0) : "0";
    const waitText = !isActiveOrder
        ? "—"
        : (data.status === "ready"
            ? "Ready!"
            : (isCanteenDelayed ? "Delayed" : `${data.estimatedWait} min`));
    const progress = computeProgress(data, initialAhead);
    const serviceName = data.serviceName || "General Queue";

    elements.emptyState.classList.add("hidden");
    elements.tokenPanel.classList.remove("hidden");
    elements.cancelConfirmBanner.classList.add("hidden");

    elements.panelToken.textContent = data.token;
    elements.confirmTokenLabel.textContent = data.token;
    elements.panelServiceName.textContent = serviceName;
    applyBadge(elements.panelStatusBadge, data.status);

    if (data.status === "preparing") {
        elements.panelMessage.textContent = `Your ${serviceName} order is being prepared right now!`;
    } else if (data.status === "ready") {
        elements.panelMessage.textContent = "Your food is ready for pickup at the counter!";
    } else if (isCanteenDelayed) {
        elements.panelMessage.textContent = `Temporarily delayed: ${data.blockedReason || "kitchen unavailable"}.`;
    } else if (data.status === "waiting") {
        elements.panelMessage.textContent = data.peopleAhead === 0
            ? `You are first in line for ${serviceName}! Please stay ready.`
            : `There ${data.peopleAhead === 1 ? "is 1 person" : `are ${data.peopleAhead} people`} waiting ahead of you in ${serviceName}.`;
    } else if (data.status === "served") {
        const ctr = data.counterId > 0 ? ` at Counter ${data.counterId}` : "";
        elements.panelMessage.textContent = `Your token was called and marked as served${ctr}.`;
    } else if (data.status === "skipped") {
        elements.panelMessage.textContent = "Your turn was passed. Visit the counter or cancel your token if you no longer need it.";
    } else {
        elements.panelMessage.textContent = "This token has been cancelled. You can join again anytime.";
    }

    // Show canteen order items (ONLY for canteen orders with menu items)
    if (elements.studentOrderBox) {
        if (Array.isArray(data.items) && data.items.length > 0) {
            elements.studentOrderBox.classList.remove("hidden");
            elements.orderTotalBadge.textContent = `₹${Number(data.totalPrice || 0).toFixed(0)}`;
            clearElement(elements.studentOrderItems);
            data.items.forEach((it) => {
                const li = document.createElement("li");
                const nameSpan = document.createElement("span");
                nameSpan.textContent = `${it.quantity}× ${it.name}`;
                const priceSpan = document.createElement("span");
                priceSpan.textContent = `₹${(Number(it.unitPrice) * it.quantity).toFixed(0)}`;
                li.appendChild(nameSpan);
                li.appendChild(priceSpan);
                elements.studentOrderItems.appendChild(li);
            });
        } else {
            elements.studentOrderBox.classList.add("hidden");
        }
    }

    elements.statPosition.textContent = positionText;
    elements.statAhead.textContent = aheadText;
    elements.statWait.textContent = waitText;
    elements.panelProgressText.textContent = progress.label;
    elements.panelProgressPercent.textContent = progress.percent + "%";
    elements.panelProgressNote.textContent = progress.note;
    applyProgressBar(elements.panelProgressFill, elements.panelProgressTrack, progress.percent, data.status);
    elements.lastCheckedText.textContent = formatTimeNow();
    elements.cancelTokenBtn.disabled = !(data.status === "waiting" || data.status === "preparing" || data.status === "skipped");

    if (data.verifyCode) {
        elements.panelVerifyCode.textContent = data.verifyCode;
        elements.verifyTicketRow.classList.remove("hidden");
    } else {
        elements.verifyTicketRow.classList.add("hidden");
    }

    // Mirror active token into Hero ticket card
    elements.heroCardLabel.textContent = serviceName.toUpperCase();
    elements.heroCardToken.textContent = data.token;
    applyBadge(elements.heroCardBadge, data.status);
    elements.heroCardSubtitle.textContent = data.status === "waiting"
        ? (data.peopleAhead === 0 ? "You are next at the counter" : "Tracking your active spot")
        : (data.status === "preparing"
            ? "Kitchen is preparing your order"
            : (data.status === "ready"
                ? "Ready for pickup at the counter!"
                : (data.status === "served"
                    ? "Completed — thank you!"
                    : (data.status === "skipped" ? "Skipped — check at counter" : "Cancelled ticket"))));
    elements.heroCardPosition.textContent = positionText;
    elements.heroCardAhead.textContent = isWaiting ? String(data.peopleAhead).padStart(2, "0") : "00";
    elements.heroCardWait.textContent = waitText;
    elements.heroProgressLabel.textContent = progress.label;
    elements.heroProgressPercent.textContent = progress.percent + "%";
    applyProgressBar(elements.heroProgressFill, elements.heroProgressTrack, progress.percent, data.status);

    elements.tokenInput.value = data.token;
    syncCountdownFromData(data);
}

function resetHeroPreview() {
    currentTokenData = null;
    countdownAnchor = null;
    elements.statWait.classList.remove("countdown-live");
    elements.heroCardWait.classList.remove("countdown-live");
    elements.tokenPanel.classList.add("hidden");
    elements.emptyState.classList.remove("hidden");
    elements.cancelConfirmBanner.classList.add("hidden");

    elements.heroCardLabel.textContent = "SAMPLE DIGITAL TICKET";
    elements.heroCardToken.textContent = "QL001";
    elements.heroCardBadge.classList.remove("badge-served", "badge-cancelled", "badge-skipped");
    elements.heroCardBadge.classList.add("badge-waiting");
    elements.heroCardBadge.textContent = "Ready";
    elements.heroCardSubtitle.textContent = "Join the queue to receive your real token";
    elements.heroCardPosition.textContent = "#01";
    elements.heroCardAhead.textContent = "00";
    elements.heroCardWait.textContent = "0 min";
    elements.heroProgressLabel.textContent = "Queue Progress";
    elements.heroProgressPercent.textContent = "0%";
    applyProgressBar(elements.heroProgressFill, elements.heroProgressTrack, 0, "waiting");
}

/* ---------- API Actions ---------- */
async function joinQueue(scrollToDashboard = false) {
    if (isBusy) return;
    setInputError("");
    setBusy(true, "join");

    const serviceCode = elements.serviceSelect.value || "general";

    try {
        const response = await fetch("/api/join?service=" + encodeURIComponent(serviceCode), {
            method: "POST"
        });
        const data = await response.json();
        setConnectionState("online");

        if (!response.ok || !data.success) {
            if (response.status === 503 && data.paused) {
                showToast("Queue is paused", data.error || "This queue is temporarily paused.", "info");
            } else {
                showToast("Could not join queue", data.error || "Please try again.", "error");
            }
            return;
        }

        const initialAhead = saveTokenMeta(data.token, data.peopleAhead);
        renderTokenData(data, initialAhead);
        loadServices();

        showToast(
            `Token ${data.token} generated!`,
            `${data.serviceName} · #${data.peopleAhead + 1} · ${data.peopleAhead} ahead · ~${data.estimatedWait} min`,
            "success"
        );

        if (scrollToDashboard) {
            document.getElementById("dashboard").scrollIntoView({ behavior: "smooth" });
        }
    } catch (error) {
        console.error("Join Queue Error:", error);
        setConnectionState("offline");
        showToast("Connection error", "Unable to reach the QueueLess server on localhost.", "error");
    } finally {
        setBusy(false);
    }
}

function isCanteenDelayedText(data) {
    if (data.service === "canteen" && data.foodReadyMinutes === -1) {
        return `Delayed (${data.blockedReason || "kitchen unavailable"})`;
    }
    return `~${data.estimatedWait} min wait`;
}

async function checkQueue(explicitToken, options = {}) {
    const { silent = false, source = "check" } = options;
    const token = normalizeToken(explicitToken !== undefined ? explicitToken : elements.tokenInput.value);

    if (!token) {
        setInputError("Please enter a token ID like QL001 or CN001.");
        if (!silent) showToast("Token required", "Enter a token like QL001 or CN001.", "error");
        return;
    }

    if (!TOKEN_REGEX.test(token)) {
        setInputError("Invalid format. Use 2 uppercase letters + at least 3 digits (e.g. QL001, CN001).");
        if (!silent) showToast("Invalid format", "Example valid formats: QL001, CN001, XR001, AD001, LB001", "error");
        return;
    }

    if (isBusy) return;
    setInputError("");
    setBusy(true, source);

    try {
        let response;
        if (token.startsWith("CN")) {
            response = await fetch("/api/canteen/order?token=" + encodeURIComponent(token));
            if (response.status === 404) {
                // Legacy CN token without food items falls back cleanly to standard status
                response = await fetch("/api/status?token=" + encodeURIComponent(token));
            }
        } else {
            response = await fetch("/api/status?token=" + encodeURIComponent(token));
        }
        const data = await response.json();
        setConnectionState("online");

        if (!response.ok || !data.success) {
            if (silent && response.status === 404) {
                clearSavedMeta();
                resetHeroPreview();
                return;
            }
            const errMsg = data.error || "Unable to find token.";
            setInputError(errMsg);
            showToast("Status check failed", errMsg, "error");
            return;
        }

        const savedMeta = loadSavedMeta();
        const initialAhead = (data.status === "waiting" || data.status === "preparing")
            ? saveTokenMeta(data.token, data.peopleAhead || 0)
            : (savedMeta?.token === data.token ? savedMeta.initialAhead : null);

        if (data.status !== "waiting" && data.status !== "preparing" && savedMeta?.token === data.token) {
            updateSavedBar(data.token);
        }

        const previous = currentTokenData && currentTokenData.token === data.token
            ? { status: currentTokenData.status, peopleAhead: currentTokenData.peopleAhead }
            : null;

        renderTokenData(data, initialAhead);

        if (silent && previous) {
            if (previous.status === "waiting" && data.status === "preparing") {
                showToast(`Preparing ${data.token}`, "The canteen kitchen has started your order.", "info");
            } else if ((previous.status === "waiting" || previous.status === "preparing") && data.status === "ready") {
                showToast(`Order Ready! (${data.token})`, "Please pick up your food at the counter.", "success");
            } else if ((previous.status === "waiting" || previous.status === "preparing" || previous.status === "ready") && data.status === "served") {
                const ctr = data.counterId > 0 ? ` (Counter ${data.counterId})` : "";
                showToast(`It's your turn! (${data.token})`, `Your token has been called${ctr}.`, "info");
            } else if (previous.status === "waiting" && data.status === "skipped") {
                showToast(`Token ${data.token} skipped`, "Please check at the counter.", "info");
            } else if ((previous.status === "waiting" || previous.status === "preparing") && data.status === "cancelled") {
                showToast(`Token ${data.token} cancelled`, "This token was cancelled.", "error");
            } else if (previous.status === "waiting" && data.status === "waiting" &&
                       previous.peopleAhead > 0 && data.peopleAhead === 0) {
                showToast("You're next in line!", `${data.token} is now position #1.`, "success");
            }
        }

        if (!silent) {
            const toastType = (data.status === "waiting" || data.status === "ready")
                ? "success"
                : (data.status === "cancelled" ? "error" : "info");
            const desc = data.status === "waiting"
                ? `Position #${data.peopleAhead + 1} · ${data.peopleAhead} ahead · ${isCanteenDelayedText(data)}`
                : (data.status === "preparing"
                    ? `Preparing · ${isCanteenDelayedText(data)}`
                    : (data.status === "ready"
                        ? "Ready for pickup at the counter!"
                        : `Status: ${data.status.charAt(0).toUpperCase() + data.status.slice(1)}`));
            showToast(`Token ${data.token}`, desc, toastType);
        }
    } catch (error) {
        console.error("Check Status Error:", error);
        setConnectionState("offline");
        if (!silent) {
            showToast("Connection error", "Unable to reach the QueueLess server.", "error");
        }
    } finally {
        setBusy(false);
    }
}

async function cancelActiveToken() {
    if (!currentTokenData || isBusy) return;

    const token = currentTokenData.token;
    setBusy(true, "cancel");

    try {
        const response = await fetch("/api/cancel?token=" + encodeURIComponent(token), {
            method: "POST"
        });
        const data = await response.json();
        setConnectionState("online");

        if (!response.ok || !data.success) {
            elements.cancelConfirmBanner.classList.add("hidden");
            showToast("Could not cancel token", data.error || "Token status may have changed.", "error");
            await checkQueue(token, { silent: true, source: "refresh" });
            return;
        }

        elements.cancelConfirmBanner.classList.add("hidden");
        renderTokenData({
            ...currentTokenData,
            token: data.token,
            number: data.number,
            status: "cancelled",
            peopleAhead: 0,
            estimatedWait: 0
        }, null);
        loadServices();

        showToast(`Token ${data.token} cancelled`, "Your spot has been released for the next person.", "info");
    } catch (error) {
        console.error("Cancel Token Error:", error);
        setConnectionState("offline");
        showToast("Connection error", "Unable to reach the QueueLess server.", "error");
    } finally {
        setBusy(false);
    }
}

async function copyTokenToClipboard() {
    if (!currentTokenData) return;
    try {
        await navigator.clipboard.writeText(currentTokenData.token);
        showToast("Copied!", `${currentTokenData.token} copied to clipboard.`, "success");
    } catch {
        showToast("Copy failed", "Please select and copy the token manually.", "error");
    }
}

/* ---------- Events ---------- */
function bindEvents() {
    elements.menuToggle.addEventListener("click", () => {
        const isOpen = elements.navLinks.classList.toggle("open");
        elements.menuToggle.setAttribute("aria-expanded", String(isOpen));
    });

    elements.navLinks.querySelectorAll("a").forEach((link) => {
        link.addEventListener("click", () => {
            elements.navLinks.classList.remove("open");
            elements.menuToggle.setAttribute("aria-expanded", "false");
        });
    });

    elements.serviceSelect.addEventListener("change", () => {
        renderServicesStrip();
        updateServiceHint();
    });

    if (elements.confirmCanteenOrderBtn) {
        elements.confirmCanteenOrderBtn.addEventListener("click", placeCanteenOrder);
    }

    elements.heroJoinBtn.addEventListener("click", () => {
        if (elements.serviceSelect.value === "canteen") {
            document.getElementById("dashboard").scrollIntoView({ behavior: "smooth" });
        } else {
            joinQueue(true);
        }
    });
    elements.joinQueueBtn.addEventListener("click", () => joinQueue(false));

    elements.statusForm.addEventListener("submit", (event) => {
        event.preventDefault();
        checkQueue(elements.tokenInput.value, { silent: false, source: "check" });
    });

    elements.tokenInput.addEventListener("input", () => {
        if (elements.inputErrorHint.textContent) {
            setInputError("");
        }
    });

    elements.refreshStatusBtn.addEventListener("click", () => {
        if (currentTokenData) {
            checkQueue(currentTokenData.token, { silent: false, source: "refresh" });
        }
    });

    elements.copyTokenBtn.addEventListener("click", copyTokenToClipboard);

    elements.cancelTokenBtn.addEventListener("click", () => {
        if (currentTokenData && (currentTokenData.status === "waiting" || currentTokenData.status === "preparing" || currentTokenData.status === "skipped")) {
            elements.cancelConfirmBanner.classList.remove("hidden");
        }
    });

    elements.dismissCancelBtn.addEventListener("click", () => {
        elements.cancelConfirmBanner.classList.add("hidden");
    });

    elements.confirmCancelBtn.addEventListener("click", cancelActiveToken);

    elements.clearSavedBtn.addEventListener("click", () => {
        clearSavedMeta();
        elements.tokenInput.value = "";
        setInputError("");
        resetHeroPreview();
        showToast("Cleared", "Saved token removed from this browser.", "info");
    });

    if (elements.copyVerifyBtn) {
        elements.copyVerifyBtn.addEventListener("click", async () => {
            if (!currentTokenData || !currentTokenData.verifyCode) return;
            try {
                await navigator.clipboard.writeText(currentTokenData.verifyCode);
                showToast("Copied!", "Receipt code copied to clipboard.", "success");
            } catch {
                showToast("Copy failed", "Please select and copy the code manually.", "error");
            }
        });
    }

    if (elements.printTicketBtn) {
        elements.printTicketBtn.addEventListener("click", () => window.print());
    }
}

/* ---------- Real-time WebSocket + polling fallback ---------- */
function startFallbackPolling() {
    if (fallbackPollTimer !== null) return;
    fallbackPollTimer = window.setInterval(() => {
        if (document.hidden) return;
        loadServices();
        if (currentTokenData && (currentTokenData.status === "waiting" || currentTokenData.status === "preparing" || currentTokenData.status === "ready" || currentTokenData.status === "skipped")) {
            checkQueue(currentTokenData.token, { silent: true, source: "refresh" });
        }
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
            if (msg.type === "queue_updated") {
                loadServices();
                if (msg.service === "canteen" && elements.serviceSelect.value === "canteen") {
                    loadCanteenMenu();
                }
                if (currentTokenData &&
                    (currentTokenData.status === "waiting" ||
                     currentTokenData.status === "preparing" ||
                     currentTokenData.status === "ready" ||
                     currentTokenData.status === "skipped") &&
                    (!msg.service || msg.service === currentTokenData.service)) {
                    checkQueue(currentTokenData.token, { silent: true, source: "refresh" });
                }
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

/* ---------- Boot (Instant Guest Student Access — No Login Required) ---------- */
function init() {
    bindEvents();
    loadServices();

    const saved = loadSavedMeta();
    if (saved) {
        updateSavedBar(saved.token);
        elements.tokenInput.value = saved.token;
        checkQueue(saved.token, { silent: true, source: "refresh" });
    }

    connectLiveUpdates();
}

init();
