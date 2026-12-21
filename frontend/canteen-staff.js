/* ==========================================================
   QueueLess — Simple Canteen Live Orders Panel (Staff Only)
   Backend handles scheduling, batching, priority & ETA automatically.
   ========================================================== */

(function () {
    const container = document.getElementById("canteenIntelSection");
    if (!container) return;

    let lastDash = null;
    let noticeTimer = null;
    let clockTimer = null;
    let serverOffsetMs = 0;

    function getAuthHeaders() {
        try {
            const key = sessionStorage.getItem("queueless_staff_key_v1") || "";
            return key ? { "X-Staff-Key": key } : {};
        } catch {
            return {};
        }
    }

    function clearEl(node) {
        while (node.firstChild) node.removeChild(node.firstChild);
    }

    function mk(tag, cls, text) {
        const node = document.createElement(tag);
        if (cls) node.className = cls;
        if (text !== undefined) node.textContent = String(text);
        return node;
    }

    function formatCountdown(totalSec) {
        const sec = Math.max(0, Math.round(totalSec));
        const mins = Math.floor(sec / 60);
        const rem = sec % 60;
        return `${mins}:${String(rem).padStart(2, "0")}`;
    }

    function showNotice(message, isError = true) {
        const banner = document.getElementById("ciNoticeBanner");
        if (!banner) return;
        banner.textContent = message;
        banner.classList.remove("hidden", "is-error", "is-ok");
        banner.classList.add(isError ? "is-error" : "is-ok");
        if (noticeTimer) window.clearTimeout(noticeTimer);
        noticeTimer = window.setTimeout(() => {
            banner.classList.add("hidden");
        }, 4000);
    }

    function statusBadge(status) {
        const map = {
            waiting: ["badge-waiting", "Waiting"],
            preparing: ["badge-preparing", "Preparing"],
            ready: ["badge-ready", "Ready"],
            served: ["badge-served", "Served"],
            skipped: ["badge-skipped", "Skipped"],
            cancelled: ["badge-cancelled", "Cancelled"]
        };
        const [cls, label] = map[status] || ["badge-waiting", status];
        return mk("span", `status-badge ${cls}`, label);
    }

    async function apiPost(url, payload) {
        const resp = await fetch(url, {
            method: "POST",
            headers: {
                "Content-Type": "application/json",
                ...getAuthHeaders()
            },
            body: JSON.stringify(payload)
        });
        const data = await resp.json().catch(() => ({}));
        if (!resp.ok || !data.success) {
            throw new Error(data.error || "Request failed");
        }
        return data;
    }

    async function updateStatus(token, status) {
        try {
            await apiPost("/api/canteen/order/status", { token, status });
            showNotice(`${token} marked as ${status}.`, false);
            await window.refreshCanteenIntel();
        } catch (err) {
            showNotice(err.message, true);
        }
    }

    function updateLiveCountdowns() {
        const nowMs = Date.now() + serverOffsetMs;
        container.querySelectorAll("[data-ready-at]").forEach((el) => {
            const readyAtSec = parseInt(el.dataset.readyAt, 10);
            if (!readyAtSec || readyAtSec <= 0) return;
            const remSec = Math.max(0, Math.round((readyAtSec * 1000 - nowMs) / 1000));
            el.textContent = remSec > 0 ? formatCountdown(remSec) : "00:00";
        });
    }

    function ensureClockRunning() {
        if (clockTimer !== null) return;
        clockTimer = window.setInterval(() => {
            if (!container.classList.contains("hidden")) {
                updateLiveCountdowns();
            }
        }, 1000);
    }

    function buildShell() {
        if (container.dataset.ready === "1") return;
        container.dataset.ready = "1";
        clearEl(container);

        const card = mk("section", "card ci-card");

        const header = mk("div", "ci-header");
        const titleWrap = mk("div");
        titleWrap.appendChild(mk("span", "card-kicker", "Campus Canteen"));
        titleWrap.appendChild(mk("h2", "", "Live Orders"));
        header.appendChild(titleWrap);

        const headActions = mk("div", "ci-head-actions");
        const callNextBtn = mk("button", "btn btn-primary btn-sm", "Call Next");
        callNextBtn.type = "button";
        callNextBtn.id = "ciCallNextBtn";
        callNextBtn.addEventListener("click", () => window.callNextCanteenOrder());

        const refreshBtn = mk("button", "btn btn-secondary btn-sm", "Refresh");
        refreshBtn.type = "button";
        refreshBtn.addEventListener("click", () => window.refreshCanteenIntel());

        headActions.appendChild(callNextBtn);
        headActions.appendChild(refreshBtn);
        header.appendChild(headActions);
        card.appendChild(header);

        const kpiGrid = mk("div", "ci-kpi-grid");
        kpiGrid.id = "ciKpiGrid";
        card.appendChild(kpiGrid);

        const notice = mk("div", "ci-notice hidden");
        notice.id = "ciNoticeBanner";
        notice.setAttribute("role", "status");
        card.appendChild(notice);

        const ordersWrap = mk("div", "ci-orders-wrap");
        ordersWrap.id = "ciOrdersWrap";
        card.appendChild(ordersWrap);

        const menuDetails = mk("details", "ci-menu-details");
        const summary = mk("summary", "", "Menu Availability (toggle sold-out items)");
        const menuList = mk("div", "ci-menu-toggles");
        menuList.id = "ciMenuToggles";
        menuDetails.appendChild(summary);
        menuDetails.appendChild(menuList);
        card.appendChild(menuDetails);

        container.appendChild(card);
        ensureClockRunning();
    }

    function renderKpis(d) {
        const grid = document.getElementById("ciKpiGrid");
        if (!grid) return;
        clearEl(grid);
        const s = d.summary;
        [
            ["Pending", s.pending !== undefined ? s.pending : (s.waiting + s.preparing + s.ready), "accent-lime"],
            ["Waiting", s.waiting, ""],
            ["Preparing", s.preparing, "accent-amber"],
            ["Ready", s.ready, ""],
            ["Completed", s.completed !== undefined ? s.completed : (s.served + s.cancelled), "accent-violet"],
            ["Skipped", s.skipped, "accent-amber"]
        ].forEach(([lbl, val, cls]) => {
            const c = mk("div", "ci-kpi");
            c.appendChild(mk("span", "", lbl));
            c.appendChild(mk("strong", cls, val));
            grid.appendChild(c);
        });

        const callBtn = document.getElementById("ciCallNextBtn");
        if (callBtn) {
            const next = findNextWaiting(d);
            callBtn.disabled = !next;
            callBtn.textContent = next ? `Call Next (${next.token})` : "No Waiting Orders";
        }
    }

    function findNextWaiting(d) {
        if (!d || !Array.isArray(d.orders)) return null;
        return d.orders.find((o) => o.status === "waiting") || null;
    }

    function renderOrders(d) {
        const wrap = document.getElementById("ciOrdersWrap");
        if (!wrap) return;
        clearEl(wrap);

        if (!d.orders || d.orders.length === 0) {
            wrap.appendChild(mk("div", "table-empty", "No canteen orders yet. New orders will appear here automatically."));
            return;
        }

        const tblWrap = mk("div", "table-wrap");
        const tbl = mk("table", "ops-table");
        const thead = mk("thead");
        const htr = mk("tr");
        ["Token", "Ordered Food Items", "Est. Completion", "Status", "Actions"].forEach((h) => {
            htr.appendChild(mk("th", "", h));
        });
        thead.appendChild(htr);
        tbl.appendChild(thead);

        const tbody = mk("tbody");
        // Show active/waiting/preparing/ready first in FCFS order, then skipped & completed
        const orderRank = { preparing: 0, ready: 1, waiting: 2, skipped: 3, served: 4, cancelled: 5 };
        const sorted = d.orders.slice().sort((a, b) => {
            const ra = orderRank[a.status] ?? 9;
            const rb = orderRank[b.status] ?? 9;
            if (ra !== rb) return ra - rb;
            return a.id - b.id;
        });

        sorted.forEach((o) => {
            const tr = mk("tr");

            const tdTok = mk("td");
            tdTok.appendChild(mk("div", "token-cell", o.token));
            if (o.queuePosition > 0) {
                tdTok.appendChild(mk("div", "field-hint", `#${o.queuePosition}`));
            }

            const tdItems = mk("td");
            const itemTxt = o.items.map((it) => `${it.quantity}× ${it.name}`).join(", ");
            tdItems.appendChild(mk("div", "", itemTxt || "Legacy token"));
            tdItems.appendChild(mk("div", "field-hint", `₹${Number(o.totalPrice).toFixed(0)}`));

            const tdEta = mk("td");
            const isCooking = o.status === "waiting" || o.status === "preparing";
            if (isCooking) {
                if (o.foodReadyMinutes < 0) {
                    tdEta.appendChild(mk("span", "ci-delayed", o.blockedReason || "Delayed"));
                } else {
                    const span = mk("span", "countdown-live ci-eta", formatCountdown(o.remainingSeconds || 0));
                    span.dataset.readyAt = String(o.readyAt || 0);
                    tdEta.appendChild(span);
                }
            } else if (o.status === "ready") {
                tdEta.appendChild(mk("span", "ci-ready-txt", "Ready"));
            } else {
                tdEta.appendChild(mk("span", "field-hint", "—"));
            }

            const tdSt = mk("td");
            tdSt.appendChild(statusBadge(o.status));

            const tdAct = mk("td");
            const actWrap = mk("div", "row-actions");
            const addBtn = (lbl, cls, st) => {
                const b = mk("button", `btn btn-sm ${cls}`, lbl);
                b.type = "button";
                b.addEventListener("click", () => updateStatus(o.token, st));
                actWrap.appendChild(b);
            };
            if (o.status === "waiting") {
                addBtn("Preparing", "btn-amber", "preparing");
                addBtn("Served", "btn-primary", "served");
                addBtn("Skip", "btn-ghost", "skipped");
                addBtn("Cancel", "btn-coral", "cancelled");
            } else if (o.status === "preparing") {
                addBtn("Ready", "btn-violet", "ready");
                addBtn("Served", "btn-primary", "served");
                addBtn("Cancel", "btn-coral", "cancelled");
            } else if (o.status === "ready" || o.status === "skipped") {
                addBtn("Served", "btn-primary", "served");
                addBtn("Cancel", "btn-coral", "cancelled");
            }
            tdAct.appendChild(actWrap);

            tr.appendChild(tdTok);
            tr.appendChild(tdItems);
            tr.appendChild(tdEta);
            tr.appendChild(tdSt);
            tr.appendChild(tdAct);
            tbody.appendChild(tr);
        });

        tbl.appendChild(tbody);
        tblWrap.appendChild(tbl);
        wrap.appendChild(tblWrap);
        updateLiveCountdowns();
    }

    function renderMenuToggles(d) {
        const list = document.getElementById("ciMenuToggles");
        if (!list) return;
        clearEl(list);
        (d.menu || []).forEach((m) => {
            const btn = mk(
                "button",
                `ci-menu-chip ${m.available ? "is-on" : "is-off"}`,
                `${m.name} · ${m.available ? "Available" : "Sold Out"}`
            );
            btn.type = "button";
            btn.addEventListener("click", async () => {
                try {
                    await apiPost("/api/canteen/menu/update", { id: m.id, available: !m.available });
                    showNotice(`${m.name} marked ${!m.available ? "available" : "unavailable"}.`, false);
                    await window.refreshCanteenIntel();
                } catch (err) {
                    showNotice(err.message, true);
                }
            });
            list.appendChild(btn);
        });
    }

    window.callNextCanteenOrder = async function () {
        const next = findNextWaiting(lastDash);
        if (!next) {
            showNotice("No waiting canteen orders right now.", true);
            return;
        }
        await updateStatus(next.token, "preparing");
    };

    window.refreshCanteenIntel = async function () {
        buildShell();
        try {
            const resp = await fetch("/api/canteen/dashboard", { headers: getAuthHeaders() });
            if (!resp.ok) return;
            const d = await resp.json();
            if (!d.success) return;
            lastDash = d;
            if (d.serverNow) {
                serverOffsetMs = d.serverNow * 1000 - Date.now();
            }
            renderKpis(d);
            renderOrders(d);
            renderMenuToggles(d);
        } catch {}
    };

    window.setCanteenIntelVisible = function (visible) {
        container.classList.toggle("hidden", !visible);
        if (visible) {
            window.refreshCanteenIntel();
        }
    };
})();
