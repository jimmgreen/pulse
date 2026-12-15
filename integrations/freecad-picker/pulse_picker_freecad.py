"""Explicit, local Windows picker commands for an official FreeCAD workbench."""
import json
import os
import struct
from pathlib import Path
import FreeCAD as App
import FreeCADGui as Gui
from PySide import QtCore, QtWidgets

_active = None


def _fail(message):
    # Do not cover another application's window or start a second file dialog.
    App.Console.PrintError('Pulse Picker: ' + str(message) + '\n')


def _trusted_runtime():
    p = Path(App.getUserAppDataDir()) / 'PulsePicker' / 'picker.json'
    if not p.is_file() or p.stat().st_size > 8192:
        raise ValueError('Set runtime in your FreeCAD user-data PulsePicker/picker.json')
    value = json.loads(p.read_text(encoding='utf-8-sig')).get('runtime')
    if not isinstance(value, str) or len(value) < 4 or value[1:3] != ':\\' or Path(value).name.lower() != 'pulse.exe':
        raise ValueError('runtime must be an absolute local path to a trusted pulse.exe')
    return value


class Command:
    def __init__(self, save): self.save = save

    def GetResources(self):
        return {'MenuText': 'Save Document As with Pulse...' if self.save else 'Open Documents with Pulse...',
                'ToolTip': 'Use the local Pulse file picker'}

    def IsActive(self): return os.name == 'nt' and _active is None and (not self.save or App.ActiveDocument is not None)

    def Activated(self):
        global _active
        if not self.IsActive(): return
        try:
            runtime = _trusted_runtime()
            helper = Path(__file__).resolve().parent / 'bin' / ('x64' if struct.calcsize('P') == 8 else 'x86') / 'PulsePick.exe'
            if not helper.is_file(): raise ValueError('The matching bundled PulsePick.exe is missing')
            doc = App.ActiveDocument
            filename = Path(doc.FileName) if doc is not None and doc.FileName else None
            directory = filename.parent if filename else Path.home()
            args = ['save' if self.save else 'open', '--runtime', runtime, '--directory', str(directory),
                    '--watch-stdin', '--filter', 'FreeCAD document', '*.FCStd']
            if self.save: args.extend(['--ext', 'FCStd', '--name', filename.name if filename else 'Untitled.FCStd'])
            else: args.append('--multi')
            proc = QtCore.QProcess(Gui.getMainWindow())
            _active = proc
            data = bytearray()
            state = {'bad': False, 'done': False}

            def read():
                chunk = bytes(proc.readAllStandardOutput())
                if len(data) + len(chunk) <= 8 * 1024 * 1024 and not state['bad']: data.extend(chunk)
                else:
                    state['bad'] = True
                    proc.closeWriteChannel()

            def release():
                global _active
                if _active is proc: _active = None
                proc.deleteLater()

            def finished(code, status):
                if state['done']: return
                state['done'] = True
                try:
                    read()
                    if state['bad'] or status != QtCore.QProcess.NormalExit: raise ValueError('Picker process failed')
                    r = json.loads(data.decode('utf-8'))
                    paths = r.get('paths')
                    if r.get('version') != 1 or not isinstance(paths, list): raise ValueError('Invalid picker reply')
                    if code == 1 and r.get('status') == 'cancelled' and not paths: return
                    if code != 0 or r.get('status') != 'accepted': raise RuntimeError('Picker failed: ' + str(r.get('error')))
                    if not paths or len(paths) > 1024 or any(not isinstance(p, str) or not Path(p).is_absolute() or
                            Path(p).suffix.casefold() != '.fcstd' for p in paths): raise ValueError('Expected local .FCStd documents')
                    if self.save:
                        if len(paths) != 1 or App.ActiveDocument is not doc: raise ValueError('Active document changed; nothing saved')
                        if doc.saveAs(paths[0]) is False: raise IOError('FreeCAD could not save the document')
                    else:
                        for p in paths: App.openDocument(p)
                except Exception as exc: _fail(exc)
                finally: release()

            def start_error(error):
                if error == QtCore.QProcess.FailedToStart and not state['done']:
                    state['done'] = True
                    _fail('Could not start bundled PulsePick.exe'); release()

            proc.readyReadStandardOutput.connect(read)
            proc.readyReadStandardError.connect(proc.readAllStandardError)
            proc.finished.connect(finished)
            proc.errorOccurred.connect(start_error)
            QtWidgets.QApplication.instance().aboutToQuit.connect(proc.closeWriteChannel)
            proc.start(str(helper), args)
        except Exception as exc:
            if _active is not None: _active.deleteLater(); _active = None
            _fail(exc)


def register():
    Gui.addCommand('PulsePicker_Open', Command(False))
    Gui.addCommand('PulsePicker_SaveAs', Command(True))
