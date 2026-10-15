// public/js/app.js
//
// Deliberately split into one small function per concern (auth flow, nav,
// and one load/render pair per dashboard view) rather than one big
// controller — if something's wrong with, say, the SMS log table, you
// only need to look at loadSmsLog()/renderSmsLog().

let viewPollTimer = null;
let activeDeviceId = null;
let confirmationResolver = null;
let confirmationReturnFocus = null;
const logPageSize = 10;
const smsLogState = { page: 1, total: 0, from: '', to: '' };
const accessLogState = { page: 1, total: 0, from: '', to: '', eventType: '' };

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
  wireActionConfirmation();
  wireOverview();
  wireUsers();
  wireModeAndGuest();
  wireSmsLogFilters();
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

function showWelcome(identifier) {
  const modal = document.getElementById('welcomeModal');
  document.getElementById('welcomeMessage').textContent = `You are signed in as ${identifier}. Your door lock dashboard is ready.`;
  modal.classList.remove('hidden');
  document.getElementById('welcomeContinueBtn').focus();
}

function hideWelcome() {
  document.getElementById('welcomeModal').classList.add('hidden');
}

function showLogoutConfirmation() {
  document.getElementById('logoutModal').classList.remove('hidden');
  document.getElementById('cancelLogoutBtn').focus();
}

function hideLogoutConfirmation() {
  document.getElementById('logoutModal').classList.add('hidden');
}

function wireActionConfirmation() {
  const modal = document.getElementById('actionConfirmModal');
  document.getElementById('cancelActionConfirmBtn').addEventListener('click', () => resolveConfirmation(false));
  document.getElementById('acceptActionConfirmBtn').addEventListener('click', () => resolveConfirmation(true));
  modal.addEventListener('click', (event) => {
    if (event.target === modal) resolveConfirmation(false);
  });
  document.addEventListener('keydown', (event) => {
    if (event.key === 'Escape' && !modal.classList.contains('hidden')) resolveConfirmation(false);
  });
}

function confirmAction(title, message, confirmLabel = 'Confirm') {
  if (confirmationResolver) resolveConfirmation(false);
  document.getElementById('actionConfirmTitle').textContent = title;
  document.getElementById('actionConfirmMessage').textContent = message;
  document.getElementById('acceptActionConfirmBtn').textContent = confirmLabel;
  confirmationReturnFocus = document.activeElement;
  document.getElementById('actionConfirmModal').classList.remove('hidden');
  document.getElementById('cancelActionConfirmBtn').focus();
  return new Promise((resolve) => { confirmationResolver = resolve; });
}

function resolveConfirmation(confirmed) {
  if (!confirmationResolver) return;
  document.getElementById('actionConfirmModal').classList.add('hidden');
  const resolve = confirmationResolver;
  confirmationResolver = null;
  if (confirmationReturnFocus && confirmationReturnFocus.isConnected) confirmationReturnFocus.focus();
  confirmationReturnFocus = null;
  resolve(confirmed);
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
      showWelcome(username);
    } catch (err) {
      showError('loginError', err.message);
    }
  });

  document.getElementById('forgotCredentialsBtn').addEventListener('click', () => {
    const button = document.getElementById('forgotCredentialsBtn');
    const recovery = document.getElementById('credentialRecovery');
    const expanded = button.getAttribute('aria-expanded') === 'true';
    button.setAttribute('aria-expanded', String(!expanded));
    recovery.classList.toggle('hidden', expanded);
  });

  document.getElementById('recoverUsernameForm').addEventListener('submit', async (e) => {
    e.preventDefault();
    const resultEl = document.getElementById('recoverUsernameResult');
    resultEl.textContent = '';
    try {
      const result = await apiFetch('/auth/recover-username', {
        method: 'POST',
        body: JSON.stringify({ phone: document.getElementById('recoverPhone').value.trim() }),
      });
      resultEl.textContent = `Username: ${result.username}`;
    } catch (err) {
      resultEl.textContent = err.message;
    }
  });

  document.getElementById('welcomeContinueBtn').addEventListener('click', hideWelcome);

  document.getElementById('logoutBtn').addEventListener('click', showLogoutConfirmation);
  document.getElementById('cancelLogoutBtn').addEventListener('click', hideLogoutConfirmation);
  document.getElementById('confirmLogoutBtn').addEventListener('click', () => {
    Auth.clearToken();
    clearInterval(viewPollTimer);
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
  document.addEventListener('click', (event) => {
    const retry = event.target.closest('[data-retry-view]');
    if (retry) switchView(retry.dataset.retryView);
  });
}

function switchView(name) {
  document.querySelectorAll('.nav-item[data-view]').forEach((btn) => {
    btn.classList.toggle('active', btn.dataset.view === name);
    if (btn.dataset.view === name) btn.setAttribute('aria-current', 'page');
    else btn.removeAttribute('aria-current');
  });
  document.querySelectorAll('.view').forEach((section) => {
    section.classList.toggle('hidden', section.id !== `view-${name}`);
  });

  clearInterval(viewPollTimer);

  // Load fresh data every time a view is opened.
  const refreshers = {
    overview: loadOverview,
    users: loadEmployees,
    mode: loadSingleDevice,
    sms: loadSmsLog,
    access: loadAccessLog,
  };
  const refresh = refreshers[name];
  if (refresh) {
    refresh();
    viewPollTimer = setInterval(refresh, 5000);
  }
  if (name === 'admins') loadAdmins();
}

// ============================================================
// Overview
// ============================================================

function wireOverview() {
  document.querySelectorAll('#view-overview button[data-mode]').forEach((btn) => {
    btn.addEventListener('click', () => {
      if (btn.dataset.mode === 'GUEST') {
        focusGuestSetup();
        return;
      }
      sendModeCommand(btn.dataset.mode, btn.dataset.mode === 'AUTHORIZED' ? selectedAuthorizedSlots() : {});
    });
  });
}

async function loadOverview() {
  try {
    const [devices, log] = await Promise.all([
      apiFetch('/devices'),
      apiFetch('/access-log?limit=5'),
    ]);
    activeDeviceId = devices[0]?.device_id || null;
    renderDeviceCards(devices);
    renderLogTail('overviewLogTail', log);
    renderSyncPill(devices);
    clearAppFeedback('overview');
  } catch (err) {
    console.error('Overview load failed:', err);
    const pill = document.getElementById('syncPill');
    pill.innerHTML = '<span class="pill-dot dot-offline"></span> sync unavailable';
    document.getElementById('deviceCards').innerHTML =
      '<div class="panel empty-state"><strong>Unable to load device status</strong><span>Check the connection and try again.</span></div>';
    setAppFeedback(`Unable to refresh overview: ${err.message}`, 'error', 'overview', true);
  }
}

function renderSyncPill(devices) {
  const pill = document.getElementById('syncPill');
  const anyOnline = devices.some((d) => d.connectivity === 'online');
  pill.innerHTML = anyOnline
    ? `<span class="pill-dot live dot-online"></span> synced`
    : `<span class="pill-dot dot-offline"></span> no device online`;
}

function lastCommandSummary(command) {
  if (!command) return 'No command';
  try {
    const payload = command.payload ? JSON.parse(command.payload) : {};
    const mode = payload.mode || payload.command_code || command.command_code || 'command';
    const actor = payload.requested_by || payload.issued_by || payload.actor_id || payload.admin_phone || payload.from_phone || command.requested_by || 'system';
    const status = command.status || 'pending';
    const reason = command.failure_reason ? `: ${command.failure_reason}` : '';
    return `${actor} · ${mode} · ${status}${reason}`;
  } catch (err) {
    const status = command.status || 'pending';
    return `${command.command_code || 'command'} · ${status}${command.failure_reason ? `: ${command.failure_reason}` : ''}`;
  }
}

function renderDeviceCards(devices) {
  const container = document.getElementById('deviceCards');
  if (devices.length === 0) {
    container.innerHTML = `<div class="panel text-muted">No devices have checked in yet.</div>`;
    return;
  }

  container.innerHTML = devices.map((d) => {
    const connectivity = (d.connectivity || 'unknown').toLowerCase();
    const commandStatus = d.command_status || '—';
    const statusLabel = d.status_label || 'Unknown';
    const lastCommandSummaryText = d.last_command ? lastCommandSummary(d.last_command) : 'No command';
    return `
      <div class="panel">
        <div class="topbar">
          <h2 style="margin:0">${escapeHtml(d.device_id)}</h2>
          <span class="pill">
            <span class="pill-dot ${connectivity === 'online' ? 'live dot-online' : 'dot-offline'}"></span>
            ${escapeHtml(connectivity)}
          </span>
        </div>
        <div class="stat-row"><span class="stat-label">Mode</span><span class="stat-value mode-${d.mode}">${d.mode}</span></div>
        <div class="stat-row"><span class="stat-label">Physical lock state</span><span class="stat-value">${escapeHtml(d.lock_state || 'UNKNOWN')}</span></div>
        <div class="stat-row"><span class="stat-label">Command status</span><span class="stat-value">${escapeHtml(commandStatus)}</span></div>
        <div class="stat-row"><span class="stat-label">Status</span><span class="stat-value">${escapeHtml(statusLabel)}</span></div>
        ${d.last_command ? `<div class="stat-row"><span class="stat-label">Last command</span><span class="stat-value">${escapeHtml(lastCommandSummaryText)}</span></div>` : ''}
        ${d.mode === 'GUEST' && d.guest_until ? `<div class="stat-row"><span class="stat-label">Guest window ends</span><span class="stat-value">${formatTime(d.guest_until)}</span></div>` : ''}
        <div class="stat-row"><span class="stat-label">Last seen</span><span class="stat-value">${formatTime(d.last_seen)}</span></div>
      </div>
    `;
  }).join('');
}

function renderLogTail(elementId, rows) {
  const el = document.getElementById(elementId);
  if (rows.length === 0) {
    el.innerHTML = `<div class="text-muted">No events logged yet.</div>`;
    return;
  }
  el.innerHTML = rows.map((r) => `
    <div class="log-line type-${String(r.event_type || 'unknown').replace(/[^a-z0-9_-]/gi, '')}">
      <span class="log-time">${formatTime(r.synced_at)}</span>
      <span class="log-type">${escapeHtml(String(r.event_type || 'unknown').replace('_', ' '))}</span>
      <span>${escapeHtml(logSummary(r))}</span>
    </div>
  `).join('');
}

function logSummary(r) {
  const actor = logActor(r);
  if (r.event_type === 'fingerprint') return `Employee ${r.employee_id || '?'} · ${r.detail || 'fingerprint access'} · ${actor}`;
  if (r.event_type === 'key_override') return `Manual key used · ${actor} · ${r.detail || ''}`;
  if (r.event_type === 'guest_access') return `Guest entry · ${actor} · ${r.detail || ''}`;
  if (r.event_type === 'dashboard_command') return `${actor} set mode ${r.mode || 'unknown'} · ${r.detail || ''}`;
  if (r.event_type === 'sms_command') return `SMS from ${r.from_phone || actor} · ${r.command_raw || r.reason || r.detail || ''}`;
  return `${actor} · ${r.detail || r.device_id}`;
}

function logActor(r) {
  const phone = r.admin_phone || r.actor_phone || r.from_phone;
  if (r.admin_name) return phone ? `${r.admin_name} (${phone})` : r.admin_name;
  return r.employee_id || r.actor_id || phone || r.device_id || 'system';
}

// ============================================================
// Users
// ============================================================

function wireUsers() {
}

async function loadEmployees() {
  setTableLoading('employeeTableBody', 6);
  try {
    const employees = await apiFetch('/employees');
    clearAppFeedback('users');
    renderEmployees(employees);
  } catch (err) {
    console.error('Employee load failed:', err);
    showTableLoadError('employeeTableBody', 6, err.message);
    setAppFeedback(`Unable to load authorized users: ${err.message}`, 'error', 'users', true);
  }
}

function renderEmployees(employees) {
  const body = document.getElementById('employeeTableBody');
  if (employees.length === 0) {
    setTableState(body, 6, 'No authorized users yet.', 'empty');
    return;
  }
  body.innerHTML = employees.map((emp) => {
    let slots = emp.fingerprint_slot ? [Number(emp.fingerprint_slot)] : [];
    try {
      const parsedSlots = JSON.parse(emp.fingerprint_slots || '[]');
      if (Array.isArray(parsedSlots) && parsedSlots.length > 0) slots = parsedSlots.map(Number);
    } catch (_) { /* fall back to the primary slot */ }
    const backedUpSlots = String(emp.template_backup_slots || '').split(',').filter(Boolean).map(Number);
    const backedUpCount = slots.filter((slot) => backedUpSlots.includes(slot)).length;
    const restoreErrors = Number(emp.template_restore_error_count || 0);
    const pendingSlots = slots.filter((slot) => !backedUpSlots.includes(slot));
    const backupStatus = slots.length === 0
      ? 'Not enrolled'
      : [
          pendingSlots.length > 0
            ? 'Backup pending (retrying)'
            : `${backedUpCount}/${slots.length} backed up`,
          restoreErrors > 0 ? 'restore issue' : '',
        ].filter(Boolean).join(' · ');
    return `
    <tr>
      <td><input type="checkbox" class="authorized-user" data-slots="${escapeHtml(emp.fingerprint_slots || JSON.stringify(emp.fingerprint_slot ? [Number(emp.fingerprint_slot)] : []))}" ${emp.status === 'active' ? 'checked' : ''} ${emp.fingerprint_slot ? '' : 'disabled'} aria-label="Allow ${escapeHtml(emp.name)}"></td>
      <td><input class="user-name user-editable admin-editable" value="${escapeHtml(emp.name)}" data-id="${escapeHtml(emp.id)}" aria-label="Name for ${escapeHtml(emp.name)}" readonly></td>
      <td><input class="user-role user-editable admin-editable" value="${escapeHtml(emp.role || 'AUTHORIZED')}" data-id="${escapeHtml(emp.id)}" aria-label="Role for ${escapeHtml(emp.name)}" readonly></td>
      <td><span class="badge ${emp.status === 'active' ? 'ok' : 'bad'}">${emp.status === 'inactive' ? 'Inactive' : 'Active'}</span></td>
      <td>${escapeHtml(backupStatus)}</td>
      <td class="admin-actions user-actions">
        <button class="btn icon-btn" type="button" data-action="toggle" data-id="${escapeHtml(emp.id)}" data-status="${emp.status}" title="${emp.status === 'active' ? 'Deactivate' : 'Reactivate'} ${escapeHtml(emp.name)}" aria-label="${emp.status === 'active' ? 'Deactivate' : 'Reactivate'} ${escapeHtml(emp.name)}">
          <svg aria-hidden="true" viewBox="0 0 24 24">${emp.status === 'active' ? '<circle cx="12" cy="12" r="10"/><path d="M8 12h8"/>' : '<circle cx="12" cy="12" r="10"/><path d="M12 8v8M8 12h8"/>'}</svg>
        </button>
        <button class="btn icon-btn" type="button" data-action="edit-user" title="Edit authorized user" aria-label="Edit ${escapeHtml(emp.name)}">
          <svg aria-hidden="true" viewBox="0 0 24 24"><path d="M12 20h9"/><path d="M16.5 3.5a2.1 2.1 0 0 1 3 3L8 18l-4 1 1-4Z"/></svg>
        </button>
        <button class="btn icon-btn" type="button" data-action="save-user" data-id="${escapeHtml(emp.id)}" title="Save authorized user" aria-label="Save ${escapeHtml(emp.name)}" hidden>
          <svg aria-hidden="true" viewBox="0 0 24 24"><path d="M19 21H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h11l5 5v11a2 2 0 0 1-2 2Z"/><path d="M17 21v-8H7v8"/><path d="M7 3v5h8"/></svg>
        </button>
        <button class="btn danger icon-btn" type="button" data-action="delete" data-id="${escapeHtml(emp.id)}" data-name="${escapeHtml(emp.name)}" title="Remove authorized user" aria-label="Remove ${escapeHtml(emp.name)}">
          <svg aria-hidden="true" viewBox="0 0 24 24"><path d="M3 6h18"/><path d="M8 6V4h8v2"/><path d="m19 6-1 14H6L5 6"/><path d="M10 11v5M14 11v5"/></svg>
        </button>
      </td>
    </tr>
  `;
  }).join('');

  body.querySelectorAll('button[data-action="edit-user"]').forEach((btn) => {
    btn.addEventListener('click', () => {
      const row = btn.closest('tr');
      const nameInput = row.querySelector('.user-name');
      row.querySelectorAll('.user-editable').forEach((input) => {
        input.readOnly = false;
        input.classList.add('is-editing');
      });
      btn.hidden = true;
      row.querySelector('[data-action="save-user"]').hidden = false;
      nameInput.focus();
      nameInput.select();
    });
  });

  body.querySelectorAll('button[data-action="toggle"]').forEach((btn) => {
    btn.addEventListener('click', async () => {
      const nextStatus = btn.dataset.status === 'active' ? 'inactive' : 'active';
      btn.disabled = true;
      setAppFeedback('Updating user status…', 'pending');
      try {
        await apiFetch(`/employees/${encodeURIComponent(btn.dataset.id)}`, {
          method: 'PATCH',
          body: JSON.stringify({ status: nextStatus }),
        });
        await loadEmployees();
        setAppFeedback('User status updated.', 'success');
      } catch (err) {
        setAppFeedback(`Unable to update user: ${err.message}`, 'error');
      } finally {
        btn.disabled = false;
      }
    });
  });

  body.querySelectorAll('button[data-action="delete"]').forEach((btn) => {
    btn.addEventListener('click', async () => {
      const name = btn.dataset.name;
      if (!await confirmAction('Remove authorized user?', `Remove ${name} from Authorized Users?`, 'Remove user')) return;
      btn.disabled = true;
      setAppFeedback(`Deleting ${name}…`, 'pending');
      try {
        await apiFetch(`/employees/${encodeURIComponent(btn.dataset.id)}`, { method: 'DELETE' });
        await loadEmployees();
        setAppFeedback(`${name} was removed from Authorized Users.`, 'success');
      } catch (err) {
        setAppFeedback(`Unable to delete ${name}: ${err.message}`, 'error');
      } finally {
        btn.disabled = false;
      }
    });
  });

  body.querySelectorAll('button[data-action="save-user"]').forEach((btn) => {
    btn.addEventListener('click', async () => {
      const row = btn.closest('tr');
      btn.disabled = true;
      setAppFeedback('Saving user details…', 'pending');
      try {
        await apiFetch(`/employees/${encodeURIComponent(btn.dataset.id)}`, {
          method: 'PATCH',
          body: JSON.stringify({
            name: row.querySelector('.user-name').value.trim(),
            role: row.querySelector('.user-role').value.trim(),
            status: row.querySelector('button[data-action="toggle"]').dataset.status,
          }),
        });
        await loadEmployees();
        setAppFeedback('User details saved.', 'success');
      } catch (err) {
        setAppFeedback(`Unable to save user details: ${err.message}`, 'error');
      } finally {
        btn.disabled = false;
      }
    });
  });
}

// ============================================================
// Mode & Guest
// ============================================================

function wireModeAndGuest() {
  document.querySelectorAll('#view-mode button[data-mode]').forEach((btn) => {
    btn.addEventListener('click', () => {
      if (btn.dataset.mode === 'GUEST') focusGuestSetup();
      else sendModeCommand(btn.dataset.mode, selectedAuthorizedSlots());
    });
  });

  const guestType = document.getElementById('guestType');
  const minutesField = document.getElementById('guestMinutesField');
  const scheduleField = document.getElementById('guestScheduleField');
  const updateGuestFields = () => {
    const scheduled = guestType.value === 'scheduled';
    minutesField.classList.toggle('hidden', scheduled);
    scheduleField.classList.toggle('hidden', !scheduled);
  };
  guestType.addEventListener('change', updateGuestFields);
  updateGuestFields();

  document.getElementById('guestForm').addEventListener('submit', (e) => {
    e.preventDefault();
    const scheduled = guestType.value === 'scheduled';
    const minutes = scheduled ? null : Number(document.getElementById('guestMinutes').value);
    let schedule = null;
    if (scheduled) {
      const startInput = document.getElementById('guestScheduleStart').value;
      const endInput = document.getElementById('guestScheduleEnd').value;
      if (!startInput || !endInput) {
        document.getElementById('commandFeedback').textContent = 'Choose both a start and end time.';
        return;
      }
      const start = new Date(startInput);
      const end = new Date(endInput);
      if (Number.isNaN(start.getTime()) || Number.isNaN(end.getTime()) || end <= start) {
        document.getElementById('commandFeedback').textContent = 'The end time must be after the start time.';
        return;
      }
      schedule = [{ start: start.toISOString(), end: end.toISOString() }];
    }
    sendModeCommand('GUEST', { minutes, schedule });
  });
}

function focusGuestSetup() {
  switchView('mode');
  document.getElementById('guestType').focus();
}

function selectedAuthorizedSlots() {
  return {
    allowed_slots: Array.from(document.querySelectorAll('.authorized-user:checked'))
      .flatMap((input) => { try { return JSON.parse(input.dataset.slots); } catch (_) { return []; } })
      .map(Number).filter((slot) => slot > 0),
  };
}

async function loadSingleDevice() {
  try {
    const devices = await apiFetch('/devices');
    activeDeviceId = devices[0]?.device_id || null;
    clearAppFeedback('mode');
  } catch (err) {
    console.error('Device list load failed:', err);
    setAppFeedback(`Unable to load device status: ${err.message}`, 'error', 'mode', true);
  }
}

async function sendModeCommand(mode, extra = {}) {
  const overviewVisible = !document.getElementById('view-overview').classList.contains('hidden');
  const feedback = document.getElementById(overviewVisible ? 'overviewCommandFeedback' : 'commandFeedback');
  if (!activeDeviceId) await loadSingleDevice();
  if (mode === 'AUTHORIZED' && !document.querySelector('.authorized-user')) {
    try {
      const employees = await apiFetch('/employees');
      extra = { allowed_slots: employees.filter((employee) => employee.status === 'active' && employee.fingerprint_slot)
        .map((employee) => Number(employee.fingerprint_slot)) };
    } catch (err) {
      feedback.textContent = `Unable to load authorized users: ${err.message}`;
      return;
    }
  }
  const deviceId = activeDeviceId;
  if (!deviceId) { feedback.textContent = 'No device selected.'; return; }
  feedback.className = 'feedback helptext pending';
  feedback.textContent = `Sending ${mode} command…`;
  const commandButtons = document.querySelectorAll('button[data-mode]');
  commandButtons.forEach((button) => { button.disabled = true; });

  try {
    const result = await apiFetch(`/devices/${encodeURIComponent(deviceId)}/mode`, {
      method: 'POST',
      body: JSON.stringify({ mode, ...extra }),
    });
    feedback.textContent = `Pending device confirmation: ${mode} (command ${result.command_id})`;
    pollCommandConfirmation(deviceId, result.command_id, feedback, mode);
  } catch (err) {
    commandButtons.forEach((button) => { button.disabled = false; });
    feedback.className = 'feedback helptext error-text';
    feedback.textContent = `Error: ${err.message}`;
  }

  function pollCommandConfirmation(deviceId, commandId, feedback, mode) {
    let tries = 0;
    const timer = setInterval(async () => {
      if (++tries > 30) {
        clearInterval(timer);
        commandButtons.forEach((button) => { button.disabled = false; });
        feedback.className = 'feedback helptext error-text';
        feedback.textContent = `Command timed out and was dropped: ${mode}. The device did not confirm within the allowed window.`;
        try {
          await apiFetch(`/devices/${encodeURIComponent(deviceId)}/commands/${encodeURIComponent(commandId)}`);
          loadOverview();
        } catch (_) {
          // Best-effort refresh; the backend timeout cleanup is authoritative.
        }
        return;
      }
      try {
        const state = await apiFetch(`/devices/${encodeURIComponent(deviceId)}/commands/${encodeURIComponent(commandId)}`);
        if (state.status === 'confirmed') {
          clearInterval(timer);
          commandButtons.forEach((button) => { button.disabled = false; });
          feedback.className = 'feedback helptext success';
          feedback.textContent = `Confirmed by device: ${mode}. Physical state is updated from the next status report.`;
          loadOverview();
        } else if (state.status === 'failed') {
          clearInterval(timer);
          commandButtons.forEach((button) => { button.disabled = false; });
          feedback.className = 'feedback helptext error-text';
          feedback.textContent = `Device command failed: ${state.failure_reason || 'unknown reason'}.`;
          loadOverview();
        }
      } catch (_) { /* retain pending state while the device is unavailable */ }
    }, 1500);
  }
}

// ============================================================
// SMS Log
// ============================================================

async function loadSmsLog() {
  setTableLoading('smsTableBody', 5);
  try {
    const query = buildLogQuery(smsLogState);
    const result = await apiFetch(`/sms-log?${query}`);
    clearAppFeedback('sms');
    smsLogState.total = result.total;
    const rows = result.rows;
    document.getElementById('smsTableBody').innerHTML = rows.map((r) => `
      <tr>
        <td class="mono">${formatTime(r.synced_at)}</td>
        <td class="mono">${escapeHtml(logActor(r))}</td>
        <td class="mono">${escapeHtml(r.command_raw)}</td>
        <td><span class="badge ${r.accepted ? 'ok' : 'bad'}">${r.accepted ? 'accepted' : 'rejected'}</span> ${r.reason ? `<span class="text-muted">${escapeHtml(r.reason)}</span>` : ''}</td>
        <td class="mono">${escapeHtml(r.device_id)}</td>
      </tr>
    `).join('') || `<tr><td colspan="5" class="text-muted">No SMS commands match these filters.</td></tr>`;
    updateLogPagination('sms', smsLogState);
  } catch (err) {
    console.error('SMS log load failed:', err);
    showTableLoadError('smsTableBody', 5, err.message);
    setAppFeedback(`Unable to load SMS history: ${err.message}`, 'error', 'sms', true);
  }
}

// ============================================================
// Access Log
// ============================================================

function wireAccessLogFilter() {
  document.getElementById('accessLogFilters').addEventListener('submit', (event) => {
    event.preventDefault();
    if (!applyDateFilters(accessLogState, 'accessFrom', 'accessTo')) return;
    accessLogState.eventType = document.getElementById('accessTypeFilter').value;
    accessLogState.page = 1;
    loadAccessLog();
  });
  document.getElementById('clearAccessFilters').addEventListener('click', () => {
    document.getElementById('accessLogFilters').reset();
    accessLogState.from = '';
    accessLogState.to = '';
    accessLogState.eventType = '';
    accessLogState.page = 1;
    clearAppFeedback('access');
    loadAccessLog();
  });
  document.getElementById('accessPreviousPage').addEventListener('click', () => changeLogPage(accessLogState, -1, loadAccessLog));
  document.getElementById('accessNextPage').addEventListener('click', () => changeLogPage(accessLogState, 1, loadAccessLog));
}

async function loadAccessLog() {
  setTableLoading('accessTableBody', 6);
  try {
    const query = buildLogQuery(accessLogState);
    const result = await apiFetch(`/access-log?${query}`);
    clearAppFeedback('access');
    accessLogState.total = result.total;
    const rows = result.rows;
    document.getElementById('accessTableBody').innerHTML = rows.map((r) => `
      <tr>
        <td class="mono">${formatTime(r.synced_at)}</td>
        <td>${escapeHtml(String(r.event_type || 'unknown').replace('_', ' '))}</td>
        <td class="mono">${escapeHtml(accessLogActor(r))}</td>
        <td>${escapeHtml(r.mode || '—')}</td>
        <td class="text-muted ${accessLogDetailClass(r.detail)}">${escapeHtml(accessLogDetail(r))}</td>
        <td class="mono">${escapeHtml(r.device_id)}</td>
      </tr>
    `).join('') || `<tr><td colspan="6" class="text-muted">No events match these filters.</td></tr>`;
    updateLogPagination('access', accessLogState);
  } catch (err) {
    console.error('Access log load failed:', err);
    showTableLoadError('accessTableBody', 6, err.message);
    setAppFeedback(`Unable to load access history: ${err.message}`, 'error', 'access', true);
  }
}

function wireSmsLogFilters() {
  document.getElementById('smsLogFilters').addEventListener('submit', (event) => {
    event.preventDefault();
    if (!applyDateFilters(smsLogState, 'smsFrom', 'smsTo')) return;
    smsLogState.page = 1;
    loadSmsLog();
  });
  document.getElementById('clearSmsFilters').addEventListener('click', () => {
    document.getElementById('smsLogFilters').reset();
    smsLogState.from = '';
    smsLogState.to = '';
    smsLogState.page = 1;
    clearAppFeedback('sms');
    loadSmsLog();
  });
  document.getElementById('smsPreviousPage').addEventListener('click', () => changeLogPage(smsLogState, -1, loadSmsLog));
  document.getElementById('smsNextPage').addEventListener('click', () => changeLogPage(smsLogState, 1, loadSmsLog));
}

function applyDateFilters(state, fromId, toId) {
  const from = document.getElementById(fromId).value;
  const to = document.getElementById(toId).value;
  const view = state === smsLogState ? 'sms' : 'access';
  if (from && to && from > to) {
    setAppFeedback('The start time must be before the end time.', 'error', null, true, view);
    return false;
  }
  state.from = toSqlDateTime(from);
  state.to = toSqlDateTime(to);
  clearAppFeedback(view);
  return true;
}

function toSqlDateTime(value) {
  if (!value) return '';
  return new Date(value).toISOString().slice(0, 19).replace('T', ' ');
}

function buildLogQuery(state) {
  const params = new URLSearchParams({
    paged: '1',
    limit: String(logPageSize),
    offset: String((state.page - 1) * logPageSize),
  });
  if (state.from) params.set('from', state.from);
  if (state.to) params.set('to', state.to);
  if (state.eventType) params.set('event_type', state.eventType);
  return params.toString();
}

function updateLogPagination(prefix, state) {
  const totalPages = Math.ceil(state.total / logPageSize);
  const pageStatus = document.getElementById(`${prefix}PageStatus`);
  pageStatus.textContent = state.total === 0
    ? '0 results'
    : `Page ${state.page} of ${totalPages} · ${state.total} results`;
  document.getElementById(`${prefix}PreviousPage`).disabled = state.page <= 1;
  document.getElementById(`${prefix}NextPage`).disabled = state.page >= totalPages;
}

function changeLogPage(state, direction, loadPage) {
  const totalPages = Math.ceil(state.total / logPageSize);
  const nextPage = state.page + direction;
  if (nextPage < 1 || nextPage > totalPages) return;
  state.page = nextPage;
  loadPage();
}

function accessLogActor(row) {
  if (row.event_type === 'fingerprint' && /^access denied\b/i.test(String(row.detail || ''))) {
    return 'Access Denied';
  }
  return row.actor_name || logActor(row);
}

function accessLogDetail(row) {
  if (row.event_type !== 'fingerprint') return row.detail || '—';
  const detail = String(row.detail || '');
  if (/fingerprint could not be verified/i.test(detail)) return 'Fingerprint cannot be verified';
  if (/fingerprint not registered|fingerprint is not authorized/i.test(detail)) return 'UNAUTHORIZED ACCESS';
  return detail || '—';
}

function accessLogDetailClass(detail) {
  const value = String(detail || '').trim();
  if (/^access granted\b/i.test(value)) return 'access-result-granted';
  if (/^(access denied|rejected)\b/i.test(value)) return 'access-result-denied';
  return '';
}

// ============================================================
// Admins
// ============================================================

function wireAdmins() {
  const addAdminPanel = document.getElementById('addAdminPanel');
  const addAdminToggle = document.getElementById('toggleAddAdminBtn');
  const closeAddAdminForm = () => {
    addAdminPanel.classList.add('hidden');
    addAdminToggle.setAttribute('aria-expanded', 'false');
  };
  addAdminToggle.addEventListener('click', () => {
    const open = addAdminPanel.classList.toggle('hidden') === false;
    addAdminToggle.setAttribute('aria-expanded', String(open));
    if (open) document.getElementById('adminPhone').focus();
  });
  document.getElementById('cancelAddAdminBtn').addEventListener('click', () => {
    closeAddAdminForm();
    addAdminToggle.focus();
  });

  document.getElementById('addAdminForm').addEventListener('submit', async (e) => {
    e.preventDefault();
    const phone = document.getElementById('adminPhone').value.trim();
    const name = document.getElementById('adminName').value.trim();
    const username = document.getElementById('adminUsername').value.trim();
    const password = document.getElementById('adminPassword').value;

    const submitButton = e.target.querySelector('button[type="submit"]');
    submitButton.disabled = true;
    setAppFeedback('Adding admin account…', 'pending');
    try {
      await apiFetch('/admins', { method: 'POST', body: JSON.stringify({ phone, name, username, password }) });
      e.target.reset();
      closeAddAdminForm();
      await loadAdmins();
      setAppFeedback('Admin account added.', 'success');
    } catch (err) {
      setAppFeedback(`Unable to add admin: ${err.message}`, 'error');
    } finally {
      submitButton.disabled = false;
    }
  });
}

async function loadAdmins() {
  setTableLoading('adminTableBody', 6);
  try {
    const admins = await apiFetch('/admins');
    clearAppFeedback('admins');
    if (admins.length === 0) {
      setTableState(document.getElementById('adminTableBody'), 6, 'No admin accounts found.', 'empty');
      return;
    }
    document.getElementById('adminTableBody').innerHTML = admins.map((a) => {
      const enrollmentStatus = a.fingerprint_status || 'not_enrolled';
      const fingerprintStatus = enrollmentStatus === 'not_enrolled'
        ? 'UNENROLLED'
        : enrollmentStatus.replace(/_/g, ' ').toUpperCase();
      const fingerprintBadgeClass = {
        enrolled: 'ok',
        pending: 'pending',
        failed: 'bad',
      }[enrollmentStatus] || 'neutral';
      const reconcileButton = enrollmentStatus === 'failed'
        ? `<button class="btn icon-btn" type="button" data-action="reconcile-admin" data-phone="${escapeHtml(a.phone)}" data-name="${escapeHtml(a.name || 'admin')}" title="Reconcile failed fingerprint enrollment" aria-label="Reconcile failed fingerprint enrollment for ${escapeHtml(a.name || a.username || 'admin')}">
            <svg aria-hidden="true" viewBox="0 0 24 24"><path d="M20 7v5h-5"/><path d="M20 12a8 8 0 1 0 2 5"/></svg>
          </button>`
        : '';
      return `
      <tr>
        <td><input class="admin-phone admin-editable" data-admin-field="phone" value="${escapeHtml(a.phone)}" aria-label="Phone for ${escapeHtml(a.name || a.username || 'admin')}" readonly></td>
        <td><input class="admin-name admin-editable" data-admin-field="name" value="${escapeHtml(a.name || '')}" aria-label="Name for ${escapeHtml(a.name || a.username || 'admin')}" readonly></td>
        <td><input class="admin-username admin-editable mono" data-admin-field="username" value="${escapeHtml(a.username || '')}" aria-label="Username for ${escapeHtml(a.name || a.username || 'admin')}" readonly></td>
        <td>${escapeHtml(a.added_by_name || 'System')}</td>
        <td><span class="badge ${fingerprintBadgeClass}">${escapeHtml(fingerprintStatus)}</span></td>
        <td class="admin-actions">
          ${reconcileButton}
          <button class="btn icon-btn" type="button" data-action="edit-admin" title="Modify admin details" aria-label="Modify admin details for ${escapeHtml(a.name || a.username || 'admin')}">
            <svg aria-hidden="true" viewBox="0 0 24 24"><path d="M12 20h9"/><path d="M16.5 3.5a2.1 2.1 0 0 1 3 3L8 18l-4 1 1-4Z"/></svg>
          </button>
          <button class="btn icon-btn" type="button" data-action="save-admin" data-phone="${escapeHtml(a.phone)}" title="Save admin details" aria-label="Save admin details for ${escapeHtml(a.name || a.username || 'admin')}" hidden>
            <svg aria-hidden="true" viewBox="0 0 24 24"><path d="M19 21H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h11l5 5v11a2 2 0 0 1-2 2Z"/><path d="M17 21v-8H7v8"/><path d="M7 3v5h8"/></svg>
          </button>
          <button class="btn danger icon-btn" type="button" data-action="remove" data-phone="${escapeHtml(a.phone)}" title="Delete admin" aria-label="Delete admin ${escapeHtml(a.name || a.username || 'admin')}">
            <svg aria-hidden="true" viewBox="0 0 24 24"><path d="M3 6h18"/><path d="M8 6V4h8v2"/><path d="m19 6-1 14H6L5 6"/><path d="M10 11v5M14 11v5"/></svg>
          </button>
        </td>
      </tr>
    `;
    }).join('');

    document.querySelectorAll('#adminTableBody button[data-action="edit-admin"]').forEach((btn) => {
      btn.addEventListener('click', () => {
        const row = btn.closest('tr');
        const phoneInput = row.querySelector('[data-admin-field="phone"]');
        row.querySelectorAll('.admin-editable').forEach((input) => {
          input.readOnly = false;
          input.classList.add('is-editing');
        });
        btn.hidden = true;
        row.querySelector('[data-action="save-admin"]').hidden = false;
        phoneInput.focus();
        phoneInput.select();
      });
    });

    document.querySelectorAll('#adminTableBody button[data-action="save-admin"]').forEach((btn) => {
      btn.addEventListener('click', async () => {
        const row = btn.closest('tr');
        const currentPhone = btn.dataset.phone;
        const phone = row.querySelector('[data-admin-field="phone"]').value.trim();
        const name = row.querySelector('[data-admin-field="name"]').value.trim();
        const username = row.querySelector('[data-admin-field="username"]').value.trim();
        btn.disabled = true;
        setAppFeedback('Saving admin details…', 'pending');
        try {
          const result = await apiFetch(`/admins/${encodeURIComponent(currentPhone)}`, {
            method: 'PATCH',
            body: JSON.stringify({ phone, name, username }),
          });
          if (result.token) Auth.setToken(result.token);
          await loadAdmins();
          setAppFeedback('Admin details saved.', 'success');
        } catch (err) {
          setAppFeedback(`Unable to save admin details: ${err.message}`, 'error');
        } finally {
          btn.disabled = false;
        }
      });
    });

    document.querySelectorAll('#adminTableBody button[data-action="reconcile-admin"]').forEach((btn) => {
      btn.addEventListener('click', async () => {
        if (!await confirmAction('Reconcile admin fingerprint?', `Remove device fingerprints associated with ${btn.dataset.name}? Enrollment must then be retried by SMS from the registered phone.`, 'Reconcile')) return;
        btn.disabled = true;
        setAppFeedback(`Reconciling fingerprints for ${btn.dataset.name}…`, 'pending');
        try {
          const result = await apiFetch(`/admins/${encodeURIComponent(btn.dataset.phone)}/fingerprint-reconcile`, { method: 'POST' });
          btn.title = 'Reconciling fingerprints on device';
          await waitForAdminFingerprintReconciliation(result.command_id, result.device_id, btn.dataset.name);
        } catch (err) {
          setAppFeedback(`Unable to reconcile fingerprints: ${err.message}`, 'error');
          await loadAdmins();
        } finally {
          btn.disabled = false;
        }
      });
    });

    document.querySelectorAll('#adminTableBody button[data-action="remove"]').forEach((btn) => {
      btn.addEventListener('click', async () => {
        if (!await confirmAction('Remove admin account?', `Remove admin ${btn.dataset.phone}?`, 'Remove admin')) return;
        btn.disabled = true;
        setAppFeedback(`Removing admin ${btn.dataset.phone}…`, 'pending');
        try {
          const result = await apiFetch(`/admins/${encodeURIComponent(btn.dataset.phone)}`, { method: 'DELETE' });
          if (result && result.status === 'pending' && result.command_id && result.device_id) {
            btn.disabled = true;
            btn.textContent = 'Removing…';
            await waitForAdminFingerprintDeletion(result.command_id, result.device_id);
          } else {
            await loadAdmins();
            setAppFeedback('Admin account removed.', 'success');
          }
        } catch (err) {
          setAppFeedback(`Unable to remove admin: ${err.message}`, 'error');
        } finally {
          btn.disabled = false;
        }
      });
    });
  } catch (err) {
    console.error('Admin list load failed:', err);
    showTableLoadError('adminTableBody', 6, err.message);
    setAppFeedback(`Unable to load admin accounts: ${err.message}`, 'error', 'admins', true);
  }
}

async function waitForAdminFingerprintDeletion(commandId, deviceId) {
  const deadline = Date.now() + 50000;
  while (Date.now() < deadline) {
    await new Promise((resolve) => window.setTimeout(resolve, 1500));
    try {
      const state = await apiFetch(`/devices/${encodeURIComponent(deviceId)}/commands/${encodeURIComponent(commandId)}`);
      if (state.status === 'confirmed') {
        setAppFeedback('Admin fingerprint removal confirmed.', 'success');
        await loadAdmins();
        return;
      }
      if (['rejected', 'failed', 'timed_out'].includes(state.status)) {
        setAppFeedback(`Admin removal failed: ${state.failure_reason || state.status}`, 'error');
        await loadAdmins();
        return;
      }
    } catch (err) {
      setAppFeedback(`Admin removal status unavailable: ${err.message}`, 'error');
      await loadAdmins();
      return;
    }
  }
  setAppFeedback('Admin fingerprint deletion is still pending. The admin remains listed until the device confirms removal.', 'pending');
  await loadAdmins();
}

async function waitForAdminFingerprintReconciliation(commandId, deviceId, adminName) {
  const deadline = Date.now() + 50000;
  while (Date.now() < deadline) {
    await new Promise((resolve) => window.setTimeout(resolve, 1500));
    try {
      const state = await apiFetch(`/devices/${encodeURIComponent(deviceId)}/commands/${encodeURIComponent(commandId)}`);
      if (state.status === 'confirmed') {
        setAppFeedback(`Device cleanup confirmed. Retry enrollment by sending "ENROLL ${adminName} ADMIN" from the registered phone.`, 'success');
        await loadAdmins();
        return;
      }
      if (['rejected', 'failed', 'timed_out'].includes(state.status)) {
        setAppFeedback(`Fingerprint reconciliation failed: ${state.failure_reason || state.status}`, 'error');
        await loadAdmins();
        return;
      }
    } catch (err) {
      setAppFeedback(`Fingerprint reconciliation status unavailable: ${err.message}`, 'error');
      await loadAdmins();
      return;
    }
  }
  setAppFeedback('Fingerprint reconciliation is still pending. Wait for the device result before retrying.', 'pending');
  await loadAdmins();
}

// ============================================================
// Small shared helpers
// ============================================================

function hide(id) { document.getElementById(id).classList.add('hidden'); }
function setAppFeedback(message, type = 'error', retryView = null, clearOnLoad = false, ownerView = null) {
  const feedback = document.getElementById('appFeedback');
  const retry = document.getElementById('appFeedbackRetry');
  feedback.className = `app-feedback ${type}`;
  document.getElementById('appFeedbackMessage').textContent = message;
  retry.hidden = !retryView;
  if (retryView || ownerView) {
    const view = retryView || ownerView;
    feedback.dataset.view = view;
    if (retryView) retry.dataset.retryView = retryView;
    else delete retry.dataset.retryView;
  } else {
    delete retry.dataset.retryView;
    delete feedback.dataset.view;
  }
  if (clearOnLoad) feedback.dataset.clearOnLoad = 'true';
  else delete feedback.dataset.clearOnLoad;
}
function clearAppFeedback(view) {
  const feedback = document.getElementById('appFeedback');
  if (feedback.dataset.clearOnLoad === 'true' && (!feedback.dataset.view || feedback.dataset.view === view)) {
    feedback.classList.add('hidden');
  }
}
function setTableState(body, colspan, message, state, retryView = null) {
  const retry = retryView
    ? ` <button class="btn" type="button" data-retry-view="${escapeHtml(retryView)}">Retry</button>`
    : '';
  body.innerHTML = `<tr data-table-state="${state}"><td colspan="${colspan}" class="table-state ${state === 'error' ? 'error-text' : 'text-muted'}">${escapeHtml(message)}${retry}</td></tr>`;
}
function setTableLoading(bodyId, colspan) {
  const body = document.getElementById(bodyId);
  if (body.children.length === 0) setTableState(body, colspan, 'Loading…', 'loading');
}
function showTableLoadError(bodyId, colspan, message) {
  const body = document.getElementById(bodyId);
  if (!body.querySelector('tr:not([data-table-state])')) {
    setTableState(body, colspan, `Unable to load data: ${message}`, 'error');
  }
}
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
