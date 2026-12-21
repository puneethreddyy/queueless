/* ==========================================================
   QueueLess — Guest Student + Single Staff Admin Portal Logic
   ========================================================== */

const STAFF_KEY_STORAGE = "queueless_staff_key_v1";

const el = {
    serverStatus: document.getElementById("portalServerStatus"),

    selectStudentBtn: document.getElementById("selectStudentBtn"),
    selectStaffBtn: document.getElementById("selectStaffBtn"),
    studentPanel: document.getElementById("studentPanel"),
    staffPanel: document.getElementById("staffPanel"),

    continueGuestBtn: document.getElementById("continueGuestBtn"),

    staffModeTabs: document.getElementById("staffModeTabs"),
    staffTabAccount: document.getElementById("staffTabAccount"),
    staffTabKey: document.getElementById("staffTabKey"),
    staffLoginForm: document.getElementById("staffLoginForm"),
    staffEmail: document.getElementById("staffEmail"),
    staffPassword: document.getElementById("staffPassword"),
    staffAccountError: document.getElementById("staffAccountError"),
    staffAccountSubmitBtn: document.getElementById("staffAccountSubmitBtn"),
    staffKeyForm: document.getElementById("staffKeyForm"),
    staffKeyInput: document.getElementById("staffKeyInput"),
    staffKeyError: document.getElementById("staffKeyError"),
    staffKeySubmitBtn: document.getElementById("staffKeySubmitBtn"),
    staffDevWrap: document.getElementById("staffDevWrap")
};

function setError(node, message) {
    node.textContent = message || "";
    node.classList.toggle("error", Boolean(message));
}

function selectRole(role) {
    const isStudent = role === "student";
    el.selectStudentBtn.classList.toggle("active", isStudent);
    el.selectStaffBtn.classList.toggle("active", !isStudent);
    el.selectStudentBtn.setAttribute("aria-pressed", String(isStudent));
    el.selectStaffBtn.setAttribute("aria-pressed", String(!isStudent));

    el.selectStudentBtn.querySelector(".role-select-badge").textContent = isStudent ? "Selected" : "Select";
    el.selectStaffBtn.querySelector(".role-select-badge").textContent = !isStudent ? "Selected" : "Select";

    el.studentPanel.classList.toggle("hidden", !isStudent);
    el.staffPanel.classList.toggle("hidden", isStudent);
    setError(el.staffAccountError, "");
    setError(el.staffKeyError, "");
}

function setStaffMode(mode) {
    const isKey = mode === "key";
    el.staffTabAccount.classList.toggle("active", !isKey);
    el.staffTabKey.classList.toggle("active", isKey);
    el.staffTabAccount.setAttribute("aria-selected", String(!isKey));
    el.staffTabKey.setAttribute("aria-selected", String(isKey));
    el.staffLoginForm.classList.toggle("hidden", isKey);
    el.staffKeyForm.classList.toggle("hidden", !isKey);
    setError(el.staffAccountError, "");
    setError(el.staffKeyError, "");
}

async function bootstrapPortal() {
    try {
        const svcResp = await fetch("/api/services");
        const svcData = await svcResp.json();
        if (svcResp.ok && svcData.success) {
            el.serverStatus.textContent = "Server Online";
            el.serverStatus.classList.add("online");
            el.staffDevWrap.classList.toggle("hidden", Boolean(svcData.staffAuthRequired));
            el.staffModeTabs.classList.toggle("hidden", !svcData.staffKeyEnabled);
        }
    } catch {
        el.serverStatus.textContent = "Server Offline";
        el.serverStatus.classList.add("offline");
        return;
    }

    // If the single staff admin is already signed in, go straight to Staff Console
    try {
        const meResp = await fetch("/api/auth/me");
        if (meResp.ok) {
            const meData = await meResp.json();
            if (meData.success && meData.user && meData.user.role === "staff") {
                window.location.replace("staff.html");
            }
        }
    } catch {
        // Stay on portal
    }
}

el.staffLoginForm.addEventListener("submit", async (e) => {
    e.preventDefault();
    setError(el.staffAccountError, "");

    const email = el.staffEmail.value.trim();
    const password = el.staffPassword.value;
    if (!email || !password) {
        setError(el.staffAccountError, "Please enter both staff email and password.");
        return;
    }

    el.staffAccountSubmitBtn.disabled = true;
    try {
        const resp = await fetch("/api/auth/login", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ email, password })
        });
        const data = await resp.json();

        if (!resp.ok || !data.success || data.user.role !== "staff") {
            setError(el.staffAccountError, data.error || "Invalid staff email or password.");
            return;
        }

        window.location.href = "staff.html";
    } catch {
        setError(el.staffAccountError, "Unable to connect to QueueLess server.");
    } finally {
        el.staffAccountSubmitBtn.disabled = false;
    }
});

el.staffKeyForm.addEventListener("submit", async (e) => {
    e.preventDefault();
    setError(el.staffKeyError, "");

    const key = el.staffKeyInput.value.trim();
    if (!key) {
        setError(el.staffKeyError, "Please enter the staff access key.");
        return;
    }

    el.staffKeySubmitBtn.disabled = true;
    try {
        const resp = await fetch("/api/queue?service=general", {
            headers: { "X-Staff-Key": key }
        });
        const data = await resp.json();

        if (!resp.ok || !data.success) {
            setError(el.staffKeyError, data.error || "Invalid staff access key.");
            return;
        }

        try {
            sessionStorage.setItem(STAFF_KEY_STORAGE, key);
        } catch {}
        window.location.href = "staff.html";
    } catch {
        setError(el.staffKeyError, "Unable to connect to QueueLess server.");
    } finally {
        el.staffKeySubmitBtn.disabled = false;
    }
});

el.selectStudentBtn.addEventListener("click", () => selectRole("student"));
el.selectStaffBtn.addEventListener("click", () => selectRole("staff"));
el.staffTabAccount.addEventListener("click", () => setStaffMode("account"));
el.staffTabKey.addEventListener("click", () => setStaffMode("key"));

if (new URLSearchParams(window.location.search).get("role") === "staff") {
    selectRole("staff");
}

bootstrapPortal();
