'use strict';
const vscode = require('vscode');
const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');
const { spawn } = require('node:child_process');
let active = null;
function stop() { if (active && !active.stdin.destroyed && !active.stdin.writableEnded) active.stdin.end(); }
function choose(binary, args, token) {
  return new Promise((resolve, reject) => {
    const child = spawn(binary, args, { shell: false, windowsHide: true, stdio: ['pipe', 'pipe', 'ignore'] });
    active = child;
    let bytes = 0, chunks = [], overflow = false;
    const cancel = token.onCancellationRequested(stop);
    if (token.isCancellationRequested) stop();
    child.stdin.on('error', () => {}); // the helper may have already exited
    child.stdout.on('data', data => {
      bytes += data.length;
      if (bytes > 8 * 1024 * 1024) { overflow = true; stop(); } else chunks.push(data);
    });
    child.on('error', reject);
    child.on('close', code => {
      cancel.dispose(); if (active === child) active = null;
      try {
        if (overflow) throw Error('Picker output exceeded its limit.');
        const r = JSON.parse(Buffer.concat(chunks).toString('utf8'));
        if (r.version !== 1 || !Array.isArray(r.paths)) throw Error('Invalid picker reply.');
        if (code === 1 && r.status === 'cancelled' && !r.paths.length) { resolve(null); return; }
        if (code !== 0 || r.status !== 'accepted') throw Error(`Picker failed (${r.status}, ${r.error}).`);
        if (!r.paths.length || r.paths.length > 1024 || r.paths.some(p => typeof p !== 'string' ||
            !path.win32.isAbsolute(p) || p.includes('\0'))) throw Error('Invalid returned paths.');
        resolve(token.isCancellationRequested ? null : r.paths);
      } catch (e) { reject(e); }
    });
  });
}
let busy = false;
function activate(context) {
  const run = async (folder) => {
    if (busy) return;
    busy = true;
    try {
      if (process.platform !== 'win32' || !['x64','ia32'].includes(process.arch) || vscode.env.remoteName ||
          (vscode.workspace.workspaceFolders || []).some(f => f.uri.scheme !== 'file')) throw Error('Only local Windows workspaces are supported.');
      const inspected = vscode.workspace.getConfiguration('pulsePicker').inspect('runtime');
      const runtime = inspected && inspected.globalValue;
      if (typeof runtime !== 'string' || !/^[a-z]:\\/i.test(runtime) || path.win32.basename(runtime).toLowerCase() !== 'pulse.exe')
        throw Error('Set pulsePicker.runtime in User Settings to your trusted, actual pulse.exe.');
      const helper = context.asAbsolutePath(path.join('bin', process.arch === 'ia32' ? 'x86' : 'x64', 'PulsePick.exe'));
      const dir = vscode.workspace.workspaceFolders?.[0]?.uri.fsPath || os.homedir();
      const args = [folder ? 'folder' : 'open', '--runtime', runtime, '--directory', dir, '--watch-stdin'];
      if (!folder) args.push('--multi', '--filter', 'All files', '*.*');
      const paths = await vscode.window.withProgress({location:vscode.ProgressLocation.Notification, title:'Pulse file picker', cancellable:true},
        (_, token) => choose(helper, args, token));
      if (!paths) return;
      if (folder) {
        if (paths.length !== 1 || !(await fs.promises.stat(paths[0])).isDirectory()) throw Error('Expected one local directory.');
        await vscode.commands.executeCommand('vscode.openFolder', vscode.Uri.file(paths[0]), {forceNewWindow:true});
      } else {
        for (const p of paths) await vscode.commands.executeCommand('vscode.open', vscode.Uri.file(p), {preview:false});
      }
    } catch (e) { void vscode.window.showErrorMessage('Pulse: ' + (e?.message || 'Picker failed.')); }
    finally { busy = false; }
  };
  context.subscriptions.push(vscode.commands.registerCommand('pulsePicker.openFiles', () => run(false)),
    vscode.commands.registerCommand('pulsePicker.openFolder', () => run(true)), {dispose: stop});
}
module.exports = { activate, deactivate: stop };
