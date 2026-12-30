import { api } from './api.js';
import { copyTextToClipboard } from './clipboard-data.js';
import { el, statusWriter } from './dom.js';
import { t } from './i18n.js';
import { canSwapCtrlCmd } from './input.js';

export function formatNetworkPath(path) {
  if (!path) return '';
  if (path === 'direct') return 'Direct';
  if (path === 'peer-relay') return 'Peer relay';
  if (path.startsWith('relay:')) {
    const region = path.slice(6).trim();
    return region ? 'DERP (' + region + ')' : 'DERP';
  }
  return '';
}

export function segmentedField(parent, label, choices, selected, onChange) {
  const row = el('div', null, 'field');
  const group = el('div', null, 'segmented');
  group.setAttribute('role', 'group');
  group.setAttribute('aria-label', label);
  const buttons = [];
  for (const [value, title] of choices) {
    const button = el('button', title);
    button.type = 'button';
    button.setAttribute('aria-pressed', String(value === selected));
    button.onclick = () => {
      for (const item of buttons) item.setAttribute('aria-pressed', String(item === button));
      onChange(value);
    };
    buttons.push(button);
    group.append(button);
  }
  row.append(el('span', label), group);
  parent.append(row);
  return row;
}

export function renderStreamPanel({
  panel,
  content,
  touchViewer,
  input,
  getHost,
  getPrefs,
  getSwapCtrlCmd,
  setSwapCtrlCmd,
  getCurrent,
  save,
  setDataSaver,
  refreshHud,
  subscribeRtcStats,
  getLatestRtcStats,
  closePanel,
  onOpenTerminal,
}) {
  const abort = new AbortController();
  const prefs = getPrefs();
  const modeRow = segmentedField(
    content,
    t('panel.streamMode'),
    [
      ['auto', t('panel.auto')],
      ['saver', t('panel.dataSaver')],
    ],
    prefs.dataSaver ? 'saver' : 'auto',
    (value) => setDataSaver(value === 'saver'),
  );
  const modeButtons = [...modeRow.querySelectorAll('.segmented button')];
  const syncDataSaverUi = (isSaver) => {
    if (modeButtons[0]) modeButtons[0].setAttribute('aria-pressed', String(!isSaver));
    if (modeButtons[1]) modeButtons[1].setAttribute('aria-pressed', String(Boolean(isSaver)));
  };
  content.append(el('p', t('panel.streamModeDesc'), 'sub'));
  segmentedField(
    content,
    t('panel.statsHud'),
    [
      ['off', t('panel.off')],
      ['on', t('panel.on')],
    ],
    prefs.hud ? 'on' : 'off',
    (v) => {
      const currentPrefs = getPrefs();
      if (!currentPrefs) return;
      currentPrefs.hud = v === 'on';
      save();
      refreshHud();
    },
  );
  if (getHost()?.platform === 'windows') {
    const cadBtn = el('button', t('panel.sendCad'), 'panelActionBtn');
    cadBtn.type = 'button';
    cadBtn.onclick = () => {
      input?.sendSas?.();
      closePanel();
    };
    content.append(cadBtn);
  }
  const details = el('details');
  const summary = el('summary', t('panel.advanced'));
  details.append(summary);
  if (canSwapCtrlCmd(getHost()?.platform, touchViewer)) {
    segmentedField(details, t('panel.swapCtrlCmd'), [['off', t('panel.off')], ['on', t('panel.on')]],
      getSwapCtrlCmd?.() ? 'on' : 'off', (v) => setSwapCtrlCmd?.(v === 'on'));
  }
  const readings = el('dl', null, 'readings');
  function reading(label) {
    const value = el('dd', 'Waiting for media…');
    readings.append(el('dt', label), value);
    return value;
  }
  const sender = reading('Host Encoder');
  const receiver = reading('Browser Decoder');
  const network = reading('Connection');
  const relayFixRow = el('dd', null, 'relay-fix-row');
  relayFixRow.hidden = true;
  const relayFixBtn = el('button', t('panel.relayFixAction'), 'relay-fix-btn');
  relayFixBtn.type = 'button';
  let relayCopyTimer = null;
  let stopStats = null;
  let previousSession, previousSender, previousReceiver, samplingSender;
  let lastNetworkPath = '';
  let lastRttText = '';
  let lastMbpsText = '';

  relayFixBtn.onclick = async () => {
    const path = formatNetworkPath(lastNetworkPath) || 'DERP';
    const detail = lastRttText ? ' (' + lastRttText + ')' : '';
    const host = getHost().name || 'this host';
    const prompt = t('panel.relayFixPrompt', { path, detail, host });
    await copyTextToClipboard(prompt);
    relayFixBtn.textContent = t('panel.relayFixCopied');
    clearTimeout(relayCopyTimer);
    relayCopyTimer = setTimeout(() => {
      relayCopyTimer = null;
      relayFixBtn.textContent = t('panel.relayFixAction');
    }, 1800);
  };
  relayFixRow.append(relayFixBtn);
  readings.append(relayFixRow);
  details.append(readings);
  content.append(details);

  const join = (...values) => values.filter(Boolean).join(' · ');
  const renderNetwork = () => {
    network.textContent = join(formatNetworkPath(lastNetworkPath), lastRttText, lastMbpsText) || 'Waiting for network…';
    relayFixRow.hidden = !lastNetworkPath.startsWith('relay:');
  };
  const isVisible = (session) =>
    document.visibilityState === 'visible' &&
    session === getCurrent() &&
    panel.open &&
    details.open &&
    details.isConnected;

  function mediaReadout(record, implementation, efficient, timeKey, frameKey, previous) {
    const count = record[frameKey] - (previous?.[frameKey] ?? 0);
    const seconds = record[timeKey] - (previous?.[timeKey] ?? 0);
    return join(
      record[implementation],
      record[efficient] === true && 'HW',
      record.frameWidth && record.frameHeight && record.frameWidth + ' × ' + record.frameHeight,
      Number.isFinite(record.framesPerSecond) && Math.round(record.framesPerSecond) + ' fps',
      count > 0 && seconds >= 0 && `${((seconds * 1000) / count).toFixed(1)} ms/f`,
    );
  }
  async function readSender(session) {
    if (samplingSender || !session?.id || session.pc.connectionState !== 'connected' || !isVisible(session)) return;
    samplingSender = true;
    try {
      const record = await api('/api/sessions/' + encodeURIComponent(session.id) + '/stats');
      if (!isVisible(session)) return;
      sender.textContent =
        mediaReadout(
          record,
          'encoderImplementation',
          'powerEfficientEncoder',
          'totalEncodeTime',
          'framesEncoded',
          previousSender,
        ) || 'Waiting for encoder…';
      lastNetworkPath = record.networkPath || '';
      renderNetwork();
      previousSender = record;
    } catch (error) {
      if (isVisible(session)) sender.textContent = error?.message || String(error);
    } finally {
      samplingSender = false;
    }
  }
  function applyReceiverReport(session, report) {
    if (session !== getCurrent() || !panel.open || !details.isConnected || !report) return;
    const inbound = [...report.values()].find(
      (r) => r.type === 'inbound-rtp' && r.kind === 'video',
    );
    if (!inbound) return;
    const codec = report.get(inbound.codecId)?.mimeType?.split('/')[1];
    if (!details.open) return;
    const pair = report.get(report.get(inbound.transportId)?.selectedCandidatePairId);
    const dt = previousReceiver ? (inbound.timestamp - previousReceiver.timestamp) / 1000 : 0;
    const bits = (inbound.bytesReceived - previousReceiver?.bytesReceived) * 8;
    receiver.textContent = join(
      codec,
      mediaReadout(
        inbound,
        'decoderImplementation',
        'powerEfficientDecoder',
        'totalDecodeTime',
        'framesDecoded',
        previousReceiver,
      ),
      Number.isFinite(inbound.framesDropped) && `dropped ${inbound.framesDropped}`,
    );
    lastRttText = Number.isFinite(pair?.currentRoundTripTime)
      ? `${Math.round(pair.currentRoundTripTime * 1000)} ms RTT`
      : '';
    lastMbpsText = dt > 0 && bits >= 0 ? (bits / 1e6 / dt).toFixed(1) + ' Mbps' : '';
    renderNetwork();
    previousReceiver = inbound;
  }
  const resetSessionStats = (session) => {
    if (session === previousSession) return;
    previousSession = session;
    previousReceiver = previousSender = null;
    lastNetworkPath = lastRttText = lastMbpsText = '';
  };
  const onStatsTick = (session, report, error) => {
    if (!session?.id || !isVisible(session)) return;
    resetSessionStats(session);
    if (error) receiver.textContent = error?.message || String(error);
    else if (report) applyReceiverReport(session, report);
    void readSender(session);
  };
  details.ontoggle = () => {
    stopStats?.();
    stopStats = null;
    if (!details.open) return;
    const session = getCurrent();
    if (session?.id && isVisible(session)) {
      resetSessionStats(session);
      const cached = getLatestRtcStats?.(session);
      if (cached) applyReceiverReport(session, cached);
      void readSender(session);
    }
    if (subscribeRtcStats) {
      stopStats = subscribeRtcStats(onStatsTick);
    }
  };
  const current = getCurrent();
  if (current) {
    const cached = getLatestRtcStats?.(current);
    if (cached) applyReceiverReport(current, cached);
    else current.pc.getStats().then((report) => applyReceiverReport(current, report)).catch((error) => {
      if (current === getCurrent() && panel.open && details.isConnected) receiver.textContent = error.message;
    });
  }

  const privacyRow = segmentedField(
    content,
    t('panel.privacyMode'),
    [
      ['off', t('panel.off')],
      ['on', t('panel.on')],
    ],
    'off',
    async (value) => {
      try {
        const res = await api('/api/privacy', 'POST', { enabled: value === 'on' }, { signal: abort.signal });
        syncPrivacyRow(Boolean(res?.enabled));
      } catch (err) {
        if (err?.name === 'AbortError') return;
        api('/api/privacy', 'GET', undefined, { signal: abort.signal })
          .then((res) => syncPrivacyRow(Boolean(res?.enabled)))
          .catch(() => {});
      }
    },
  );
  const privacyButtons = [...privacyRow.querySelectorAll('.segmented button')];
  function syncPrivacyRow(on) {
    if (privacyButtons[0]) privacyButtons[0].setAttribute('aria-pressed', String(!on));
    if (privacyButtons[1]) privacyButtons[1].setAttribute('aria-pressed', String(on));
  }
  content.append(el('p', t('panel.privacyDesc'), 'sub'));
  api('/api/privacy', 'GET', undefined, { signal: abort.signal })
    .then((res) => syncPrivacyRow(Boolean(res?.enabled)))
    .catch(() => {});

  const devicesBox = el('div', null, 'streamDevices');
  const devicesStatus = el('p', '', 'sub');
  devicesStatus.setAttribute('role', 'status');
  devicesStatus.hidden = true;
  const setDevicesStatus = statusWriter(devicesStatus);
  content.append(el('div', null, 'panelDivider'));
  content.append(el('p', t('panel.devices'), 'sub'));
  content.append(el('p', t('panel.devicesDesc'), 'sub'));
  content.append(devicesBox, devicesStatus);
  api('/api/peers?all=1&refresh=1', 'GET', undefined, { signal: abort.signal }).then((peers) => {
    if (abort.signal.aborted) return;
    devicesBox.replaceChildren();
    if (!Array.isArray(peers) || peers.length === 0) {
      devicesBox.append(el('p', t('panel.devicesEmpty'), 'sub'));
      return;
    }
    for (const peer of peers) {
      const row = el('div', null, 'streamDeviceRow');
      const info = el('div', null, 'streamDeviceInfo');
      info.append(el('span', peer.name || peer.dns || peer.id || 'Device', 'streamDeviceName'));
      const metaParts = [peer.os, peer.available ? t('panel.deviceOnline') : t('panel.deviceOffline')];
      if (peer.uiCapable === false && peer.terminalCapable !== false) metaParts.push(t('panel.terminalOnly'));
      const meta = metaParts.filter(Boolean).join(' \u00b7 ');
      info.append(el('span', meta, 'streamDeviceMeta'));
      row.append(info);
      if (peer.available !== false && peer.uiCapable !== false && peer.url) {
        const link = el('a', t('panel.openDevice'), 'streamDeviceOpen');
        link.href = peer.url;
        link.target = '_blank';
        link.rel = 'noopener';
        row.append(link);
      } else if (peer.available !== false && peer.uiCapable === false && peer.terminalCapable !== false && (peer.dns || peer.name)) {
        const term = el('button', t('panel.openTerminal'), 'streamDeviceOpen');
        term.type = 'button';
        term.onclick = () => {
          const host = peer.dns || peer.name;
          if (!host) return;
          const q = (v) => "'" + String(v).replace(/'/g, "''") + "'";
          const parts = ['ssh'];
          if (peer.sshPort && peer.sshPort !== 22) parts.push('-p', String(Number(peer.sshPort) || 22));
          if (peer.sshIdentity) parts.push('-i', q(peer.sshIdentity));
          const user = /^[A-Za-z0-9._-]+$/.test(peer.sshUser || '') ? `${peer.sshUser}@` : '';
          parts.push(q(user + host));
          closePanel?.();
          onOpenTerminal?.(parts.join(' '));
        };
        row.append(term);
      } else if (peer.available === false && peer.canWake && peer.mac) {
        const wake = el('button', t('panel.wake'), 'streamDeviceOpen');
        wake.type = 'button';
        wake.onclick = async () => {
          if (wake.disabled) return;
          wake.disabled = true;
          wake.textContent = t('panel.waking');
          setDevicesStatus('');
          try {
            const body = { mac: peer.mac };
            if (peer.broadcast) body.broadcast = peer.broadcast;
            await api('/api/wake', 'POST', body, { signal: abort.signal });
            if (abort.signal.aborted) return;
            setDevicesStatus(t('panel.wakeSent'));
            wake.disabled = false;
            wake.textContent = t('panel.wake');
          } catch (err) {
            if (err?.name === 'AbortError') return;
            wake.disabled = false;
            wake.textContent = t('panel.wake');
            setDevicesStatus(t('panel.wakeFailed'), true);
          }
        };
        row.append(wake);
      }
      devicesBox.append(row);
    }
  }).catch((err) => {
    if (err?.name === 'AbortError') return;
    devicesBox.replaceChildren(el('p', t('panel.devicesUnavailable'), 'sub'));
  });

  return {
    syncDataSaverUi,
    dispose() {
      abort.abort();
      stopStats?.();
      stopStats = null;
      clearTimeout(relayCopyTimer);
      relayCopyTimer = null;
    },
  };
}
