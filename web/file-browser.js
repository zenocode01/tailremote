import { api } from './api.js';
import { localizeError, t } from './i18n.js';

const SVG_NS = 'http://www.w3.org/2000/svg';

function el(tag, text, css) {
  const node = document.createElement(tag);
  if (text !== undefined && text !== null) node.textContent = text;
  if (css) node.className = css;
  return node;
}

function makeButton(text, css = '') {
  const button = el('button', text, css);
  button.type = 'button';
  return button;
}

function svgIcon(d, size = 15) {
  const svg = document.createElementNS(SVG_NS, 'svg');
  svg.setAttribute('viewBox', '0 0 16 16');
  svg.setAttribute('width', String(size));
  svg.setAttribute('height', String(size));
  svg.setAttribute('fill', 'none');
  svg.setAttribute('stroke', 'currentColor');
  svg.setAttribute('stroke-width', '1.5');
  svg.setAttribute('stroke-linecap', 'round');
  svg.setAttribute('stroke-linejoin', 'round');
  svg.setAttribute('aria-hidden', 'true');
  const path = document.createElementNS(SVG_NS, 'path');
  path.setAttribute('d', d);
  svg.append(path);
  return svg;
}

const FOLDER_PATH = 'M1.75 4.25c0-.55.45-1 1-1h3.1l1.4 1.5h5.9c.55 0 1 .45 1 1v6c0 .55-.45 1-1 1h-10.4c-.55 0-1-.45-1-1v-7.5Z';
const FILE_PATH = 'M3.5 1.75h5.25l3.75 3.75v8.75h-9V1.75Z M8.5 1.75v4h4';
const DOWNLOAD_PATH = 'M8 2.25v7.5m0 0L5.25 7M8 9.75 10.75 7M3 13.5h10';
const RENAME_PATH = 'M10.75 2.5 13.5 5.25 5.5 13.25 2.5 13.5l.25-3 8-8Z';
const DELETE_PATH = 'M3 4.5h10M6.25 4.5V2.75h3.5V4.5M4.5 4.5l.6 8.75h5.8l.6-8.75M6.75 7v3.75M9.25 7v3.75';
const PREVIEW_PATH = 'M1.5 8s2.5-4.5 6.5-4.5S14.5 8 14.5 8s-2.5 4.5-6.5 4.5S1.5 8 1.5 8Z M8 10.2a2.2 2.2 0 1 0 0-4.4 2.2 2.2 0 0 0 0 4.4Z';
const IMAGE_EXTS = new Set(['png', 'jpg', 'jpeg', 'gif', 'webp', 'bmp', 'ico', 'svg', 'avif']);
const TEXT_EXTS = new Set(['txt', 'md', 'markdown', 'json', 'js', 'mjs', 'ts', 'tsx', 'jsx', 'css', 'html', 'htm',
  'xml', 'yml', 'yaml', 'ini', 'cfg', 'conf', 'log', 'csv', 'tsv', 'ps1', 'bat', 'cmd', 'sh', 'c', 'h', 'cpp',
  'hpp', 'cs', 'py', 'go', 'rs', 'java', 'sql', 'toml']);

function rowIcon(isDir) {
  const svg = svgIcon(isDir ? FOLDER_PATH : FILE_PATH, 15);
  svg.classList.add('fbIcon');
  return svg;
}

function actionButton(kind, label, entry, danger = false) {
  const button = makeButton('', 'rowIconBtn fbRowAction' + (danger ? ' danger' : ''));
  const paths = { download: DOWNLOAD_PATH, rename: RENAME_PATH, delete: DELETE_PATH, preview: PREVIEW_PATH };
  button.append(svgIcon(paths[kind], 13));
  button.title = label;
  button.setAttribute('aria-label', label + ': ' + entry.name);
  return button;
}

function formatBytes(bytes) {
  if (!Number.isFinite(bytes) || bytes < 0) return '';
  if (bytes < 1024) return `${bytes} B`;
  let value = bytes;
  let unit = 'B';
  for (const next of ['KB', 'MB', 'GB', 'TB']) {
    if (value < 1024) break;
    value /= 1024;
    unit = next;
  }
  const digits = value >= 100 ? 0 : value >= 10 ? 1 : 2;
  return `${value.toFixed(digits)} ${unit}`;
}

function formatDate(ms) {
  if (!Number.isFinite(ms) || ms <= 0) return '';
  const date = new Date(ms);
  try {
    return new Intl.DateTimeFormat(undefined, {
      year: 'numeric', month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit',
    }).format(date);
  } catch {
    return date.toLocaleString();
  }
}

function splitPath(path) {
  if (!path) return [];
  const parts = path.split('\\').filter(Boolean);
  const crumbs = [];
  let current = '';
  for (let i = 0; i < parts.length; i++) {
    if (i === 0) current = parts[i] + '\\';
    else current = current.endsWith('\\') ? current + parts[i] : current + '\\' + parts[i];
    crumbs.push({ name: parts[i], path: current });
  }
  return crumbs;
}

export function renderFilePanel({ content, showToast }) {
  let disposed = false;
  let loadSeq = 0;
  let roots = [];
  let home = '';
  let listing = null;
  let currentPath = '';
  let busy = false;
  let uploading = false;
  const selectedPaths = new Set();
  let clipboard = null;
  let suppressClickUntil = 0;
  let searchQuery = '';
  let searchEntries = [];
  let searchTruncated = false;
  let searchTimer = null;
  let searchSeq = 0;
  const PAGE_SIZE = 200;
  let displayLimit = PAGE_SIZE;
  let previewSeq = 0;
  let previewAbort = null;
  const rowActions = [];
  const abort = new AbortController();

  const root = el('div', null, 'fb');
  const nav = el('div', null, 'fbBar');
  const upButton = makeButton(t('files.up'), 'fbBtn');
  const refreshButton = makeButton(t('files.refresh'), 'fbBtn');
  const homeButton = makeButton(t('files.home'), 'fbBtn');
  upButton.dataset.fbAction = 'up';
  refreshButton.dataset.fbAction = 'refresh';
  homeButton.dataset.fbAction = 'home';
  nav.append(upButton, refreshButton, homeButton);

  const chips = el('div', null, 'fbChips');
  const crumbs = el('div', null, 'fbCrumbs');
  const searchInput = el('input', null, 'fbSearch');
  searchInput.type = 'search';
  searchInput.placeholder = t('files.searchPlaceholder');
  searchInput.setAttribute('aria-label', t('files.searchPlaceholder'));
  const actions = el('div', null, 'fbActions');
  const selectAllLabel = el('label', null, 'fbSelectAll');
  const selectAllCheckbox = el('input');
  selectAllCheckbox.type = 'checkbox';
  selectAllCheckbox.dataset.fbAction = 'selectAll';
  selectAllLabel.append(selectAllCheckbox, el('span', t('files.selectAll')));
  const newFolderButton = makeButton(t('files.newFolder'), 'fbAction');
  const uploadButton = makeButton(t('files.upload'), 'fbAction');
  const uploadFolderButton = makeButton(t('files.uploadFolder'), 'fbAction');
  const downloadSelectedButton = makeButton(t('files.download'), 'fbAction');
  const deleteSelectedButton = makeButton(t('files.delete'), 'fbAction danger');
  const copyButton = makeButton(t('files.copy'), 'fbAction');
  const cutButton = makeButton(t('files.cut'), 'fbAction');
  const pasteButton = makeButton(t('files.paste'), 'fbAction');
  newFolderButton.dataset.fbAction = 'mkdir';
  uploadButton.dataset.fbAction = 'upload';
  uploadFolderButton.dataset.fbAction = 'uploadFolder';
  downloadSelectedButton.dataset.fbAction = 'downloadSelected';
  deleteSelectedButton.dataset.fbAction = 'deleteSelected';
  copyButton.dataset.fbAction = 'copy';
  cutButton.dataset.fbAction = 'cut';
  pasteButton.dataset.fbAction = 'paste';
  actions.append(selectAllLabel, newFolderButton, uploadButton, uploadFolderButton, downloadSelectedButton,
    deleteSelectedButton, copyButton, cutButton, pasteButton);

  const fileInput = el('input');
  fileInput.type = 'file';
  fileInput.multiple = true;
  fileInput.hidden = true;
  fileInput.className = 'fbFileInput';

  const folderInput = el('input');
  folderInput.type = 'file';
  folderInput.multiple = true;
  folderInput.webkitdirectory = true;
  folderInput.hidden = true;
  folderInput.className = 'fbFolderInput';

  const uploadQueue = el('div', null, 'fbQueue');
  uploadQueue.hidden = true;
  uploadQueue.setAttribute('role', 'status');

  const preview = el('div', null, 'fbPreview');
  preview.hidden = true;

  const menu = el('div', null, 'fbMenu');
  menu.hidden = true;
  menu.setAttribute('role', 'menu');

  const status = el('div', null, 'fbStatus');
  status.setAttribute('role', 'status');
  status.hidden = true;

  const list = el('div', null, 'fbList');
  root.append(nav, chips, crumbs, searchInput, actions, fileInput, folderInput, uploadQueue, preview, status, list, menu);
  content.append(root);

  function setStatus(message, isError = false) {
    status.textContent = message || '';
    status.classList.toggle('error', Boolean(isError));
    status.hidden = !message;
  }

  function selectedEntries() {
    if (!listing) return [];
    return listing.entries.filter((e) => selectedPaths.has(e.path));
  }

  function syncButtons() {
    const idle = !busy && !uploading;
    upButton.disabled = !idle || !listing?.parent;
    refreshButton.disabled = !idle;
    homeButton.disabled = !idle || !home || currentPath.toLowerCase() === home.toLowerCase();
    newFolderButton.disabled = !idle || !listing;
    uploadButton.disabled = !idle || !listing;
    uploadFolderButton.disabled = !idle || !listing;
    const entries = searchQuery ? [] : (listing?.entries || []);
    const selectedCount = entries.filter((e) => selectedPaths.has(e.path)).length;
    selectAllLabel.hidden = entries.length === 0;
    selectAllCheckbox.disabled = !idle || entries.length === 0;
    selectAllCheckbox.checked = entries.length > 0 && selectedCount === entries.length;
    selectAllCheckbox.indeterminate = selectedCount > 0 && selectedCount < entries.length;
    downloadSelectedButton.disabled = !idle || selectedCount === 0;
    deleteSelectedButton.disabled = !idle || selectedCount === 0;
    downloadSelectedButton.textContent = selectedCount ? `${t('files.download')} (${selectedCount})` : t('files.download');
    deleteSelectedButton.textContent = selectedCount ? `${t('files.delete')} (${selectedCount})` : t('files.delete');
    copyButton.disabled = !idle || selectedCount === 0;
    cutButton.disabled = !idle || selectedCount === 0;
    pasteButton.disabled = !idle || !clipboard || !listing;
    pasteButton.textContent = clipboard ? `${t('files.paste')} (${clipboard.paths.length})` : t('files.paste');
    for (const button of rowActions) button.disabled = !idle;
    for (const cb of list.querySelectorAll('.fbRowCheck')) cb.disabled = !idle;
  }

  function renderRoots() {
    chips.replaceChildren();
    for (const drive of roots) {
      const label = drive.label ? `${drive.name} ${drive.label}` : drive.name;
      const chip = makeButton(label, 'fbChip');
      chip.title = drive.path;
      if (currentPath.toLowerCase().startsWith(String(drive.path || '').toLowerCase())) {
        chip.classList.add('active');
      }
      chip.onclick = () => {
        if (!busy && !uploading) loadList(drive.path);
      };
      chips.append(chip);
    }
    chips.hidden = roots.length === 0;
  }

  function renderCrumbs() {
    crumbs.replaceChildren();
    const parts = splitPath(currentPath);
    parts.forEach((part, index) => {
      if (index > 0) crumbs.append(el('span', '\\', 'fbSep'));
      const crumb = makeButton(part.name, 'fbCrumb');
      crumb.title = part.path;
      if (index === parts.length - 1) {
        crumb.disabled = true;
        crumb.setAttribute('aria-current', 'true');
      } else {
        crumb.onclick = () => {
          if (!busy && !uploading) loadList(part.path);
        };
      }
      crumbs.append(crumb);
    });
  }

  function downloadEntry(entry) {
    if (!entry || entry.dir) return;
    const link = document.createElement('a');
    link.href = '/api/files/download?path=' + encodeURIComponent(entry.path);
    link.download = entry.name;
    link.rel = 'noopener';
    link.style.display = 'none';
    document.body.append(link);
    link.click();
    link.remove();
  }

  function describeError(err) {
    return err?.message || t('files.requestFailed');
  }

  async function renameEntry(entry) {
    if (busy || uploading || !entry) return;
    const raw = window.prompt(t('files.promptRename'), entry.name);
    if (raw === null) return;
    const name = raw.trim();
    if (!name || name === entry.name) return;
    busy = true;
    syncButtons();
    try {
      await api('/api/files/rename', 'POST', { path: entry.path, name });
      setStatus('');
      busy = false;
      await loadList(currentPath);
      if (!disposed) showToast?.(t('files.renamed'), 2500);
    } catch (err) {
      busy = false;
      setStatus(describeError(err), true);
      syncButtons();
    }
  }

  async function deleteEntry(entry) {
    if (busy || uploading || !entry) return;
    if (!window.confirm(t('files.confirmDelete', { name: entry.name }))) return;
    busy = true;
    syncButtons();
    try {
      await api('/api/files/delete', 'POST', { paths: [entry.path] });
      setStatus('');
      busy = false;
      await loadList(currentPath);
      if (!disposed) showToast?.(t('files.deleted'), 2500);
    } catch (err) {
      busy = false;
      setStatus(describeError(err), true);
      syncButtons();
    }
  }

  function openEntryDir(entry) {
    if (searchQuery) resetSearch();
    hidePreview();
    void loadList(entry.path);
  }

  function makeRow(entry, { showPath = false } = {}) {
    const row = el('div', null, 'fbRow' + (entry.dir ? ' dir' : ' file') + (entry.hidden ? ' is-hidden' : ''));
    row.title = entry.path;
    const main = makeButton('', 'fbRowMain');
    const iconWrap = el('span', null, 'fbRowIcon');
    iconWrap.append(rowIcon(Boolean(entry.dir)));
    const name = el('span', entry.name, 'fbName');
    const metaParts = [];
    if (showPath) {
      const rel = entry.path.startsWith(currentPath + '\\') ? entry.path.slice(currentPath.length + 1) : entry.path;
      metaParts.push(rel);
    }
    if (!entry.dir) metaParts.push(formatBytes(entry.size));
    const dateText = formatDate(entry.mtime);
    if (dateText) metaParts.push(dateText);
    const meta = el('span', metaParts.join(' \u00b7 '), 'fbMeta');
    main.append(iconWrap, name, meta);
    main.onclick = () => {
      if (busy || uploading || Date.now() < suppressClickUntil) return;
      if (entry.dir) openEntryDir(entry);
      else downloadEntry(entry);
    };

    const rowOps = el('span', null, 'fbRowOps');
    const buttons = [];
    if (!entry.dir) {
      const previewBtn = actionButton('preview', t('files.preview'), entry);
      previewBtn.dataset.fbAction = 'preview';
      previewBtn.onclick = () => previewEntry(entry);
      const downloadBtn = actionButton('download', t('files.download'), entry);
      downloadBtn.dataset.fbAction = 'download';
      downloadBtn.onclick = () => { if (!busy && !uploading) downloadEntry(entry); };
      buttons.push(previewBtn, downloadBtn);
    }
    if (!showPath) {
      const rename = actionButton('rename', t('files.rename'), entry);
      rename.dataset.fbAction = 'rename';
      rename.onclick = () => renameEntry(entry);
      const remove = actionButton('delete', t('files.delete'), entry, true);
      remove.dataset.fbAction = 'delete';
      remove.onclick = () => deleteEntry(entry);
      buttons.push(rename, remove);
    }
    rowOps.append(...buttons);
    rowActions.push(...buttons);
    if (!showPath) {
      const check = el('input', null, 'fbRowCheck');
      check.type = 'checkbox';
      check.checked = selectedPaths.has(entry.path);
      check.setAttribute('aria-label', t('files.select') + ': ' + entry.name);
      check.onchange = () => {
        if (check.checked) selectedPaths.add(entry.path);
        else selectedPaths.delete(entry.path);
        syncButtons();
      };
      row.append(check, main, rowOps);
    } else {
      row.append(main, rowOps);
    }
    row.addEventListener('contextmenu', (event) => {
      event.preventDefault();
      openMenu(entry, event.clientX, event.clientY, showPath);
    });
    let pressTimer = null;
    let pressX = 0;
    let pressY = 0;
    row.addEventListener('pointerdown', (event) => {
      if (event.pointerType === 'mouse') return;
      pressX = event.clientX;
      pressY = event.clientY;
      pressTimer = setTimeout(() => {
        pressTimer = null;
        suppressClickUntil = Date.now() + 700;
        openMenu(entry, pressX, pressY, showPath);
      }, 550);
    });
    const cancelPress = () => {
      if (pressTimer) {
        clearTimeout(pressTimer);
        pressTimer = null;
      }
    };
    row.addEventListener('pointermove', (event) => {
      if (pressTimer && (Math.abs(event.clientX - pressX) > 10 || Math.abs(event.clientY - pressY) > 10)) cancelPress();
    });
    row.addEventListener('pointerup', cancelPress);
    row.addEventListener('pointercancel', cancelPress);
    row.addEventListener('pointerleave', cancelPress);
    return row;
  }

  function loadMoreRows() {
    const total = searchQuery ? searchEntries.length : (listing?.entries.length || 0);
    if (displayLimit >= total) return;
    const prevScroll = list.scrollTop;
    displayLimit = Math.min(total, displayLimit + PAGE_SIZE);
    renderList();
    list.scrollTop = prevScroll;
  }

  function appendShowMore(total) {
    if (total <= displayLimit) return;
    const more = makeButton(t('files.showMore', { count: total - displayLimit }), 'fbShowMore');
    more.dataset.fbAction = 'showMore';
    more.onclick = loadMoreRows;
    list.append(more);
  }

  list.onscroll = () => {
    if (busy || uploading) return;
    if (list.scrollTop + list.clientHeight >= list.scrollHeight - 80) loadMoreRows();
  };

  function renderList() {
    list.replaceChildren();
    rowActions.length = 0;
    if (searchQuery) {
      if (!searchEntries.length) {
        list.append(el('div', t('files.searchNoResults'), 'fbEmpty'));
        syncButtons();
        return;
      }
      for (const entry of searchEntries.slice(0, displayLimit)) list.append(makeRow(entry, { showPath: true }));
      appendShowMore(searchEntries.length);
      if (searchTruncated) list.append(el('div', t('files.searchTruncated'), 'fbNote'));
      syncButtons();
      return;
    }
    if (!listing) {
      syncButtons();
      return;
    }
    if (listing.entries.length === 0) {
      list.append(el('div', t('files.empty'), 'fbEmpty'));
      syncButtons();
      return;
    }
    for (const entry of listing.entries.slice(0, displayLimit)) list.append(makeRow(entry));
    appendShowMore(listing.entries.length);
    if (listing.truncated) list.append(el('div', t('files.truncated'), 'fbNote'));
    syncButtons();
  }

  async function loadList(path) {
    if (disposed) return;
    if (searchQuery) resetSearch();
    hidePreview();
    displayLimit = PAGE_SIZE;
    const seq = ++loadSeq;
    busy = true;
    setStatus(t('files.loading'));
    syncButtons();
    try {
      const query = path ? `?path=${encodeURIComponent(path)}` : '';
      const data = await api('/api/files/list' + query, 'GET', undefined, { signal: abort.signal });
      if (disposed || seq !== loadSeq) return;
      listing = {
        path: data.path || '',
        parent: data.parent || '',
        entries: Array.isArray(data.entries) ? data.entries : [],
        truncated: Boolean(data.truncated),
      };
      currentPath = listing.path;
      selectedPaths.clear();
      setStatus('');
      renderRoots();
      renderCrumbs();
      renderList();
    } catch (err) {
      if (disposed || seq !== loadSeq || err?.name === 'AbortError') return;
      listing = null;
      selectedPaths.clear();
      currentPath = path || '';
      setStatus(err?.message || t('files.requestFailed'), true);
      renderRoots();
      renderCrumbs();
      renderList();
    } finally {
      if (!disposed && seq === loadSeq) {
        busy = false;
        syncButtons();
      }
    }
  }

  async function init() {
    busy = true;
    setStatus(t('files.loading'));
    syncButtons();
    try {
      const data = await api('/api/files/roots', 'GET', undefined, { signal: abort.signal });
      if (disposed) return;
      roots = Array.isArray(data.drives) ? data.drives : [];
      home = data.home || '';
      renderRoots();
    } catch (err) {
      if (disposed || err?.name === 'AbortError') return;
      roots = [];
      home = '';
      renderRoots();
    }
    await loadList(home || roots[0]?.path || '');
  }

  selectAllCheckbox.onchange = () => {
    if (busy || uploading || !listing) return;
    if (selectAllCheckbox.checked) {
      for (const entry of listing.entries) selectedPaths.add(entry.path);
    } else {
      selectedPaths.clear();
    }
    renderList();
  };

  deleteSelectedButton.onclick = async () => {
    if (busy || uploading) return;
    const entries = selectedEntries();
    if (!entries.length) return;
    if (!window.confirm(t('files.confirmDeleteMany', { count: entries.length }))) return;
    busy = true;
    syncButtons();
    try {
      await api('/api/files/delete', 'POST', { paths: entries.map((e) => e.path) });
      selectedPaths.clear();
      setStatus('');
      busy = false;
      await loadList(currentPath);
      if (!disposed) showToast?.(t('files.deletedCount', { count: entries.length }), 2500);
    } catch (err) {
      busy = false;
      setStatus(describeError(err), true);
      syncButtons();
    }
  };

  downloadSelectedButton.onclick = async () => {
    if (busy || uploading) return;
    const entries = selectedEntries();
    if (!entries.length) return;
    busy = true;
    syncButtons();
    setStatus(t('files.preparingArchive'));
    try {
      const response = await fetch('/api/files/archive', {
        method: 'POST',
        cache: 'no-store',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ paths: entries.map((e) => e.path) }),
        signal: abort.signal,
      });
      if (!response.ok) {
        let message = t('files.archiveFailed');
        try {
          const data = await response.json();
          if (data?.error) message = localizeError(data.error, data.code, response.status);
        } catch {}
        throw new Error(message);
      }
      const blob = await response.blob();
      const url = URL.createObjectURL(blob);
      const link = document.createElement('a');
      link.href = url;
      link.download = 'tailremote-files.zip';
      link.style.display = 'none';
      document.body.append(link);
      link.click();
      link.remove();
      setTimeout(() => URL.revokeObjectURL(url), 30000);
      if (!disposed) setStatus('');
    } catch (err) {
      if (!disposed && err?.name !== 'AbortError') {
        const message = describeError(err);
        setStatus(message, true);
        showToast?.(message, 4000);
      }
    } finally {
      busy = false;
      if (!disposed) syncButtons();
    }
  };

  function stageClipboard(mode, overrideEntries) {
    if (busy || uploading) return;
    const entries = overrideEntries || selectedEntries();
    if (!entries.length) return;
    clipboard = { mode, paths: entries.map((e) => e.path) };
    setStatus(t('files.copiedToClipboard', { count: entries.length }));
    syncButtons();
  }

  copyButton.onclick = () => stageClipboard('copy');
  cutButton.onclick = () => stageClipboard('cut');

  async function pasteInto(destination) {
    if (busy || uploading || !clipboard || !destination) return;
    const job = clipboard;
    busy = true;
    syncButtons();
    setStatus(t('files.working'));
    try {
      const result = await api(job.mode === 'copy' ? '/api/files/copy' : '/api/files/move', 'POST', {
        paths: job.paths,
        destination,
      });
      const count = Number(job.mode === 'copy' ? result?.copied : result?.moved) || 0;
      if (job.mode === 'cut') clipboard = null;
      setStatus('');
      busy = false;
      if (searchQuery) resetSearch();
      await loadList(destination === currentPath ? currentPath : destination);
      if (!disposed) showToast?.(t(job.mode === 'copy' ? 'files.copiedCount' : 'files.movedCount', { count }), 2500);
    } catch (err) {
      busy = false;
      setStatus(describeError(err), true);
      syncButtons();
    }
  }
  pasteButton.onclick = () => { void pasteInto(currentPath); };

  newFolderButton.onclick = async () => {
    if (busy || uploading || !listing) return;
    const raw = window.prompt(t('files.promptNewFolder'));
    if (raw === null) return;
    const name = raw.trim();
    if (!name) return;
    busy = true;
    syncButtons();
    try {
      await api('/api/files/mkdir', 'POST', { path: currentPath, name });
      setStatus('');
      busy = false;
      await loadList(currentPath);
    } catch (err) {
      busy = false;
      setStatus(describeError(err), true);
      syncButtons();
    }
  };

  const MAX_UPLOAD_CONCURRENCY = 2;
  let uploadJobs = [];
  let uploadActive = 0;
  let uploadJobSeq = 0;

  function renderUploadQueue() {
    uploadQueue.replaceChildren();
    uploadQueue.hidden = uploadJobs.length === 0;
    for (const job of uploadJobs) {
      const row = el('div', null, 'fbQRow' + (job.status === 'error' ? ' error' : '') + (job.status === 'done' ? ' done' : ''));
      const top = el('div', null, 'fbQTop');
      const name = el('span', job.relPath || job.name, 'fbQName');
      name.title = job.relPath || job.name;
      const pct = job.total > 0 ? Math.min(100, Math.round((job.loaded / job.total) * 100)) : (job.status === 'done' ? 100 : 0);
      const labelText = job.status === 'error' ? (job.error || t('files.uploadFailed'))
        : job.status === 'cancelled' ? t('files.cancelled')
        : job.status === 'done' ? t('files.uploaded')
        : `${pct}%`;
      const label = el('span', labelText, 'fbQPct');
      const action = makeButton((job.status === 'queued' || job.status === 'uploading') ? t('files.cancel') : t('files.dismiss'), 'fbQBtn');
      if (job.status === 'queued' || job.status === 'uploading') {
        action.onclick = () => {
          if (job.status === 'queued') {
            job.status = 'cancelled';
            renderUploadQueue();
            finishUploadsIfDrained();
          } else if (job.status === 'uploading') {
            job.cancelRequested = true;
            try { job.xhr?.abort(); } catch {}
          }
        };
      } else {
        action.onclick = () => {
          uploadJobs = uploadJobs.filter((j) => j !== job);
          renderUploadQueue();
          if (uploadJobs.length === 0) setStatus('');
        };
      }
      top.append(name, label, action);
      const bar = el('div', null, 'fbQBar');
      const fill = el('span', null, 'fbQFill');
      fill.style.width = `${job.status === 'done' ? 100 : pct}%`;
      bar.append(fill);
      row.append(top, bar);
      uploadQueue.append(row);
    }
  }

  function isUploading() {
    return uploadJobs.some((job) => job.status === 'queued' || job.status === 'uploading');
  }

  function finishUploadsIfDrained() {
    if (disposed || uploadActive > 0 || isUploading()) return;
    uploading = false;
    const doneCount = uploadJobs.filter((job) => job.status === 'done').length;
    const failed = uploadJobs.filter((job) => job.status === 'error');
    uploadJobs = failed;
    renderUploadQueue();
    syncButtons();
    if (doneCount > 0) {
      showToast?.(t('files.uploadedCount', { count: doneCount }), 2500);
      void loadList(currentPath);
    }
    if (failed.length > 0) {
      const message = t('files.someUploadsFailed', { count: failed.length });
      setStatus(message, true);
      showToast?.(message, 4000);
    }
  }

  function runUploadJob(job) {
    return new Promise((resolve) => {
      if (job.status === 'cancelled' || abort.signal.aborted) {
        job.status = 'cancelled';
        resolve();
        return;
      }
      const xhr = new XMLHttpRequest();
      job.xhr = xhr;
      const cleanup = () => { job.xhr = null; };
      xhr.open('POST', '/api/files/upload');
      xhr.setRequestHeader('X-Filename', encodeURIComponent(job.file.name));
      xhr.setRequestHeader('X-Destination', 'browse');
      xhr.setRequestHeader('X-Destination-Path', encodeURIComponent(job.destPath));
      if (job.relPath) xhr.setRequestHeader('X-Relative-Path', encodeURIComponent(job.relPath));
      xhr.upload.onprogress = (event) => {
        if (!event.lengthComputable) return;
        job.loaded = event.loaded;
        job.total = event.total || job.file.size;
        renderUploadQueue();
      };
      const done = () => { cleanup(); resolve(); };
      xhr.onload = () => {
        let data = null;
        try { data = JSON.parse(xhr.responseText || '{}'); } catch {}
        if (xhr.status >= 200 && xhr.status < 300) {
          job.status = 'done';
          job.loaded = job.total = job.file.size;
        } else {
          job.status = 'error';
          let message = t('files.uploadFailed');
          try {
            if (data?.error) message = localizeError(data.error, data.code, xhr.status);
          } catch {}
          job.error = message;
        }
        done();
      };
      xhr.onerror = () => {
        if (job.cancelRequested) job.status = 'cancelled';
        else { job.status = 'error'; job.error = t('files.networkError'); }
        done();
      };
      xhr.onabort = () => {
        job.status = 'cancelled';
        done();
      };
      xhr.send(job.file);
    });
  }

  function pumpUploads() {
    if (disposed) return;
    while (uploadActive < MAX_UPLOAD_CONCURRENCY) {
      const job = uploadJobs.find((j) => j.status === 'queued');
      if (!job) break;
      job.status = 'uploading';
      uploadActive++;
      runUploadJob(job).finally(() => {
        uploadActive--;
        if (disposed) return;
        renderUploadQueue();
        pumpUploads();
        finishUploadsIfDrained();
      });
    }
    renderUploadQueue();
  }

  function enqueueUploads(files, useRelativePath) {
    if (!files.length || busy || isUploading() || disposed) return;
    const destPath = currentPath;
    uploadJobs = files.map((file) => ({
      id: ++uploadJobSeq,
      file,
      name: file.name,
      relPath: useRelativePath ? (file.webkitRelativePath || file.name) : '',
      destPath,
      loaded: 0,
      total: file.size,
      status: 'queued',
      error: '',
      xhr: null,
      cancelRequested: false,
    }));
    uploading = true;
    syncButtons();
    renderUploadQueue();
    pumpUploads();
  }

  uploadButton.onclick = () => {
    if (busy || uploading || !listing) return;
    fileInput.click();
  };

  uploadFolderButton.onclick = () => {
    if (busy || uploading || !listing) return;
    folderInput.click();
  };

  fileInput.onchange = () => {
    const files = [...(fileInput.files || [])];
    fileInput.value = '';
    enqueueUploads(files, false);
  };

  folderInput.onchange = () => {
    const files = [...(folderInput.files || [])];
    folderInput.value = '';
    enqueueUploads(files, true);
  };

  function hidePreview() {
    previewSeq++;
    previewAbort?.abort();
    previewAbort = null;
    preview.hidden = true;
    preview.replaceChildren();
  }

  async function previewEntry(entry) {
    if (!entry || entry.dir) return;
    const seq = ++previewSeq;
    previewAbort?.abort();
    previewAbort = new AbortController();
    preview.hidden = false;
    preview.replaceChildren();
    const head = el('div', null, 'fbPreviewHead');
    head.append(el('span', entry.name, 'fbPreviewName'));
    const close = makeButton(t('files.previewClose'), 'fbQBtn');
    close.onclick = hidePreview;
    head.append(close);
    const body = el('div', null, 'fbPreviewBody');
    preview.append(head, body);
    const ext = (entry.name.includes('.') ? entry.name.split('.').pop() : '').toLowerCase();
    const url = '/api/files/download?path=' + encodeURIComponent(entry.path);
    if (IMAGE_EXTS.has(ext)) {
      const img = el('img');
      img.alt = entry.name;
      img.onerror = () => {
        if (disposed || seq !== previewSeq) return;
        body.replaceChildren();
        body.textContent = t('files.previewUnavailable');
      };
      img.src = url;
      body.append(img);
      return;
    }
    if (!TEXT_EXTS.has(ext)) {
      body.textContent = t('files.previewUnavailable');
      return;
    }
    body.textContent = t('files.previewLoading');
    try {
      const response = await fetch(url, { cache: 'no-store', signal: previewAbort.signal });
      if (!response.ok) throw new Error(t('files.previewUnavailable'));
      const cap = 200 * 1024;
      const reader = response.body?.getReader?.();
      let text = '';
      if (reader) {
        const chunks = [];
        let total = 0;
        for (;;) {
          const { done, value } = await reader.read();
          if (done) break;
          chunks.push(value);
          total += value.length;
          if (total >= cap) {
            try { await reader.cancel(); } catch {}
            break;
          }
        }
        const merged = new Uint8Array(Math.min(total, cap));
        let offset = 0;
        for (const chunk of chunks) {
          if (offset >= merged.length) break;
          const part = chunk.subarray(0, Math.min(chunk.length, merged.length - offset));
          merged.set(part, offset);
          offset += part.length;
        }
        text = new TextDecoder().decode(merged);
      } else {
        text = (await response.text()).slice(0, cap);
      }
      if (disposed || seq !== previewSeq) return;
      const pre = el('pre');
      pre.textContent = text || t('files.empty');
      body.replaceChildren(pre);
    } catch (err) {
      if (disposed || seq !== previewSeq || err?.name === 'AbortError') return;
      body.textContent = t('files.previewUnavailable');
    }
  }

  function resetSearch() {
    if (searchTimer) {
      clearTimeout(searchTimer);
      searchTimer = null;
    }
    searchSeq++;
    searchInput.value = '';
    searchQuery = '';
    searchEntries = [];
    searchTruncated = false;
    displayLimit = PAGE_SIZE;
  }

  async function runSearch() {
    const q = searchInput.value.trim();
    searchQuery = q;
    const seq = ++searchSeq;
    if (!q) {
      searchEntries = [];
      searchTruncated = false;
      selectedPaths.clear();
      setStatus('');
      renderList();
      return;
    }
    displayLimit = PAGE_SIZE;
    busy = true;
    setStatus(t('files.searching'));
    syncButtons();
    try {
      const data = await api('/api/files/search?path=' + encodeURIComponent(currentPath) + '&q=' + encodeURIComponent(q),
        'GET', undefined, { signal: abort.signal });
      if (disposed || seq !== searchSeq) return;
      searchEntries = Array.isArray(data.entries) ? data.entries : [];
      searchTruncated = Boolean(data.truncated);
      selectedPaths.clear();
      setStatus(searchEntries.length ? '' : t('files.searchNoResults'));
      renderList();
    } catch (err) {
      if (disposed || seq !== searchSeq || err?.name === 'AbortError') return;
      searchEntries = [];
      setStatus(describeError(err), true);
      renderList();
    } finally {
      if (!disposed && seq === searchSeq) {
        busy = false;
        syncButtons();
      }
    }
  }
  searchInput.oninput = () => {
    if (searchTimer) clearTimeout(searchTimer);
    searchTimer = setTimeout(() => {
      searchTimer = null;
      void runSearch();
    }, 250);
  };

  function closeMenu() {
    menu.hidden = true;
  }

  function addMenuItem(label, fn, danger = false) {
    const item = makeButton(label, 'fbMenuItem' + (danger ? ' danger' : ''));
    item.setAttribute('role', 'menuitem');
    item.onclick = () => {
      closeMenu();
      fn();
    };
    menu.append(item);
  }

  function openMenu(entry, x, y, readOnly) {
    menu.replaceChildren();
    if (entry.dir) {
      addMenuItem(t('files.open'), () => openEntryDir(entry));
    } else {
      addMenuItem(t('files.download'), () => downloadEntry(entry));
      addMenuItem(t('files.preview'), () => previewEntry(entry));
    }
    if (!readOnly) {
      addMenuItem(t('files.copy'), () => stageClipboard('copy', [entry]));
      addMenuItem(t('files.cut'), () => stageClipboard('cut', [entry]));
      if (entry.dir && clipboard) addMenuItem(t('files.pasteHere'), () => { void pasteInto(entry.path); });
      addMenuItem(t('files.rename'), () => renameEntry(entry));
      addMenuItem(t('files.delete'), () => deleteEntry(entry), true);
    }
    menu.hidden = false;
    menu.style.left = '0px';
    menu.style.top = '0px';
    const rect = menu.getBoundingClientRect();
    const left = Math.max(8, Math.min(x, window.innerWidth - rect.width - 8));
    const top = Math.max(8, Math.min(y, window.innerHeight - rect.height - 8));
    menu.style.left = left + 'px';
    menu.style.top = top + 'px';
  }

  function onDocPointerDown(event) {
    if (!menu.hidden && !menu.contains(event.target)) closeMenu();
  }
  function onDocKeyDown(event) {
    if (event.key === 'Escape' && !menu.hidden) {
      event.preventDefault();
      event.stopPropagation();
      closeMenu();
    }
  }
  document.addEventListener('pointerdown', onDocPointerDown, true);
  document.addEventListener('keydown', onDocKeyDown, true);
  window.addEventListener('scroll', closeMenu, true);

  upButton.onclick = () => {
    if (busy || uploading || !listing?.parent) return;
    loadList(listing.parent);
  };
  refreshButton.onclick = () => {
    if (busy || uploading) return;
    loadList(currentPath);
  };
  homeButton.onclick = () => {
    if (busy || uploading || !home) return;
    loadList(home);
  };

  function dispose() {
    if (disposed) return;
    disposed = true;
    abort.abort();
    if (searchTimer) clearTimeout(searchTimer);
    previewAbort?.abort();
    document.removeEventListener('pointerdown', onDocPointerDown, true);
    document.removeEventListener('keydown', onDocKeyDown, true);
    window.removeEventListener('scroll', closeMenu, true);
    for (const job of uploadJobs) {
      job.cancelRequested = true;
      try { job.xhr?.abort(); } catch {}
    }
    uploadJobs = [];
    fileInput.value = '';
    folderInput.value = '';
  }

  syncButtons();
  void init();
  return { dispose };
}
