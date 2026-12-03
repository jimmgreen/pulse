import FreeCADGui as Gui
import pulse_picker_freecad

pulse_picker_freecad.register()

class PulsePickerWorkbench(Workbench):
    MenuText = 'Pulse Picker'
    ToolTip = 'Explicit local document picker commands'
    def Initialize(self):
        commands = ['PulsePicker_Open', 'PulsePicker_SaveAs']
        self.appendMenu('Pulse Picker', commands)
    def GetClassName(self): return 'Gui::PythonWorkbench'

Gui.addWorkbench(PulsePickerWorkbench())
