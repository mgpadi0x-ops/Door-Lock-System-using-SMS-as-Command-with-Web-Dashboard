// js/api.js
//
// Small fetch wrapper shared by every view in app.js. Keeping token
// storage and the auth header in one place means a 401 anywhere in the
// app gets handled the same way (bounce back to the login screen).
//
// PHP/XAMPP port note: the only change from the original is API_BASE
// below. The original hardcoded `/api${path}`, which only works if the
// project is served from the web server's document root. XAMPP setups
// commonly drop projects into a *subfolder* of htdocs instead (e.g.
// http://localhost/door-lock-dashboard/), so API_BASE is derived from the
// current page's own URL instead — this way the same code works whether
// you put this folder directly in htdocs or in a subfolder of it.

const TOKEN_KEY = 'doorlock_token';

const API_BASE = (() => {
  const dir = window.location.pathname.replace(/[^/]*$/, ''); // drop filename, keep trailing slash
  return dir.replace(/\/$/, '') + '/api';
})();

const Auth = {
  getToken: () => localStorage.getItem(TOKEN_KEY),
  setToken: (token) => localStorage.setItem(TOKEN_KEY, token),
  clearToken: () => localStorage.removeItem(TOKEN_KEY),
  isLoggedIn: () => Boolean(localStorage.getItem(TOKEN_KEY)),
};

/**
 * Authenticated JSON fetch. Throws an Error with a readable message on
 * any non-2xx response so callers can just try/catch and show it.
 */
async function apiFetch(path, options = {}) {
  const headers = { 'Content-Type': 'application/json', ...(options.headers || {}) };
  const token = Auth.getToken();
  if (token) headers.Authorization = `Bearer ${token}`;

  const res = await fetch(`${API_BASE}${path}`, { ...options, headers });

  if (res.status === 401 && path !== '/auth/login') {
    Auth.clearToken();
    window.location.reload(); // bounce to login screen
    throw new Error('Session expired');
  }

  const body = res.status === 204 ? null : await res.json().catch(() => null);

  if (!res.ok) {
    const error = new Error((body && body.error) || `Request failed (${res.status})`);
    if (body && body.code) error.code = body.code;
    throw error;
  }

  return body;
}
