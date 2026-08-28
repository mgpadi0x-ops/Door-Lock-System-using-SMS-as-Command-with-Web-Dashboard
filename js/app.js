// public/js/app.js
//
// Deliberately split into one small function per concern (auth flow, nav,
// and one load/render pair per dashboard view) rather than one big
// controller — if something's wrong with, say, the SMS log table, you
// only need to look at loadSmsLog()/renderSmsLog().

let overviewPollTimer = null;
let activeDeviceId = null;
const enrollmentPollTimers = new Map();

// ============================================================
// Bootstrapping
// ============================================================

document.addEventListener('DOMContentLoaded', () => {
  if (Auth.isLoggedIn()) {
    showApp();
  } else {
    showLogin();
  }
  wireLoginForms();
  wireNav();
  wireOverview();
  wireUsers();
  wireModeAndGuest();
  wireAccessLogFilter();
  wireAdmins();
});

function showLogin() {
  document.getElementById('loginScreen').classList.remove('hidden');
  document.getElementById('appShell').classList.add('hidden');
}

function showApp() {
  document.getElementById('loginScreen').classList.add('hidden');
  document.getElementById('appShell').classList.remove('hidden');
  switchView('overview');
}

// ============================================================
// Login flow
// ============================================================

function wireLoginForms() {
  const loginForm = document.getElementById('loginForm');

  loginForm.addEventListener('submit', async (e) => {
    e.preventDefault();
    hide('loginError');
    const username = document.getElementById('loginUsername').value.trim();
    const password = document.getElementById('loginPassword').value;

    try {
      const result = await apiFetch('/auth/login', { method: 'POST', body: JSON.stringify({ username, password }) });
      Auth.setToken(result.token);
      showApp();
    } catch (err) {
      showError('loginError', err.message);
    }
  });

  document.getElementById('logoutBtn').addEventListener('click', () => {
    Auth.clearToken();
    clearInterval(overviewPollTimer);
    window.location.reload();
  });
}

// ============================================================
// Navigation
// ============================================================

function wireNav() {
  document.querySelectorAll('.nav-item[data-view]').forEach((btn) => {
    btn.addEventListener('click', () => switchView(btn.dataset.view));
  });
}

function switchView(name) {
  document.querySelectorAll('.nav-item[data-view]').forEach((btn) => {
    btn.classList.toggle('active', btn.dataset.view === name);
  });
  document.querySelectorAll('.view').forEach((section) => {
    section.classList.toggle('hidden', section.id !== `view-${name}`);
  });

  clearInterval(overviewPollTimer);
  enrollmentPollTimers.forEach((timer) => clearInterval(timer));
  enrollmentPollTimers.clear();

  // Load fresh data every time a view is opened.
  if (name === 'overview') { loadOverview(); overviewPollTimer = setInterval(loadOverview, 10000); }
  if (name === 'users') loadEmployees();
  if (name === 'mode') loadSingleDevice();
  if (name === 'sms') loadSmsLog();
  if (name === 'access') loadAccessLog();
  if (name === 'admins') loadAdmins();
}

// ============================================================
// Overview
// ============================================================

function wireOverview() {
  document.querySelectorAll('#view-overview button[data-mode]').forEach((btn) => {
    btn.addEventListener('click', () => sendModeCommand(btn.dataset.mode));
  });
}

async function loadOverview() {
  try {
    const [devices, log] = await Promise.all([
      apiFetch('/devices'),
      apiFetch('/access-log?limit=30'),
    ]);
    activeDeviceId = devices[0]?.device_id || null;
    renderDeviceCards(devices);
    renderLogTail('overviewLogTail', log);
    renderSyncPill(devices);
  } catch (err) {
    console.error('Overview load failed:', err);
  }
}

function renderSyncPill(devices) {
  const pill = document.getElementById('syncPill');
  const anyOnline = devices.some((d) => d.connectivity === 'online');
  pill.innerHTML = anyOnline
    ? `<span class="pill-dot live dot-online"></span> synced`
    : `<span class="pill-dot dot-offline"></span> no device online`;
}

function renderDeviceCards(devices) {
  const container = document.getElementById('deviceCards');
  if (devices.length === 0) {
    container.innerHTML = `<div class="panel text-muted">No devices have checked in yet.</div>`;
    return;
  }

  container.innerHTML = devices.map((d) => `
    <div class="panel">
      <div class="topbar">
        <h2 style="margin:0">${escapeHtml(d.device_id)}</h2>
        <span class="pill">
          <span class="pill-dot ${d.connectivity === 'online' ? 'live dot-online' : 'dot-offline'}"></span>
          ${d.connectivity === 'online' ? 'online' : 'offline'}
        </span>
      </div>
      <div class="stat-row"><span class="stat-label">Mode</span><span class="stat-value mode-${d.mode}">${d.mode}</span></div>
      <div class="stat-row"><span class="stat-label">Physical lock state</span><span class="stat-value">${escapeHtml(d.lock_state || 'UNKNOWN')}</span></div>
      ${d.mode === 'GUEST' && d.guest_until ? `<div class="stat-row"><span class="stat-label">Guest window ends</span><span class="stat-value">${formatTime(d.guest_until)}</span></div>` : ''}
      <div class="stat-row"><span class="stat-label">Battery</span><span class="stat-value">${d.battery != null ? d.battery + '%' : '—'}</span></div>
      <div class="stat-row"><span class="stat-label">Offline queue depth</span><span class="stat-value">${d.queue_depth ?? 0}</span></div>
      <div class="stat-row"><span class="stat-label">Last synced</span><span class="stat-value">${formatTime(d.last_synced)}</span></div>
    </div>
  `).join('');
}

function renderLogTail(elementId, rows) {
  const el = document.getElementById(elementId);
  if (rows.length === 0) {
    el.innerHTML = `<div class="text-muted">No events logged yet.</div>`;
    return;
  }
  el.innerHTML = rows.map((r) => `
    <div class="log-line type-${r.event_type}">
      <span class="log-time">${formatTime(r.synced_at)}</span>
      <span class="log-type">${r.event_type.replace('_', ' ')}</span>
      <span>${escapeHtml(logSummary(r))}</span>
    </div>
  `).join('');
}

function logSummary(r) {
  if (r.event_type === 'fingerprint') return `Employee ${r.employee_id || '?'} · ${r.device_id}`;
  if (r.event_type === 'key_override') return `Manual key used · ${r.device_id}`;
  if (r.event_type === 'guest_access') return `Guest entry · ${r.device_id}`;
  if (r.event_type === 'dashboard_command') return `${r.admin_phone || 'admin'} set mode ${r.mode} · ${r.detail || ''}`;
  return r.detail || r.device_id;
}

// ============================================================
// Users
// ============================================================

function wireUsers() {
  let currentEnrollment = null;
  const modal = document.getElementById('enrollmentModal');
  const modalText = document.getElementById('enrollmentModalText');
  const modalError = document.getElementById('enrollmentModalError');

  const closeModal = () => modal.classList.add('hidden');
  const showScanLater = () => {
    modalText.textContent = 'The user is marked Unenrolled. Open Allow List, choose this user, and press Continue scanning when the door device is online. Place the same finger on the scanner until the device confirms enrollment.';
    document.getElementById('continueScanBtn').classList.add('hidden');
    document.getElementById('scanLaterBtn').textContent = 'Close';
  };

  const openEnrollmentModal = (enrollment) => {
    currentEnrollment = enrollment;
    modalText.textContent = `${enrollment.name} is Unenrolled. Continue only when the device is online and the user is ready to scan.`;
    modalError.classList.add('hidden');
    document.getElementById('continueScanBtn').classList.remove('hidden');
    document.getElementById('scanLaterBtn').textContent = 'Scan later';
    modal.classList.remove('hidden');
  };

  document.addEventListener('resume-enrollment', (event) => openEnrollmentModal(event.detail));

  document.getElementById('cancelEnrollmentBtn').addEventListener('click', () => {
    currentEnrollment = null;
    closeModal();
  });

  document.getElementById('scanLaterBtn').addEventListener('click', () => {
    if (document.getElementById('scanLaterBtn').textContent === 'Close') closeModal();
    else showScanLater();
  });

  document.getElementById('continueScanBtn').addEventListener('click', async () => {
    if (!currentEnrollment) return;
    modalError.classList.add('hidden');
    try {
      await apiFetch(`/employees/enrollment/${encodeURIComponent(currentEnrollment.enrollment_id)}/start`, { method: 'POST' });
      closeModal();
      startEnrollmentPolling(currentEnrollment, document.getElementById('enrollmentFeedback'));
    } catch (err) {
      modalError.textContent = err.message;
      modalError.classList.remove('hidden');
    }
  });

  document.getElementById('addEmployeeForm').addEventListener('submit', async (e) => {
    e.preventDefault();
    const name = document.getElementById('empName').value.trim();
    const role = document.getElementById('empRole').value.trim();
    const feedback = document.getElementById('enrollmentFeedback');

    try {
      const enrollment = await apiFetch('/employees/enroll', {
        method: 'POST',
        body: JSON.stringify({ name, role }),
      });
      e.target.reset();
      openEnrollmentModal(enrollment);
      feedback.textContent = `${name} is waiting for biometric enrollment.`;
      loadEmployees();
    } catch (err) {
      feedback.textContent = `Enrollment failed: ${err.message}`;
    }
  });

  function startEnrollmentPolling(enrollment, feedback) {
    feedback.textContent = 'Scanner ready. Place the finger on the scanner.';
    const timer = setInterval(async () => {
      const status = await apiFetch(`/employees/enrollment/${encodeURIComponent(enrollment.enrollment_id)}`);
      if (status.status === 'completed' || status.status === 'failed') {
        clearInterval(timer);
        enrollmentPollTimers.delete(enrollment.enrollment_id);
        feedback.textContent = status.status === 'completed'
          ? `${enrollment.name} was enrolled successfully.`
          : `${enrollment.name} was not enrolled. Try again when the scanner is ready.`;
        loadEmployees();
      }
    }, 1500);
    enrollmentPollTimers.set(enrollment.enrollment_id, timer);
  }
}

async function loadEmployees() {
  try {
    const employees = await apiFetch('/employees');
    renderEmployees(employees);
  } catch (err) {
    console.error('Employee load failed:', err);
  }
}

function renderEmployees(employees) {
  const body = document.getElementById('employeeTableBody');
  body.innerHTML = employees.map((emp) => `
    <tr>
      <td>${escapeHtml(emp.name)}</td>
      <td>${escapeHtml(emp.role || '—')}</td>
      <td><span class="badge ${emp.status === 'active' ? 'ok' : emp.status === 'inactive' ? 'bad' : 'pending'}">${emp.status === 'unenrolled' ? 'Unenrolled' : emp.status === 'inactive' ? 'Inactive' : 'Active'}</span></td>
      <td>
        ${emp.status === 'unenrolled'
          ? `<button class="btn" data-action="resume-enrollment" data-enrollment-id="${escapeHtml(emp.enrollment_id)}" data-name="${escapeHtml(emp.name)}" data-role="${escapeHtml(emp.role || '')}" data-employee-id="${escapeHtml(emp.id)}">Continue scanning</button>`
          : `<button class="btn" data-action="toggle" data-id="${escapeHtml(emp.id)}" data-status="${emp.status}">${emp.status === 'active' ? 'Deactivate' : 'Reactivate'}</button>`}
        <button class="btn danger" data-action="delete" data-id="${escapeHtml(emp.id)}" data-enrollment-id="${escapeHtml(emp.enrollment_id || '')}">Delete</button>
      </td>
    </tr>
  `).join('');

  body.querySelectorAll('button[data-action="toggle"]').forEach((btn) => {
    btn.addEventListener('click', async () => {
      const nextStatus = btn.dataset.status === 'active' ? 'inactive' : 'active';
      try {
        await apiFetch(`/employees/${encodeURIComponent(btn.dataset.id)}`, {
          method: 'PATCH',
          body: JSON.stringify({ status: nextStatus }),
        });
        loadEmployees();
      } catch (err) {
        alert(err.message);
      }
    });
  });

  body.querySelectorAll('button[data-action="resume-enrollment"]').forEach((btn) => {
    btn.addEventListener('click', () => {
      document.dispatchEvent(new CustomEvent('resume-enrollment', {
        detail: {
          enrollment_id: btn.dataset.enrollmentId,
          employee_id: btn.dataset.employeeId,
          name: btn.dataset.name,
          role: btn.dataset.role || null,
        },
      }));
    });
  });

  body.querySelectorAll('button[data-action="delete"]').forEach((btn) => {
    btn.addEventListener('click', async () => {
      const name = btn.closest('tr').querySelector('td').textContent.trim();
      if (!window.confirm(`Delete ${name} from the Allow List?`)) return;
      try {
        const path = btn.dataset.enrollmentId
          ? `/employees/enrollment/${encodeURIComponent(btn.dataset.enrollmentId)}`
          : `/employees/${encodeURIComponent(btn.dataset.id)}`;
        await apiFetch(path, { method: 'DELETE' });
        loadEmployees();
      } catch (err) {
        alert(err.message);
      }
    });
  });
}

// ============================================================
// Mode & Guest
// ============================================================

function wireModeAndGuest() {
  document.querySelectorAll('#view-mode button[data-mode]').forEach((btn) => {
    btn.addEventListener('click', () => sendModeCommand(btn.dataset.mode));
  });

  document.getElementById('guestForm').addEventListener('submit', (e) => {
    e.preventDefault();
    const minutes = Number(document.getElementById('guestMinutes').value);
    const relockAfterFirstEntry = document.getElementById('guestRelock').value === 'true';
    sendModeCommand('GUEST', { minutes, relockAfterFirstEntry });
  });
}

async function loadSingleDevice() {
  try {
    const devices = await apiFetch('/devices');
    activeDeviceId = devices[0]?.device_id || null;
  } catch (err) {
    console.error('Device list load failed:', err);
  }
}

async function sendModeCommand(mode, extra = {}) {
  const overviewVisible = !document.getElementById('view-overview').classList.contains('hidden');
  const feedback = document.getElementById(overviewVisible ? 'overviewCommandFeedback' : 'commandFeedback');
  if (!activeDeviceId) await loadSingleDevice();
  const deviceId = activeDeviceId;
  if (!deviceId) { feedback.textContent = 'No device selected.'; return; }

  try {
    const result = await apiFetch(`/devices/${encodeURIComponent(deviceId)}/mode`, {
      method: 'POST',
      body: JSON.stringify({ mode, ...extra }),
    });
    feedback.textContent = `Sent: ${mode}${result.guest_until ? ` until ${formatTime(result.guest_until)}` : ''}`;
    loadSingleDevice();
  } catch (err) {
    feedback.textContent = `Error: ${err.message}`;
  }
}

// ============================================================
// SMS Log
// ============================================================

async function loadSmsLog() {
  try {
    const rows = await apiFetch('/sms-log?limit=200');
    document.getElementById('smsTableBody').innerHTML = rows.map((r) => `
      <tr>
        <td class="mono">${formatTime(r.synced_at)}</td>
        <td class="mono">${escapeHtml(r.from_phone)}</td>
        <td class="mono">${escapeHtml(r.command_raw)}</td>
        <td><span class="badge ${r.accepted ? 'ok' : 'bad'}">${r.accepted ? 'accepted' : 'rejected'}</span> ${r.reason ? `<span class="text-muted">${escapeHtml(r.reason)}</span>` : ''}</td>
        <td class="mono">${escapeHtml(r.device_id)}</td>
      </tr>
    `).join('') || `<tr><td colspan="5" class="text-muted">No SMS commands logged yet.</td></tr>`;
  } catch (err) {
    console.error('SMS log load failed:', err);
  }
}

// ============================================================
// Access Log
// ============================================================

function wireAccessLogFilter() {
  document.getElementById('accessTypeFilter').addEventListener('change', loadAccessLog);
}

async function loadAccessLog() {
  try {
    const type = document.getElementById('accessTypeFilter').value;
    const query = type ? `?event_type=${encodeURIComponent(type)}&limit=200` : '?limit=200';
    const rows = await apiFetch(`/access-log${query}`);
    document.getElementById('accessTableBody').innerHTML = rows.map((r) => `
      <tr>
        <td class="mono">${formatTime(r.synced_at)}</td>
        <td>${r.event_type.replace('_', ' ')}</td>
        <td class="mono">${escapeHtml(r.employee_id || r.admin_phone || '—')}</td>
        <td>${r.mode || '—'}</td>
        <td class="text-muted">${escapeHtml(r.detail || '—')}</td>
        <td class="mono">${escapeHtml(r.device_id)}</td>
      </tr>
    `).join('') || `<tr><td colspan="6" class="text-muted">No events match this filter.</td></tr>`;
  } catch (err) {
    console.error('Access log load failed:', err);
  }
}

// ============================================================
// Admins
// ============================================================

function wireAdmins() {
  document.getElementById('addAdminForm').addEventListener('submit', async (e) => {
    e.preventDefault();
    const phone = document.getElementById('adminPhone').value.trim();
    const name = document.getElementById('adminName').value.trim();
    const username = document.getElementById('adminUsername').value.trim();
    const password = document.getElementById('adminPassword').value;

    try {
      await apiFetch('/admins', { method: 'POST', body: JSON.stringify({ phone, name, username, password }) });
      e.target.reset();
      loadAdmins();
    } catch (err) {
      alert(err.message);
    }
  });
}

async function loadAdmins() {
  try {
    const admins = await apiFetch('/admins');
    document.getElementById('adminTableBody').innerHTML = admins.map((a) => `
      <tr>
        <td class="mono">${escapeHtml(a.phone)}</td>
        <td>${escapeHtml(a.name || '—')}</td>
        <td class="mono">${escapeHtml(a.username || '—')}</td>
        <td class="mono">${escapeHtml(a.added_by || 'seed')}</td>
        <td><button class="btn danger" data-phone="${escapeHtml(a.phone)}">Remove</button></td>
      </tr>
    `).join('');

    document.querySelectorAll('#adminTableBody button[data-phone]').forEach((btn) => {
      btn.addEventListener('click', async () => {
        if (!confirm(`Remove admin ${btn.dataset.phone}?`)) return;
        try {
          await apiFetch(`/admins/${encodeURIComponent(btn.dataset.phone)}`, { method: 'DELETE' });
          loadAdmins();
        } catch (err) {
          alert(err.message);
        }
      });
    });
  } catch (err) {
    console.error('Admin list load failed:', err);
  }
}

// ============================================================
// Small shared helpers
// ============================================================

function hide(id) { document.getElementById(id).classList.add('hidden'); }
function showError(id, message) {
  const el = document.getElementById(id);
  el.textContent = message;
  el.classList.remove('hidden');
}
function formatTime(iso) {
  if (!iso) return '—';
  const d = new Date(iso.endsWith('Z') || iso.includes('T') ? iso : `${iso}Z`);
  return isNaN(d) ? iso : d.toLocaleString();
}
function escapeHtml(str) {
  return String(str).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
}
