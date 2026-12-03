// Production receive/render functions with an in-memory DOM port; no browser or OS clipboard.
const { test } = require('node:test');
const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const vm = require('node:vm');

function harness() {
  class Element {
    constructor(id = '') { this.id = id; this.hidden = id.startsWith('modal-'); this.value = ''; this.dataset = {}; this.writes = 0; this._text = ''; this._html = ''; this.children = []; this.attrs = {}; this.classList = { toggle() {}, add() {}, remove() {} }; }
    get textContent() { return this._text; } set textContent(v) { this._text = v; this.writes++; }
    get innerHTML() { return this._html; } set innerHTML(v) { this._html = v; this.writes++; }
    setAttribute(k, v) { this.attrs[k] = v; } getAttribute(k) { return this.attrs[k]; } removeAttribute(k) { delete this.attrs[k]; }
    addEventListener() {} replaceChildren(...nodes) { this.children = nodes; this.writes++; }
  }
  const nodes = new Map(), el = id => { if (!nodes.has(id)) nodes.set(id, new Element(id)); return nodes.get(id); };
  const document = { querySelector: selector => selector.startsWith('#') ? el(selector.slice(1)) : null, querySelectorAll: () => [], getElementById: el, createElement: () => new Element(), createTextNode: text => ({ textContent: text }), addEventListener() {}, documentElement: { dataset: {} }, body: new Element('body') };
  const window = { ipc: { postMessage() {} } };
  const context = vm.createContext({ window, document, HTMLElement: Element, TextEncoder, setTimeout: () => 1, clearTimeout() {}, console });
  vm.runInContext(readFileSync(require.resolve('./app.js'), 'utf8'), context);
  const clipboard = { on: true, status: 'text', summary: 'synthetic', preview: 'first', count: 5, truncated: false, revision: 1, session: 'new', syncAvailable: true };
  const state = { connected: false, trusted: false, serverReady: true, peer: 'synthetic', fingerprint: '', address: 'loopback', latencies: [], pending: null, issue: null, pair: { open: false, qr: '', uri: '', stage: 'idle' }, clipboard };
  window.LumiLink.receive({ kind: 'snapshot', state });
  return { el, clipboard, receive: window.LumiLink.receive, nodes };
}
test('clipboard-only update preserves unrelated DOM', () => {
  const h = harness();
  const counts = new Map([...h.nodes].filter(([id]) => !id.startsWith('clip') && !id.startsWith('btnClip') && id !== 'btnCopyClip').map(([id, el]) => [id, el.writes]));
  h.receive({ kind: 'clipboard', session: 'new', clipboard: { ...h.clipboard, preview: 'latest', revision: 2 } });
  assert.equal(h.el('clipText').textContent, 'latest');
  for (const [id, count] of counts) assert.equal(h.el(id).writes, count, `unrelated element ${id} changed`);
});
test('duplicate clipboard notification leaves text and badge nodes intact', () => {
  const h = harness(); const textWrites = h.el('clipText').writes, badgeWrites = h.el('clipBadge').writes, buttonWrites = h.el('btnClipToggle').writes;
  for (let i = 0; i < 100; i++) h.receive({ kind: 'clipboard', session: 'new', clipboard: { ...h.clipboard } });
  assert.equal(h.el('clipText').writes, textWrites); assert.equal(h.el('clipBadge').writes, badgeWrites); assert.equal(h.el('btnClipToggle').writes, buttonWrites);
});
test('old-session clipboard event cannot replace current snapshot', () => {
  const h = harness(); h.receive({ kind: 'clipboard', session: 'old', clipboard: { ...h.clipboard, preview: 'stale', session: 'old' } }); assert.equal(h.el('clipText').textContent, 'first');
});
