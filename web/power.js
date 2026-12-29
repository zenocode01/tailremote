import { api } from './api.js';
import { t } from './i18n.js';

function el(tag, text, css) {
  const node = document.createElement(tag);
  if (text !== undefined && text !== null) node.textContent = text;
  if (css) node.className = css;
  return node;
}

const ACTIONS = [
  { id: 'lock', icon: 'M5.5 7V5.25a2.5 2.5 0 0 1 5 0V7M3.75 7h8.5v6.25h-8.5V7Z', danger: false },
  { id: 'sleep', icon: 'M12.5 9.75A5 5 0 0 1 6.25 3.5a5 5 0 1 0 6.25 6.25Z', danger: false },
  { id: 'restart', icon: 'M13 8a5 5 0 1 1-1.5-3.54M13 2.75v3h-3', danger: true },
  { id: 'shutdown', icon: 'M8 2.5v5M5 4.25a4.75 4.75 0 1 0 6 0', danger: true },
];

export function renderPowerPanel({ content }) {
  let busy = false;
  let current = null;
  const root = el('div', null, 'power');
  const grid = el('div', null, 'powerGrid');
  const confirmBox = el('div', null, 'powerConfirm');
  confirmBox.hidden = true;
  const status = el('div', null, 'powerStatus');
  status.hidden = true;
  root.append(grid, confirmBox, status);
  content.append(root);

  function setStatus(message, isError = false) {
    status.textContent = message || '';
    status.classList.toggle('error', Boolean(isError));
    status.hidden = !message;
  }

  function closeConfirm() {
    current = null;
    confirmBox.hidden = true;
    confirmBox.replaceChildren();
    sync();
  }

  function sync() {
    for (const b of grid.querySelectorAll('button')) b.disabled = busy;
  }

  async function perform(action) {
    if (busy) return;
    busy = true;
    sync();
    setStatus(t('power.sending'));
    try {
      await api('/api/power', 'POST', { action });
      closeConfirm();
      setStatus(t('power.sent'));
      if (action === 'shutdown' || action === 'restart') {
        for (const b of grid.querySelectorAll('button')) b.disabled = true;
      }
    } catch (err) {
      setStatus(err?.message || t('power.requestFailed'), true);
    } finally {
      busy = false;
      sync();
    }
  }

  function openConfirm(action) {
    if (busy) return;
    current = action;
    setStatus('');
    confirmBox.replaceChildren();
    const title = el('div', t('power.confirm' + action[0].toUpperCase() + action.slice(1)), 'powerConfirmTitle');
    const warning = el('div', t('power.warning'), 'powerWarning');
    const actions = el('div', null, 'powerConfirmActions');
    const confirm = el('button', t('power.' + action), 'powerConfirmBtn' + (action === 'restart' || action === 'shutdown' ? ' danger' : ''));
    confirm.type = 'button';
    confirm.onclick = () => perform(action);
    const cancel = el('button', t('power.cancel'), 'powerConfirmBtn');
    cancel.type = 'button';
    cancel.onclick = closeConfirm;
    actions.append(confirm, cancel);
    confirmBox.append(title, warning, actions);
    confirmBox.hidden = false;
  }

  for (const def of ACTIONS) {
    const button = el('button', null, 'powerAction' + (def.danger ? ' danger' : ''));
    button.type = 'button';
    button.dataset.powerAction = def.id;
    const ns = 'http://www.w3.org/2000/svg';
    const svg = document.createElementNS(ns, 'svg');
    svg.setAttribute('viewBox', '0 0 16 16');
    svg.setAttribute('width', '22');
    svg.setAttribute('height', '22');
    svg.setAttribute('fill', 'none');
    svg.setAttribute('stroke', 'currentColor');
    svg.setAttribute('stroke-width', '1.5');
    svg.setAttribute('stroke-linecap', 'round');
    svg.setAttribute('stroke-linejoin', 'round');
    svg.setAttribute('aria-hidden', 'true');
    const path = document.createElementNS(ns, 'path');
    path.setAttribute('d', def.icon);
    svg.append(path);
    const label = el('span', t('power.' + def.id), 'powerActionLabel');
    button.append(svg, label);
    button.onclick = () => openConfirm(def.id);
    grid.append(button);
  }

  return {
    dispose() {
      busy = false;
      current = null;
    },
  };
}
