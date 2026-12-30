import { api } from './api.js';
import { el, statusWriter } from './dom.js';
import { t } from './i18n.js';

const COLS = 80;
const ROWS = 24;
const POLL_MS = 70;

function bytesToBase64(bytes) {
  let bin = '';
  for (let i = 0; i < bytes.length; i++) bin += String.fromCharCode(bytes[i]);
  return btoa(bin);
}

function base64ToBytes(b64) {
  const bin = atob(b64);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
  return out;
}

class MiniTerminal {
  constructor() {
    this.rows = ROWS;
    this.cols = COLS;
    this.grid = Array.from({ length: this.rows }, () => Array(this.cols).fill(' '));
    this.row = 0;
    this.col = 0;
    this.state = 'normal';
    this.csi = '';
  }

  blankRow() {
    return Array(this.cols).fill(' ');
  }

  resize(cols, rows) {
    const next = Array.from({ length: rows }, () => Array(cols).fill(' '));
    for (let r = 0; r < Math.min(rows, this.rows); r++) {
      for (let c = 0; c < Math.min(cols, this.cols); c++) next[r][c] = this.grid[r][c] || ' ';
    }
    this.cols = cols;
    this.rows = rows;
    this.grid = next;
    this.row = Math.min(this.row, rows - 1);
    this.col = Math.min(this.col, cols - 1);
  }

  lineFeed() {
    if (this.row < this.rows - 1) {
      this.row++;
      return;
    }
    this.grid.shift();
    this.grid.push(this.blankRow());
  }

  clearAll() {
    this.grid = Array.from({ length: this.rows }, () => this.blankRow());
    this.row = 0;
    this.col = 0;
  }

  eraseLine(mode, row) {
    const line = this.grid[row];
    if (mode === 2) {
      line.fill(' ');
    } else if (mode === 1) {
      for (let i = 0; i <= this.col && i < this.cols; i++) line[i] = ' ';
    } else {
      for (let i = this.col; i < this.cols; i++) line[i] = ' ';
    }
  }

  applyCsi(raw, final) {
    if (raw.startsWith('?') || raw.startsWith('>') || raw.startsWith('!')) return;
    const p = raw.replace(/^[?><!]/, '').split(';').map((s) => {
      const n = parseInt(s, 10);
      return Number.isFinite(n) ? n : 0;
    });
    const n = (idx, def) => (p[idx] > 0 ? p[idx] : def);
    switch (final) {
      case 'm':
      case 'h':
      case 'l':
      case 'r':
      case 'n':
      case 'c':
      case 't':
        break;
      case 'J': {
        const mode = p[0] || 0;
        if (mode === 2 || mode === 3) {
          this.clearAll();
        } else if (mode === 0) {
          for (let r = this.row; r < this.rows; r++) {
            const line = this.grid[r];
            const start = r === this.row ? this.col : 0;
            for (let c = start; c < this.cols; c++) line[c] = ' ';
          }
        } else if (mode === 1) {
          for (let r = 0; r <= this.row; r++) {
            const line = this.grid[r];
            const end = r === this.row ? this.col : this.cols - 1;
            for (let c = 0; c <= end; c++) line[c] = ' ';
          }
        }
        break;
      }
      case 'K':
        this.eraseLine(p[0] || 0, this.row);
        break;
      case 'H':
      case 'f':
        this.row = Math.min(this.rows - 1, Math.max(0, n(0, 1) - 1));
        this.col = Math.min(this.cols - 1, Math.max(0, n(1, 1) - 1));
        break;
      case 'A':
        this.row = Math.max(0, this.row - n(0, 1));
        break;
      case 'B':
        this.row = Math.min(this.rows - 1, this.row + n(0, 1));
        break;
      case 'C':
        this.col = Math.min(this.cols - 1, this.col + n(0, 1));
        break;
      case 'D':
        this.col = Math.max(0, this.col - n(0, 1));
        break;
      case 'G':
        this.col = Math.min(this.cols - 1, Math.max(0, n(0, 1) - 1));
        break;
      case 'd':
        this.row = Math.min(this.rows - 1, Math.max(0, n(0, 1) - 1));
        break;
      case 'P': {
        const count = n(0, 1);
        const line = this.grid[this.row];
        line.splice(this.col, count);
        while (line.length < this.cols) line.push(' ');
        break;
      }
      case '@': {
        const count = n(0, 1);
        const line = this.grid[this.row];
        for (let i = 0; i < count; i++) line.splice(this.col, 0, ' ');
        line.length = this.cols;
        break;
      }
      case 'X': {
        const count = n(0, 1);
        const line = this.grid[this.row];
        for (let i = this.col; i < this.cols && i < this.col + count; i++) line[i] = ' ';
        break;
      }
      case 'L':
      case 'M': {
        const count = n(0, 1);
        if (final === 'L') {
          for (let i = 0; i < count; i++) {
            this.grid.splice(this.row, 0, this.blankRow());
            this.grid.pop();
          }
        } else {
          for (let i = 0; i < count; i++) {
            this.grid.splice(this.row, 1);
            this.grid.push(this.blankRow());
          }
        }
        break;
      }
      default:
        break;
    }
  }

  feed(text) {
    for (const ch of text) {
      const code = ch.codePointAt(0);
      if (this.state === 'normal') {
        if (ch === '\x1b') {
          this.state = 'esc';
        } else if (ch === '\r') {
          this.col = 0;
        } else if (ch === '\n') {
          this.lineFeed();
        } else if (ch === '\b') {
          this.col = Math.max(0, this.col - 1);
        } else if (ch === '\t') {
          this.col = Math.min(this.cols - 1, (Math.floor(this.col / 8) + 1) * 8);
        } else if (code < 0x20 || code === 0x7f) {
          // ignore other control characters
        } else {
          const width = code >= 0x1100 && (
            (code >= 0x1100 && code <= 0x115f) || (code >= 0x2e80 && code <= 0xa4cf) ||
            (code >= 0xac00 && code <= 0xd7a3) || (code >= 0xf900 && code <= 0xfaff) ||
            (code >= 0xfe30 && code <= 0xfe4f) || (code >= 0xff00 && code <= 0xff60) ||
            (code >= 0xffe0 && code <= 0xffe6)
          ) ? 2 : 1;
          if (this.col + width > this.cols) {
            this.col = 0;
            this.lineFeed();
          }
          this.grid[this.row][this.col] = ch;
          if (width === 2 && this.col + 1 < this.cols) this.grid[this.row][this.col + 1] = '';
          this.col += width;
          if (this.col >= this.cols) {
            this.col = 0;
            this.lineFeed();
          }
        }
      } else if (this.state === 'esc') {
        if (ch === '[') {
          this.state = 'csi';
          this.csi = '';
        } else if (ch === ']' || ch === 'P' || ch === '^' || ch === '_') {
          this.state = 'osc';
        } else if (ch === '(' || ch === ')' || ch === '*') {
          this.state = 'charset';
        } else {
          this.state = 'normal';
        }
      } else if (this.state === 'charset') {
        this.state = 'normal';
      } else if (this.state === 'osc') {
        if (ch === '\x07') {
          this.state = 'normal';
        } else if (ch === '\x1b') {
          this.state = 'oscEsc';
        }
      } else if (this.state === 'oscEsc') {
        this.state = ch === '\\' ? 'normal' : 'osc';
      } else if (this.state === 'csi') {
        if (code >= 0x40 && code <= 0x7e) {
          this.applyCsi(this.csi, ch);
          this.state = 'normal';
          this.csi = '';
        } else if (this.csi.length < 64) {
          this.csi += ch;
        }
      }
    }
  }

  render() {
    return this.grid.map((row) => row.join('').replace(/\s+$/, '')).join('\n');
  }
}

export function renderTerminalPanel({ content, startCommand = '' }) {
  let disposed = false;
  let sessionId = '';
  let offset = 0;
  let startTimer = null;
  let resizeTimer = null;
  let inputChain = Promise.resolve();
  const abort = new AbortController();
  const decoder = new TextDecoder('utf-8');
  const term = new MiniTerminal();

  const root = el('div', null, 'term');
  const status = el('div', t('terminal.starting'), 'termStatus');
  const screen = el('pre', '', 'termScreen');
  screen.tabIndex = 0;
  const cmd = el('input', null, 'termCmd');
  cmd.type = 'text';
  cmd.placeholder = t('terminal.placeholder');
  cmd.autocomplete = 'off';
  cmd.spellcheck = false;
  cmd.setAttribute('aria-label', t('terminal.placeholder'));
  root.append(status, screen, cmd);
  content.append(root);

  const setStatus = statusWriter(status);

  function renderScreen() {
    screen.textContent = term.render();
    screen.scrollTop = screen.scrollHeight;
  }

  function computeSize() {
    const width = screen.clientWidth || 640;
    const height = screen.clientHeight || 220;
    const cols = Math.max(20, Math.min(200, Math.floor((width - 16) / 7.2)));
    const rows = Math.max(5, Math.min(80, Math.floor((height - 16) / 16.2)));
    return { cols, rows };
  }

  async function syncSize() {
    if (!sessionId || disposed) return;
    const { cols, rows } = computeSize();
    if (cols === term.cols && rows === term.rows) return;
    term.resize(cols, rows);
    renderScreen();
    try {
      await api('/api/terminal/resize', 'POST', { id: sessionId, cols, rows }, { signal: abort.signal });
    } catch {}
  }

  function onWindowResize() {
    if (resizeTimer) clearTimeout(resizeTimer);
    resizeTimer = setTimeout(() => {
      resizeTimer = null;
      void syncSize();
    }, 200);
  }
  window.addEventListener('resize', onWindowResize);

  function sendBytes(bytes) {
    if (!sessionId || disposed || !bytes || bytes.length === 0) return;
    const data = bytesToBase64(bytes);
    const id = sessionId;
    inputChain = inputChain.then(async () => {
      if (disposed || sessionId !== id) return;
      try {
        await api('/api/terminal/input', 'POST', { id, data });
      } catch {}
    });
  }

  function sendText(text) {
    if (!text) return;
    sendBytes(new TextEncoder().encode(text));
  }

  const KEY_SEQ = {
    Enter: '\r', Backspace: '\x7f', Tab: '\t', Escape: '\x1b',
    ArrowUp: '\x1b[A', ArrowDown: '\x1b[B', ArrowRight: '\x1b[C', ArrowLeft: '\x1b[D',
    Home: '\x1b[H', End: '\x1b[F', Delete: '\x1b[3~', Insert: '\x1b[2~',
    PageUp: '\x1b[5~', PageDown: '\x1b[6~',
  };

  screen.addEventListener('keydown', (event) => {
    if (!sessionId || event.isComposing) return;
    let seq = KEY_SEQ[event.key];
    if (!seq && event.ctrlKey && !event.altKey && !event.metaKey && event.key.length === 1) {
      const code = event.key.toUpperCase().charCodeAt(0);
      if (code >= 64 && code <= 95) seq = String.fromCharCode(code - 64);
    }
    if (!seq && event.key.length === 1 && !event.ctrlKey && !event.altKey && !event.metaKey) seq = event.key;
    if (!seq) return;
    event.preventDefault();
    sendText(seq);
  });

  screen.addEventListener('paste', (event) => {
    const text = event.clipboardData?.getData('text/plain');
    if (!text) return;
    event.preventDefault();
    sendText(text.replace(/\r?\n/g, '\r'));
  });

  cmd.addEventListener('keydown', (event) => {
    if (event.key !== 'Enter' || event.isComposing) return;
    event.preventDefault();
    const text = cmd.value;
    cmd.value = '';
    sendText(text + '\r');
    screen.focus();
  });

  async function poll() {
    while (!disposed && sessionId) {
      try {
        const result = await api('/api/terminal/output?id=' + encodeURIComponent(sessionId) + '&after=' + offset,
          'GET', undefined, { signal: abort.signal });
        if (disposed) return;
        if (result.dropped) term.clearAll();
        if (result.data) {
          const text = decoder.decode(base64ToBytes(result.data), { stream: true });
          term.feed(text);
          renderScreen();
        }
        offset = Number(result.next) || offset;
        if (result.exited) {
          setStatus(t('terminal.exited'));
          return;
        }
        setStatus('');
      } catch (err) {
        if (disposed || err?.name === 'AbortError') return;
        setStatus(err?.message || t('terminal.failed'), true);
        await new Promise((resolve) => setTimeout(resolve, 1000));
        continue;
      }
      await new Promise((resolve) => setTimeout(resolve, POLL_MS));
    }
  }

  async function init() {
    try {
      const initialSize = computeSize();
      term.resize(initialSize.cols, initialSize.rows);
      const created = await api('/api/terminal/create', 'POST', initialSize, { signal: abort.signal });
      if (disposed) {
        if (created?.id) fetch('/api/terminal/close', {
          method: 'POST', keepalive: true, headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ id: created.id }),
        }).catch(() => {});
        return;
      }
      sessionId = String(created.id || '');
      if (!sessionId) throw new Error(t('terminal.failed'));
      setStatus('');
      screen.focus();
      if (startCommand) {
        startTimer = setTimeout(() => {
          startTimer = null;
          if (!disposed && sessionId) sendText(startCommand + '\r');
        }, 700);
      }
      void poll();
    } catch (err) {
      if (disposed || err?.name === 'AbortError') return;
      setStatus(err?.message || t('terminal.failed'), true);
    }
  }

  function dispose() {
    if (disposed) return;
    disposed = true;
    abort.abort();
    window.removeEventListener('resize', onWindowResize);
    if (resizeTimer) clearTimeout(resizeTimer);
    resizeTimer = null;
    if (startTimer) clearTimeout(startTimer);
    startTimer = null;
    const id = sessionId;
    sessionId = '';
    if (id) {
      fetch('/api/terminal/close', {
        method: 'POST', keepalive: true, headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ id }),
      }).catch(() => {});
    }
  }

  void init();
  return { dispose };
}
