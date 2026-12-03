import assert from 'node:assert/strict';
import { createHash, randomBytes, randomUUID } from 'node:crypto';
import { spawn, spawnSync } from 'node:child_process';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import tls from 'node:tls';
import { once } from 'node:events';
import { setTimeout as delay } from 'node:timers/promises';

const helper = path.resolve(process.argv[2] || '');
assert(fs.statSync(helper).isFile(), 'Pass the isolated LumiLink helper path');
const openssl = process.argv[3] || 'openssl';
const tempParent = fs.realpathSync(os.tmpdir());
const fixture = fs.mkdtempSync(path.join(tempParent, 'pulse-link-interop-'));
const state = path.join(fixture, 'state');
const certPath = path.join(fixture, 'synthetic-cert.pem');
const keyPath = path.join(fixture, 'synthetic-key.pem');
const digest = data => createHash('sha256').update(data).digest('hex');
let requestId = 0;

function frame(value, littleEndian = false) {
  const body = Buffer.from(JSON.stringify(value));
  const prefix = Buffer.alloc(4);
  if (littleEndian) prefix.writeUInt32LE(body.length);
  else prefix.writeUInt32BE(body.length);
  return Buffer.concat([prefix, body]);
}

async function until(read, predicate) {
  const deadline = Date.now() + 8000;
  let lastError;
  do {
    try {
      const value = await read();
      if (predicate(value)) return value;
    } catch (error) {
      lastError = error;
    }
    await delay(40);
  } while (Date.now() < deadline);
  throw new Error('Timed out waiting for the isolated helper', { cause: lastError });
}

function rpc(pipe, command) {
  const id = ++requestId;
  return new Promise((resolve, reject) => {
    const stream = net.createConnection(pipe);
    stream.setTimeout(2500, () => stream.destroy(new Error('Pipe response timed out')));
    stream.once('error', reject);
    stream.once('end', () => reject(new Error('Pipe closed before replying')));
    stream.once('connect', () => stream.write(frame({ version: 1, id, command }, true)));
    let data = Buffer.alloc(0);
    stream.on('data', chunk => {
      try {
        data = Buffer.concat([data, chunk]);
        if (data.length < 4) return;
        const length = data.readUInt32LE();
        assert(length > 0 && length <= 512 * 1024);
        if (data.length < length + 4) return;
        assert.equal(data.length, length + 4);
        const reply = JSON.parse(data.subarray(4).toString('utf8'));
        assert.equal(reply.version, 1);
        assert.equal(reply.id, id);
        stream.destroy();
        resolve(reply);
      } catch (error) {
        stream.destroy();
        reject(error);
      }
    });
  });
}

function start(port, existing = false) {
  const pipe = '\\\\.\\pipe\\Pulse.LumiLink.' + randomUUID();
  const args = [
    '--pulse-host', '--pulse-pipe', pipe, '--pulse-client', process.execPath,
    '--pulse-test', '--state', state, '--bind', '127.0.0.1', '--port', String(port),
  ];
  if (existing) args.push('--pulse-existing-state');
  const child = spawn(helper, args, { windowsHide: true, stdio: ['ignore', 'ignore', 'pipe'] });
  const ended = once(child, 'exit');
  let diagnostics = '';
  child.stderr.setEncoding('utf8').on('data', chunk => {
    diagnostics = (diagnostics + chunk).slice(-4000);
  });
  async function call(action, fields = {}) {
    const reply = await rpc(pipe, { action, ...fields });
    assert(reply.ok, action + ' failed: ' + reply.error);
    return reply.data ?? {};
  }
  async function ready() {
    try {
      return await until(() => call('snapshot'), result => result.serverReady === true);
    } catch (error) {
      throw new Error('Helper startup failed. ' + diagnostics, { cause: error });
    }
  }
  async function stop() {
    if (child.exitCode !== null || child.signalCode !== null) return;
    try {
      await call('shutdown');
      const result = await Promise.race([ended, delay(5000).then(() => null)]);
      assert(result && result[0] === 0, 'Helper did not exit normally');
    } finally {
      if (child.exitCode === null && child.signalCode === null) {
        child.kill();
        await ended;
      }
    }
  }
  return { pipe, call, ready, stop };
}

async function bindPort() {
  const reservation = net.createServer();
  reservation.listen(0, '127.0.0.1');
  await once(reservation, 'listening');
  const port = reservation.address().port;
  await new Promise((resolve, reject) => reservation.close(error => error ? reject(error) : resolve()));
  return port;
}

async function openChannel(port, fingerprint) {
  // The fixture uses a self-signed PC certificate, so check its exact pin
  // before writing any application frame, like the Android peer.
  const socket = tls.connect({
    host: '127.0.0.1', port, servername: 'lanclip.local', rejectUnauthorized: false,
    cert: fs.readFileSync(certPath), key: fs.readFileSync(keyPath),
  });
  socket.setTimeout(5000, () => socket.destroy(new Error('TLS fixture timed out')));
  try {
    await once(socket, 'secureConnect');
    assert.equal(digest(socket.getPeerCertificate().raw), fingerprint);
  } catch (error) {
    socket.destroy();
    throw error;
  }
  const incoming = socket[Symbol.asyncIterator]();
  let data = Buffer.alloc(0);
  async function read(length) {
    while (data.length < length) {
      const next = await incoming.next();
      assert(!next.done, 'Unexpected EOF from isolated TLS peer');
      data = Buffer.concat([data, next.value]);
    }
    const result = data.subarray(0, length);
    data = data.subarray(length);
    return result;
  }
  async function receive() {
    const length = (await read(4)).readUInt32BE();
    assert(length > 0 && length <= 400 * 1024);
    return JSON.parse((await read(length)).toString('utf8'));
  }
  function send(value) { socket.write(frame(value)); }
  async function message(type) {
    for (let i = 0; i < 12; i++) {
      const value = await receive();
      if (value.type === type) return value;
      if (value.type === 'ping') send({ ...value, type: 'pong' });
    }
    throw new Error('Expected TLS frame ' + type);
  }
  function block(value) {
    const header = Buffer.alloc(4);
    header.writeUInt32BE(value.length);
    socket.write(Buffer.concat([header, value]));
  }
  return { send, receive, read, message, block, close: () => socket.destroy() };
}

async function upload(host, phone, port, fp, session) {
  const id = randomBytes(16).toString('base64url');
  const name = '收件 🙂.txt';
  const contents = Buffer.from('incoming UTF-8\n');
  const target = path.join(fixture, name);
  phone.send({ type: 'file_offer', session, id, sender: 'android', name, size: contents.length });
  await until(() => host.call('snapshot'), value => value.files.tasks.some(task => task.id === id));
  await host.call('file_accept', { session, id, path: target });
  assert.equal((await phone.message('file_decision')).accept, true);
  const { ticket } = await phone.message('file_ready');
  const stream = await openChannel(port, fp);
  try {
    stream.send({ type: 'file_open', version: 1, session, id, ticket });
    assert.equal((await stream.message('file_data_ready')).id, id);
    stream.block(contents);
    stream.block(Buffer.alloc(0));
    stream.send({ type: 'file_end', id, bytes: contents.length, sha256: digest(contents) });
    const saved = await phone.message('file_result');
    assert.equal(saved.id, id);
    assert.equal(saved.ok, true);
    assert.equal(saved.sha256, digest(contents));
    assert.deepEqual(fs.readFileSync(target), contents);
  } finally { stream.close(); }
}

async function downloadBatch(host, phone, port, fp, session) {
  const sources = ['发送一.txt', '发送二.txt'].map((name, i) => {
    const file = path.join(fixture, name);
    const bytes = Buffer.from('outgoing test ' + i);
    fs.writeFileSync(file, bytes);
    return { file, name, bytes };
  });
  await host.call('queue_files', { session, paths: sources.map(item => item.file) });
  for (const expected of sources) {
    const offer = await phone.message('file_offer');
    assert.equal(offer.sender, 'pc');
    assert.equal(offer.name, expected.name);
    const id = offer.id;
    phone.send({ type: 'file_decision', session, id, accept: true });
    const { ticket } = await phone.message('file_ready');
    const stream = await openChannel(port, fp);
    try {
      stream.send({ type: 'file_open', version: 1, session, id, ticket });
      await stream.message('file_data_ready');
      const chunks = [];
      while (true) {
        const size = (await stream.read(4)).readUInt32BE();
        if (!size) break;
        assert(size <= 65536);
        chunks.push(await stream.read(size));
      }
      const payload = Buffer.concat(chunks);
      const end = await stream.message('file_end');
      assert.deepEqual(payload, expected.bytes);
      assert.equal(end.sha256, digest(payload));
      phone.send({
        type: 'file_result', session, id, bytes: payload.length,
        ok: true, sha256: end.sha256, reason: null,
      });
      await until(() => host.call('snapshot'), value => value.files.tasks.some(task => task.id === id && task.state === 'completed'));
    } finally { stream.close(); }
  }
}

let host, phone;
try {
  const made = spawnSync(openssl, [
    'req', '-x509', '-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:prime256v1',
    '-nodes', '-days', '1', '-subj', '/CN=synthetic-phone',
    '-keyout', keyPath, '-out', certPath,
  ], { windowsHide: true, encoding: 'utf8' });
  assert.equal(made.status, 0, 'Create synthetic phone identity: ' + (made.stderr ?? made.error));
  const port = await bindPort();
  host = start(port);
  const initial = await host.ready();
  assert.equal(initial.trusted, false);
  assert.equal(initial.clipboard.on, false);
  const pair = (await host.call('open_pairing')).pair;
  assert(pair.matrix.length > 0, 'Pairing supplies the native QR matrix');
  const uri = new URL(pair.uri);
  const fp = uri.searchParams.get('fp');
  const token = uri.searchParams.get('token');
  assert.match(fp, /^[0-9a-f]{64}$/);
  assert(token);
  phone = await openChannel(port, fp);
  phone.send({ type: 'hello', version: 4, device_name: 'Synthetic Android', pair_token: token });
  const approval = await until(() => host.call('snapshot'), value => value.pending?.request_id);
  assert(!approval.pair.uri, 'Ordinary snapshots keep the QR payload private');
  const declined = await rpc(host.pipe, {
    action: 'confirm_pairing', request_id: randomBytes(16).toString('base64url'), accept: true,
  });
  assert.equal(declined.ok, false, 'A decision for another request was rejected');
  await host.call('confirm_pairing', { request_id: approval.pending.request_id, accept: true });
  const welcome = await phone.message('welcome');
  assert.equal(welcome.version, 4);
  const session = welcome.session;
  await until(() => host.call('snapshot'), value => value.files.session === session);

  await upload(host, phone, port, fp, session);
  await downloadBatch(host, phone, port, fp, session);
  const message = '  合成消息 🙂\n第二行  ';
  await host.call('send', { text: message });
  const text = await phone.message('text');
  assert.equal(text.text, message);
  phone.send({ type: 'ack', session, seq: text.seq });
  await until(() => host.call('messages'), value => value.records.some(item => item.seq === text.seq && item.delivered === true));
  console.log('PASS pairing with request ID, native QR data, Unicode file upload and batch download, text acknowledgment');

  phone.close();
  phone = null;
  await host.stop();
  const nextPort = await bindPort();
  host = start(nextPort, true);
  assert.equal((await host.ready()).trusted, true);
  phone = await openChannel(nextPort, fp);
  phone.send({ type: 'hello', version: 4, device_name: 'Synthetic Android', pair_token: null });
  assert.equal((await phone.message('welcome')).version, 4);
  console.log('PASS existing DPAPI identity and trusted peer after helper restart, without a new pairing token');
} finally {
  phone?.close();
  try {
    await host?.stop();
  } finally {
    const owned = fs.realpathSync(fixture);
    assert.equal(path.dirname(owned), tempParent);
    assert(path.basename(owned).startsWith('pulse-link-interop-'));
    fs.rmSync(owned, { recursive: true, force: true });
  }
}
