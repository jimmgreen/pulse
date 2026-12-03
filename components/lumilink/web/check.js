// Only executed by the explicit --webview-check hidden, isolated preview host.
(async () => {
  let assertions = 0;
  const assert = (condition, message) => { if (!condition) throw new Error(message); assertions++; };
  try {
    assert(Boolean(window.LumiLink), 'frontend initialized');
    assert(document.querySelector('.brand-name').textContent === 'LumiLink', 'brand name');
    const logo = document.querySelector('.brand-icon'); await logo.decode(); assert(logo.naturalWidth === 256, 'embedded application icon');
    assert(!document.querySelector('.intro-main,.brand-sub,.about-strip,.page-foot'), 'removed reference sections');
    assert(document.querySelector('[data-open="modal-help"]'), 'separate connection guide');
    for (const id of ['modal-device','modal-pair','modal-help','modal-confirm','modal-error','modal-fp','modal-clip','modal-rtt','modal-revoke']) {
      const modal = document.getElementById(id); assert(modal?.getAttribute('role') === 'dialog', `${id} dialog`); assert(modal.querySelector('.modal-card') && modal.querySelector('.modal-actions'), `${id} structure`);
    }
    assert(getComputedStyle(document.documentElement).colorScheme === 'light', 'fixed light appearance');
    assert(!document.getAnimations().some(animation => animation.effect?.getTiming().iterations === Infinity), 'no idle animation');
    assert(!document.querySelector('script[src],link[rel="stylesheet"],iframe'), 'embedded content');
    assert(document.querySelector('meta[http-equiv="Content-Security-Policy"]').content.includes("connect-src 'none'"), 'page cannot fetch network resources');
    assert(document.querySelectorAll('canvas').length === 0, 'demo QR removed');
    assert(document.getElementById('btnMeasure'), 'explicit RTT action');
    assert(document.getElementById('previewTools').hidden === false, 'preview labeled');
    assert(document.getElementById('clipText').textContent.includes('示例'), 'synthetic clipboard');
    assert(document.documentElement.scrollWidth <= document.documentElement.clientWidth, 'no horizontal overflow');
    assert(document.querySelector('.card-icon use').getBBox().width > 0, 'inline SVG icon rendered');
    // Exercise our own IPC contract against the isolated preview backend. These are
    // synthetic application messages, not mouse/keyboard injection or desktop control.
    let id = 100000;
    const send = command => window.ipc.postMessage(JSON.stringify({ id: ++id, command }));
    const waitFor = async (condition, message) => {
      const until = Date.now() + 5000;
      while (!condition()) { if (Date.now() > until) throw new Error(message); await new Promise(resolve => setTimeout(resolve, 10)); }
      assert(true, message);
    };
    send({ action: 'preview', screen: 'connected' });
    await waitFor(() => document.getElementById('statusText').textContent.includes('已安全连接'), 'connected state reaches DOM');
    document.getElementById('btnDevice').click();
    assert(!document.getElementById('modal-device').hidden, 'device dialog accessible');
    document.getElementById('btnRtt').click();
    send({ action: 'ping' });
    await waitFor(() => document.getElementById('rttLast').textContent === '8 ms', 'RTT bridge');
    document.querySelector('#modal-rtt [data-close]').click();
    assert(document.activeElement.id === 'btnDevice', 'diagnostics restore workbench opener');
    send({ action: 'toggle_clipboard' }); await waitFor(() => document.getElementById('clipText').textContent === '双向同步已暂停', 'pause clears old clipboard text');
    send({ action: 'toggle_clipboard' }); await waitFor(() => document.getElementById('clipText').textContent.includes('示例'), 'resume uses synthetic text');
    send({ action: 'preview', screen: 'confirm' }); await waitFor(() => !document.getElementById('modal-confirm').hidden, 'pair confirmation page');
    send({ action: 'confirm_pairing', accept: true }); await waitFor(() => document.getElementById('modal-confirm').hidden && document.getElementById('statusText').textContent.includes('已安全连接'), 'explicit pair confirmation bridge');
    send({ action: 'preview', screen: 'error' }); await waitFor(() => !document.getElementById('modal-error').hidden, 'error page');
    send({ action: 'dismiss_error' }); await waitFor(() => document.getElementById('modal-error').hidden, 'error dismissal');
    window.ipc.postMessage(JSON.stringify({ check: true, assertions }));
  } catch (error) { window.ipc.postMessage(JSON.stringify({ check: false, assertions, error: String(error.message) })); }
})();
