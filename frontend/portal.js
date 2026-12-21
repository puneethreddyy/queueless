/* ==========================================================
   QueueLess — Unified Dual-Role Authentication Portal Logic
   ========================================================== */

const STAFF_KEY_STORAGE = "queueless_staff_key_v1";

const el = {
    serverStatus: document.getElementById("portalServerStatus"),

    selectStudentBtn: document.getElementById("selectStudentBtn"),
    selectStaffBtn: document.getElementById("selectStaffBtn"),
    studentPanel: document.getElementById("studentPanel"),
    staffPanel: document.getElementById("staffPanel"),

    /* Student */
    studentTabLogin: document.getElementById("studentTabLogin"),
    studentTabRegister: document.getElementById("studentTabRegister"),
    studentFormTitle: document.getElementById("studentFormTitle"),
    studentAuthForm: document.getElementById("studentAuthForm"),
    studentNameGroup: document.getElementById("studentNameGroup"),
    studentName: document.getElementById("studentName"),
    studentEmail: document.getElementById("studentEmail"),
    studentPassword: document.getElementById("studentPassword"),
    studentError: document.getElementById("studentError"),
    studentSubmitBtn: document.getElementById("studentSubmitBtn"),
    studentGuestWrap: document.getElementById("studentGuestWrap"),

    /* Staff */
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

let studentMode = "login";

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
    setError(el.studentError, "");
    setError(el.staffAccountError, "");
    setError(el.staffKeyError, "");
}

function setStudentMode(mode) {
    studentMode = mode;
    const isReg = mode === "register";
    el.studentTabLogin.classList.toggle("active", !isReg);
    el.studentTabRegister.classList.toggle("active", isReg);
    el.studentTabLogin.setAttribute("aria-selected", String(!isReg));
    el.studentTabRegister.setAttribute("aria-selected", String(isReg));
    el.studentNameGroup.classList.toggle("hidden", !isReg);
    el.studentFormTitle.textContent = isReg ? "Create Student Account" : "Student Sign In";
    el.studentSubmitBtn.textContent = isReg ? "Create Account & Continue" : "Sign In to Student Dashboard";
    setError(el.studentError, "");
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

/* ---------- Check server auth mode + existing session ---------- */
async function bootstrapPortal() {
    try {
        const svcResp = await fetch("/api/services");
        const svcData = await svcResp.json();
        if (svcResp.ok && svcData.success) {
            el.serverStatus.textContent = "Server Online";
            el.serverStatus.classList.add("online");
            el.studentGuestWrap.classList.toggle("hidden", Boolean(svcData.requireAuth));
            el.staffDevWrap.classList.toggle("hidden", Boolean(svcData.staffAuthRequired));
        }
    } catch {
        el.serverStatus.textContent = "Server Offline";
        el.serverStatus.classList.add("offline");
        return;
    }

    // If user already has an active session cookie, route straight to their portal
    try {
        const meResp = await fetch("/api/auth/me");
        if (meResp.ok) {
            const meData = await meResp.json();
            if (meData.success && meData.user) {
                if (meData.user.role === "staff") {
                    window.location.replace("staff.html");
                } else {
                    window.location.replace("student.html");
                }
            }
        }
    } catch {
        // Stay on login page
    }
}

/* ---------- Student Auth ---------- */
el.studentAuthForm.addEventListener("submit", async (e) => {
    e.preventDefault();
    setError(el.studentError, "");

    const isReg = studentMode === "register";
    const endpoint = isReg ? "/api/auth/register" : "/api/auth/login";
    const payload = isReg
        ? {
            name: el.studentName.value.trim(),
            email: el.studentEmail.value.trim(),
            password: el.studentPassword.value
        }
        : {
            email: el.studentEmail.value.trim(),
            password: el.studentPassword.value
        };

    el.studentSubmitBtn.disabled = true;
    try {
        const resp = await fetch(endpoint, {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify(payload)
        });
        const data = await resp.json();

        if (!resp.ok || !data.success) {
            setError(el.studentError, data.error || "Sign-in failed.");
            return;
        }

        if (data.user.role !== "student") {
            await fetch("/api/auth/logout", { method: "POST" }).catch(() => {});
            setError(el.studentError, "This is a Staff account. Please switch to 'I'm Staff' above.");
            return;
        }

        window.location.href = "student.html";
    } catch {
        setError(el.studentError, "Unable to connect to QueueLess server.");
    } finally {
        el.studentSubmitBtn.disabled = false;
    }
});

/* ---------- Staff Account Login ---------- */
el.staffLoginForm.addEventListener("submit", async (e) => {
    e.preventDefault();
    setError(el.staffAccountError, "");

    el.staffAccountSubmitBtn.disabled = true;
    try {
        const resp = await fetch("/api/auth/login", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({
                email: el.staffEmail.value.trim(),
                password: el.staffPassword.value
            })
        });
        const data = await resp.json();

        if (!resp.ok || !data.success) {
            setError(el.staffAccountError, data.error || "Invalid staff credentials.");
            return;
        }

        if (data.user.role !== "staff") {
            await fetch("/api/auth/logout", { method: "POST" }).catch(() => {});
            setError(el.staffAccountError, "Access denied: this is a Student account, not Staff.");
            return;
        }

        window.location.href = "staff.html";
    } catch {
        setError(el.staffAccountError, "Unable to connect to QueueLess server.");
    } finally {
        el.staffAccountSubmitBtn.disabled = false;
    }
});

/* ---------- Staff Key Unlock ---------- */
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
        } catch {
            // Ignore storage restriction
        }
        window.location.href = "staff.html";
    } catch {
        setError(el.staffKeyError, "Unable to connect to QueueLess server.");
    } finally {
        el.staffKeySubmitBtn.disabled = false;
    }
});

/* ---------- Event Listeners ---------- */
el.selectStudentBtn.addEventListener("click", () => selectRole("student"));
el.selectStaffBtn.addEventListener("click", () => selectRole("staff"));
el.studentTabLogin.addEventListener("click", () => setStudentMode("login"));
el.studentTabRegister.addEventListener("click", () => setStudentMode("register"));
el.staffTabAccount.addEventListener("click", () => setStaffMode("account"));
el.staffTabKey.addEventListener("click", () => setStaffMode("key"));

/* Allow deep-linking via /?role=staff */
if (new URLSearchParams(window.location.search).get("role") === "staff") {
    selectRole("staff");
}

bootstrapPortal();
