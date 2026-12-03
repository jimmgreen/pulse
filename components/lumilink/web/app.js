/* LumiLink desktop UI. Rust owns connection, trust and clipboard state. */
(() => {
  'use strict';
  const groupFingerprint = value => (String(value).toUpperCase().match(/.{1,4}/g) || []).join(' ');
  const fingerprintLines = value => (String(value).match(/.{1,16}/g) || []).map(groupFingerprint).join('\n');
  if (typeof module !== 'undefined' && module.exports) module.exports = { groupFingerprint, fingerprintLines };
  if (typeof document === 'undefined') return;

  const $ = selector => document.querySelector(selector);
  const $$ = selector => Array.from(document.querySelectorAll(selector));
  const icon = name => `<svg class="ic" aria-hidden="true"><use href="#i-${name}"/></svg>`;
  const text = (selector, value) => { const el = $(selector), words = String(value ?? ''); if (el && el.textContent !== words) el.textContent = words; };
  const renderedMarkup = new WeakMap();
  const replaceMarkup = (selector, markup) => { const el = $(selector); if (renderedMarkup.get(el) !== markup) { el.innerHTML = markup; renderedMarkup.set(el, markup); } };
  const disabled = (selector, value) => { const el = $(selector); if (el) { el.disabled = value; el.setAttribute('aria-disabled', String(value)); } };
  const renderedBadges = new WeakMap();
  const badge = (selector, words, tone = '') => { const el = $(selector), key = `${tone}\0${words}`; if (renderedBadges.get(el) !== key) { el.className = `badge ${tone}`; el.replaceChildren(Object.assign(document.createElement('span'), { className: 'dot' }), document.createTextNode(words)); renderedBadges.set(el, key); } };
  let state = null;
  let lastFocus = null;
  let seq = 0;
  let shownIssue = '';
  let shownPending = '';
  let clipRevision = -1;
  let fullClipRun = 0;
  const fileRows = new Map();
  const fileBusy = new Set();
  const pending = new Map();
  const native = Boolean(window.ipc && typeof window.ipc.postMessage === 'function');

  function request(action, values = {}) {
    if (!native) return Promise.reject(new Error('请在 LumiLink 桌面应用中执行此操作'));
    if (pending.size >= 16) return Promise.reject(new Error('操作较多，请稍后重试'));
    const id = ++seq;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => { pending.delete(id); reject(new Error('应用暂未响应，请稍后重试')); }, 12000);
      pending.set(id, { resolve, reject, timer });
      try { window.ipc.postMessage(JSON.stringify({ id, command: { action, ...values } })); }
      catch { clearTimeout(timer); pending.delete(id); reject(new Error('无法向应用发送操作')); }
    });
  }
  async function run(action, values, success) {
    try { const result = await request(action, values); if (success) toast(success, 'ok'); return result; }
    catch (error) { toast(error.message, 'warn'); return null; }
  }
  function toast(message, tone = 'info') {
    const holder = $('#toasts'); while (holder.children.length >= 3) holder.firstElementChild.remove();
    const item = document.createElement('div'); item.className = `toast ${tone}`;
    item.innerHTML = icon(tone === 'warn' ? 'alert' : tone === 'ok' ? 'check' : 'spark');
    item.appendChild(Object.assign(document.createElement('span'), { textContent: message })); holder.appendChild(item);
    setTimeout(() => { item.classList.add('out'); setTimeout(() => item.remove(), 260); }, 3400);
  }
  const canFocus = el => el instanceof HTMLElement && el.isConnected && el.getClientRects().length > 0 && !el.matches(':disabled') && !el.closest('[hidden],[inert]') && getComputedStyle(el).visibility !== 'hidden' && (el.tabIndex >= 0 || el.hasAttribute('tabindex'));
  function closeModal(modal, { notify = true, restoreFocus = true, focusTarget = null } = {}) {
    if (!modal || modal.hidden) return;
    modal.hidden = true;
    if (notify && modal.id === 'modal-confirm' && state?.pending) void run('confirm_pairing', { accept: false });
    if (notify && modal.id === 'modal-pair' && state?.pair?.open) void run('close_pairing');
    if (notify && modal.id === 'modal-error' && state?.issue) void run('dismiss_error');
    if (!document.querySelector('.modal:not([hidden])')) {
      document.body.classList.remove('is-locked-scroll');
      if (restoreFocus) [focusTarget, lastFocus, $('#btnChooseFiles'), $('#btnConnect'), $('#btnDevice')].find(canFocus)?.focus();
    }
  }
  function openModal(id, opener) {
    const modal = document.getElementById(id); if (!modal) return;
    if (state?.pending && id !== 'modal-confirm') { toast('请先确认或拒绝当前手机', 'info'); return; }
    const origin = opener || document.activeElement;
    if (!origin?.closest('.modal') && canFocus(origin)) lastFocus = origin;
    // Leaving the error page for help/pairing still counts as acknowledging it; otherwise the
    // same issue would stay set and an identical later error could never reopen the dialog.
    $$('.modal:not([hidden])').forEach(el => closeModal(el, { notify: el.id === 'modal-error' && id !== 'modal-error', restoreFocus: false }));
    modal.hidden = false; document.body.classList.add('is-locked-scroll');
    if (id === 'modal-clip') void loadFullClipboard();
    if (id === 'modal-rtt') renderRTT();
    const card = modal.querySelector('.modal-card'); if (card) card.focus({ preventScroll: true });
  }
  function renderConnection() {
    const on = state.connected, paired = state.trusted;
    const status = on ? '已安全连接' : !state.serverReady ? '连接服务暂未就绪' : state.connectionNotice || (paired ? '等待手机重连' : '等待扫码配对');
    $('#statusPill').classList.toggle('ok', on);
    const link = on ? 'on' : paired ? 'paired' : 'off';
    if (document.body.dataset.link !== link) document.body.dataset.link = link;
    text('#statusText', status);
    text('#phoneName', paired || on ? state.peer : '尚未连接手机');
    $('#btnConnect').hidden = on;
    replaceMarkup('#btnConnect', icon(paired ? 'sync' : 'qr') + (paired ? '连接方式' : '连接手机'));
    text('#trustDevice', paired ? state.peer : '尚未配对');
    text('#trustState', status);
    disabled('#btnDisconnect', !on); disabled('#btnRevoke', !paired);
    text('#revokeDeviceTitle', `${state.peer}需要重新扫码`);
    $$('[data-value="address"]').forEach(el => { if (el.textContent !== state.address) el.textContent = state.address; });
    text('#fingerprintFull', fingerprintLines(state.fingerprint) || '身份未载入');
  }
  function renderClipboard() {
    const c = state.clipboard;
    text('#clipText', c.preview || c.summary); text('#clipModalCount', `${c.count} 字${c.truncated ? ' · 已截取' : ''}`);
    text('#clipTime', c.preview ? c.summary : '');
    text('#clipCount', c.status === 'text' && c.count ? `${c.count} 字${c.truncated ? ' · 已截取' : ''}` : '');
    badge('#clipBadge', !c.on ? '同步已暂停' : c.status === 'error' ? '读取暂不可用' : state.preview ? '示例文本' : state.connected && c.syncAvailable ? '双向同步' : '本机读取', !c.on || c.status === 'error' ? 'warn' : 'ok');
    replaceMarkup('#btnClipToggle', icon(c.on ? 'pause' : 'play') + (c.on ? '暂停同步' : '恢复同步'));
    $('#btnClipToggle').setAttribute('aria-pressed', String(!c.on)); $('#clipCard').classList.toggle('is-paused', !c.on);
    disabled('#btnCopyClip', c.status !== 'text');
    if (!c.on || c.status !== 'text') { fullClipRun++; text('#clipModalText', c.summary); }
    else if (!$('#modal-clip').hidden && clipRevision !== c.revision) void loadFullClipboard();
    clipRevision = c.revision;
  }
  const fileStates = { queued: '排队中', offered: '等待接收确认', waiting: '等待对端确认', connecting: '正在建立传输', transferring: '传输中', verifying: '校验与保存中', completed: '已校验保存', cancelled: '已取消', rejected: '已拒绝', failed: '传输失败', unconfirmed: '尚未确认保存' };
  const fileTerminal = new Set(['completed', 'cancelled', 'rejected', 'failed', 'unconfirmed']);
  const isReceiveOffer = task => task.direction === 'receive' && task.state === 'offered';
  function fileSize(value) {
    if (value == null) return '大小未知（最多 1 GiB）';
    if (value < 1024) return `${value} B`;
    const power = Math.min(4, Math.floor(Math.log(value) / Math.log(1024)));
    return `${(value / 1024 ** power).toFixed(power === 1 ? 0 : 1)} ${['B', 'KiB', 'MiB', 'GiB', 'TiB'][power]}`;
  }
  function fileActions(task) {
    if (!state?.connected || !state.files?.supported) return [];
    if (isReceiveOffer(task)) return ['accept', 'reject'];
    if (task.direction === 'send' && ['failed', 'unconfirmed'].includes(task.state)) return ['retry'];
    return fileTerminal.has(task.state) ? [] : ['cancel'];
  }
  function renderFiles() {
    const files = state.files || { session: null, supported: false, tasks: [] };
    const available = state.connected && files.supported;
    disabled('#btnChooseFiles', !available);
    const tasks = (files.tasks || []).slice(0, 72);
    const running = tasks.filter(task => ['connecting', 'transferring', 'verifying'].includes(task.state)).length;
    const offers = available ? tasks.filter(isReceiveOffer).length : 0;
    let label = '可发送';
    if (!state.connected) label = '等待连接';
    else if (!files.supported) label = '需要更新手机';
    else if (offers) label = `${offers} 项待接收`;
    else if (running) label = `${running} 项传输中`;
    badge('#fileBadge', label, offers ? 'warn' : available ? 'ok' : '');
    const summary = state.preview ? '界面审阅 · 不访问真实文件' : !state.connected ? '连接手机后即可发送文件' : !files.supported ? '双端更新至 1.0.0 后使用文件快传' : offers ? `收到 ${offers} 项文件，请选择保存位置` : '';
    text('#fileSummary', summary); $('#fileSummary').hidden = !summary;
    const offerList = $('#fileOffers');
    const transferList = $('#fileTransfers');
    const wanted = new Set(tasks.map(task => task.id));
    for (const [id, row] of fileRows) if (!wanted.has(id)) { row.remove(); fileRows.delete(id); }
    let offerIndex = 0;
    let transferIndex = 0;
    for (const task of tasks) {
      const pending = available && isReceiveOffer(task);
      const holder = pending ? offerList : transferList;
      const index = pending ? offerIndex++ : transferIndex++;
      let row = fileRows.get(task.id);
      if (!row) {
        row = document.createElement('article'); row.className = 'file-task'; row.setAttribute('role', 'listitem');
        row.innerHTML = `<span class="file-glyph" aria-hidden="true">${icon(task.direction === 'receive' ? 'download' : 'upload')}</span><div class="file-info"><div class="file-line"><strong class="file-name"></strong><span class="file-pct"></span></div><p class="file-detail"></p><progress class="file-progress"></progress></div><div class="file-actions"></div>`;
        fileRows.set(task.id, row);
      }
      if (holder.children[index] !== row) holder.insertBefore(row, holder.children[index] || null);
      if (row.dataset.state !== task.state) row.dataset.state = task.state;
      const name = row.querySelector('.file-name'), detail = row.querySelector('.file-detail'), progress = row.querySelector('progress'), actions = row.querySelector('.file-actions'), percent = row.querySelector('.file-pct');
      if (name.textContent !== task.name) { name.textContent = task.name; name.title = task.name; }
      const status = fileStates[task.state] || '状态更新中';
      const words = pending ? `手机发来 · ${fileSize(task.size)}`
        : `${task.direction === 'receive' ? '接收' : '发送'} · ${status} · ${fileSize(task.size)}${task.detail ? ` · ${task.detail}` : ''}${task.path ? `\n${task.path}` : ''}`;
      if (detail.textContent !== words) detail.textContent = words;
      const active = ['connecting', 'transferring', 'verifying'].includes(task.state);
      progress.hidden = !active;
      if (active) {
        const maximum = Math.max(1, task.size || task.bytes || 1);
        if (progress.max !== maximum) progress.max = maximum;
        if (task.size == null && task.state !== 'verifying') progress.removeAttribute('value');
        else if (progress.value !== task.bytes) progress.value = task.bytes;
        progress.setAttribute('aria-label', `${task.name}，${status}，已传输 ${fileSize(task.bytes)}`);
      }
      const share = active && task.size ? `${Math.min(100, Math.floor(task.bytes / task.size * 100))}%` : '';
      if (percent.textContent !== share) percent.textContent = share;
      const allowed = fileActions(task), key = allowed.join(',');
      if (actions.dataset.key !== key) {
        actions.dataset.key = key; actions.replaceChildren();
        for (const action of allowed) {
          const button = document.createElement('button');
          button.type = 'button';
          button.className = action === 'accept' ? 'btn btn-primary' : 'btn btn-sm btn-ghost';
          button.dataset.fileAction = action; button.dataset.fileId = task.id;
          button.textContent = { accept: '接收并保存', reject: '拒绝', cancel: '取消', retry: '重试' }[action];
          button.setAttribute('aria-label', `${button.textContent}：${task.name}`); actions.append(button);
        }
      }
      for (const button of actions.children) button.disabled = fileBusy.has(task.id);
    }
  }
  async function loadFullClipboard() {
    const runId = ++fullClipRun;
    if (!state?.clipboard.on || state.clipboard.status !== 'text') { text('#clipModalText', state?.clipboard.summary || '暂无文本'); return; }
    text('#clipModalText', '正在读取当前文本…');
    try { const result = await request('clipboard_full'); if (runId === fullClipRun && !$('#modal-clip').hidden) text('#clipModalText', result.text || '暂无文本'); }
    catch (error) { if (runId === fullClipRun) text('#clipModalText', error.message); }
  }
  function renderRTT() {
    const samples = state?.latencies || [];
    for (const [id, value] of [['Last', samples.at(-1)], ['Avg', samples.length ? Math.round(samples.reduce((a, b) => a + b, 0) / samples.length) : null], ['Min', samples.length ? Math.min(...samples) : null], ['Max', samples.length ? Math.max(...samples) : null]]) text(`#rtt${id}`, value == null ? '--' : `${value} ms`);
    const top = Math.max(60, ...samples);
    replaceMarkup('#rttChart', samples.length ? samples.map(value => `<div class="bar" style="height:${18 + value / top * 78}%" title="${value} ms"></div>`).join('') : `<div class="chart-empty">${icon('clock')}<span>连接后点击测量一次</span></div>`);
    disabled('#btnMeasure', !state?.connected);
  }
  function renderScore() {
    const s = state.score || { available: false, supported: true, state: 'idle', capture: 'live', width: 0, height: 0, notice: null, hotkey: false, resumable: false };
    const active = s.state !== 'idle';
    const size = s.width && s.height ? ` · ${s.width}×${s.height}` : '';
    let label = '未投屏', tone = '', status = s.notice || '播放视频时框选谱面，手机会自动打开谱架页';
    if (state.preview) { label = '示例'; status = '界面审阅 · 不会捕获屏幕'; }
    else if (!state.connected) { label = '等待连接'; status = '连接手机后可用'; }
    else if (!s.supported) { label = '需要更新手机'; tone = 'warn'; status = '手机需升级到 LumiLink 1.2.0 才能投屏'; }
    else if (s.state === 'waiting') { label = '等待手机'; tone = 'warn'; status = `已发送到手机，请让 LumiLink 保持在前台${size}`; }
    else if (s.state === 'streaming' && s.capture === 'covered') { label = '已暂停'; tone = 'warn'; status = '谱面区域被其他窗口遮挡，移开后自动继续'; }
    else if (s.state === 'streaming' && s.capture === 'minimized') { label = '已暂停'; tone = 'warn'; status = '视频窗口已最小化，恢复后自动继续'; }
    else if (s.state === 'streaming') { label = '投屏中'; tone = 'ok'; status = `正在投屏到手机${size}`; }
    badge('#scoreBadge', label, tone);
    text('#scoreStatus', status);
    $('#scoreCard').classList.toggle('score-card-warn', tone === 'warn');
    // The real app reports whether the global shortcut was registered; previews keep the default hint.
    const noHotkey = !state.preview && native && state.score && !s.hotkey;
    $('#scoreHint').hidden = noHotkey; $('#scoreHintNoKey').hidden = !noHotkey;
    disabled('#btnScoreSelect', !s.available);
    $('#btnScoreStop').hidden = !active;
    $('#btnScoreResume').hidden = active || !s.available || !s.resumable;
  }
  function renderPair() {
    const pair = state.pair; const ready = pair.open;
    const image = $('#qrImage'); image.hidden = !ready; $('#qrPlaceholder').hidden = ready;
    if (ready && image.getAttribute('src') !== pair.qr) image.src = pair.qr;
    if (!ready) image.removeAttribute('src');
    text('#qrNote', state.preview ? '界面审阅示例 · 不用于真实配对' : state.trusted ? '已信任手机无需重新扫码' : '二维码在 5 分钟内有效');
    text('#pairLede', state.trusted ? '请打开已配对手机上的 LumiLink，选择重新连接这台电脑。更换手机需先撤销旧信任。' : '手机与电脑连接同一 Wi-Fi，开启配对后用手机应用扫码。');
    $('#pairStatus').className = `pair-status${state.connected ? ' ok' : ''}`;
    $('#pairStatus').innerHTML = '<span class="dot"></span>' + (state.connected ? '当前已安全连接' : pair.stage === 'waiting' ? '已确认，正在等待安全连接…' : ready ? '等待手机扫码，随后在电脑确认' : state.trusted ? '等待已信任手机重新连接' : '等待开启配对');
    text('#pairUri', pair.uri || '尚未开启配对'); disabled('#btnCopyPair', !ready);
    $('#btnOpenPair').innerHTML = icon('qr') + (ready ? '重新生成二维码' : '开启配对');
    disabled('#btnOpenPair', state.trusted || !state.serverReady || pair.stage !== 'idle');
  }
  function applySnapshot(value) {
    const justConnected = Boolean(value.connected && !state?.connected);
    state = value; state.files ||= { session: null, supported: false, tasks: [] }; $('#previewTools').hidden = !state.preview;
    renderConnection(); renderClipboard(); renderFiles(); renderScore(); renderPair(); if (!$('#modal-rtt').hidden) renderRTT();
    if (state.pending) {
      text('#confirmName', state.pending.name); text('#confirmFingerprint', groupFingerprint(state.pending.fingerprint));
      const key = `${state.pending.name}:${state.pending.fingerprint}`;
      if (shownPending !== key) { shownPending = key; openModal('modal-confirm'); }
    } else { shownPending = ''; closeModal($('#modal-confirm'), { notify: false, focusTarget: justConnected ? $('#btnChooseFiles') : null }); }
    if (state.issue && !state.pending) {
      const key = JSON.stringify(state.issue);
      text('#errorTitle', state.issue.title); text('#errorBody', state.issue.body); text('#errorDetailText', state.issue.details);
      $('#errorDetails').hidden = !state.issue.details;
      if (key !== shownIssue) { shownIssue = key; openModal('modal-error'); }
    } else { shownIssue = ''; if (!state.issue) closeModal($('#modal-error'), { notify: false, focusTarget: justConnected ? $('#btnChooseFiles') : null }); }
    if (justConnected) closeModal($('#modal-pair'), { notify: false, focusTarget: $('#btnChooseFiles') });
  }
  window.LumiLink = Object.freeze({
    receive(message) {
      if (message.kind === 'snapshot') applySnapshot(message.state);
      else if (message.kind === 'clipboard' && state && message.session === (state.clipboard.session ?? null)) { state.clipboard = message.clipboard; renderClipboard(); }
      else if (message.kind === 'files' && state && message.session === state.files.session && message.files.session === message.session) { state.files = message.files; renderFiles(); }
      else if (message.kind === 'file_notice') toast(message.text, 'warn');
      else if (message.kind === 'reply') {
        const task = pending.get(message.id); if (!task) return;
        clearTimeout(task.timer); pending.delete(message.id);
        if (message.ok) task.resolve(message.data || {}); else task.reject(new Error(message.error || '操作暂未完成'));
      }
    }
  });
  $('#btnConnect').addEventListener('click', event => openModal('modal-pair', event.currentTarget));
  $('#btnOpenPair').addEventListener('click', () => run('open_pairing'));
  $('#btnClipToggle').addEventListener('click', () => run('toggle_clipboard'));
  $('#btnChooseFiles').addEventListener('click', () => { if (state?.connected && state.files?.supported) void run('pick_files'); });
  $('#btnClipRead').addEventListener('click', () => run('refresh_clipboard'));
  $('#btnScoreSelect').addEventListener('click', () => { if (state?.score?.available) void run('score_select'); });
  $('#btnScoreStop').addEventListener('click', () => run('score_stop'));
  $('#btnScoreResume').addEventListener('click', () => run('score_resume'));
  $('#btnCopyClip').addEventListener('click', () => run('copy', { target: 'clipboard' }, state?.preview ? '示例操作 · 未写入系统剪贴板' : '已复制文本'));
  $('#btnCopyFp').addEventListener('click', () => run('copy', { target: 'fingerprint' }, state?.preview ? '示例操作 · 未写入系统剪贴板' : '已复制指纹'));
  $('#btnRtt').addEventListener('click', event => openModal('modal-rtt', event.currentTarget));
  $('#btnMeasure').addEventListener('click', () => run('ping'));
  $('#btnDisconnect').addEventListener('click', () => run('disconnect'));
  $('#btnRevoke').addEventListener('click', event => openModal('modal-revoke', event.currentTarget));
  $('#btnRevokeConfirm').addEventListener('click', async () => { if (await run('revoke')) closeModal($('#modal-revoke'), { notify: false }); });
  for (const [id, accept] of [['btnAllow', true], ['btnDeny', false]]) document.getElementById(id).addEventListener('click', async () => {
    disabled('#btnAllow', true); disabled('#btnDeny', true);
    const result = await run('confirm_pairing', { accept });
    if (result) { closeModal($('#modal-confirm'), { notify: false }); if (accept && !state?.connected) openModal('modal-pair'); }
    disabled('#btnAllow', false); disabled('#btnDeny', false);
  });
  document.addEventListener('click', event => {
    const fileButton = event.target.closest('[data-file-action]');
    if (fileButton) {
      const id = fileButton.dataset.fileId, action = fileButton.dataset.fileAction;
      const task = state?.files?.tasks.find(task => task.id === id);
      if (task && fileActions(task).includes(action) && !fileBusy.has(id)) {
        fileBusy.add(id); renderFiles();
        void run(`file_${action}`, { id, session: state.files.session }).finally(() => { fileBusy.delete(id); renderFiles(); });
      }
      return;
    }
    const preview = event.target.closest('[data-preview]'); if (preview) { void run('preview', { screen: preview.dataset.preview }); return; }
    const opener = event.target.closest('[data-open]'); if (opener) { event.preventDefault(); openModal(opener.dataset.open, opener); return; }
    const closer = event.target.closest('[data-close]'); if (closer) { closeModal(closer.closest('.modal')); return; }
    const copier = event.target.closest('[data-copy]'); if (copier) { void run('copy', { target: copier.dataset.copy }, state?.preview ? '示例操作 · 未写入系统剪贴板' : '已复制'); return; }
    if (event.target.closest('.brand')) event.preventDefault();
  });
  document.addEventListener('keydown', event => {
    const modal = document.querySelector('.modal:not([hidden])'); if (!modal) return;
    if (event.key === 'Escape') { event.preventDefault(); closeModal(modal); }
    if (event.key === 'Tab') {
      const items = Array.from(modal.querySelectorAll('button:not([disabled]),textarea,summary,[tabindex="0"]')).filter(el => el.getClientRects().length);
      if (!items.length) return;
      const first = items[0], last = items.at(-1);
      if (event.shiftKey && (document.activeElement === first || document.activeElement === modal.querySelector('.modal-card'))) { event.preventDefault(); last.focus(); }
      else if (!event.shiftKey && (document.activeElement === last || !modal.contains(document.activeElement))) { event.preventDefault(); first.focus(); }
    }
  });
  if (native) void run('ready');
  else { text('#statusText', '页面预览'); toast('当前为静态页面，真实功能请使用 LumiLink 桌面应用', 'info'); }
})();
