// Loaded only by the disposable document host, never by the UI or index service.
using System;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
using ACadSharp.Entities;
using ACadSharp.IO;

namespace Pulse.Search {
    public static class DrawingText {
        private static void Append(StringBuilder text, string value) {
            if (String.IsNullOrWhiteSpace(value)) return;
            if (text.Length >= text.MaxCapacity - value.Length) throw new InvalidDataException();
            text.Append(value.Replace('\0', ' ')).Append('\n');
        }

        private static void Extract(Stream stream, StringBuilder text) {
            using (var reader = new DwgReader(stream)) {
                // Do not publish a partially recovered drawing as a complete body.
                reader.Configuration.Failsafe = false;
                reader.Configuration.ReadSummaryInfo = false;
                var document = reader.Read();
                // Includes layouts and block definitions. Do not follow external
                // references or expand a block once per insert.
                foreach (var block in document.BlockRecords) {
                    foreach (var entity in block.Entities) {
                        var multi = entity as MText;
                        var single = entity as TextEntity;
                        var dimension = entity as Dimension;
                        var insert = entity as Insert;
                        var leader = entity as MultiLeader;
                        var table = entity as TableEntity;
                        if (multi != null) Append(text, multi.PlainText);
                        else if (single != null) Append(text, single.Value);
                        else if (dimension != null && dimension.Text != "<>") Append(text, dimension.Text);
                        else if (leader != null) {
                            if (leader.ContextData != null) Append(text, leader.ContextData.TextLabel);
                            foreach (var attr in leader.BlockAttributes) Append(text, attr.Text);
                        } else if (table != null) {
                            foreach (var row in table.Rows)
                                foreach (var cell in row.Cells)
                                    foreach (var content in cell.Contents)
                                        if (content.CadValue != null)
                                            Append(text, Convert.ToString(content.CadValue.Value, CultureInfo.InvariantCulture));
                        } else if (insert != null && insert.HasAttributes) {
                            foreach (var attr in insert.Attributes)
                                Append(text, attr.MText == null ? attr.Value : attr.MText.PlainText);
                        }
                    }
                }
            }
        }

        // ExecuteInDefaultAppDomain accepts one string. Both arguments are
        // process-local addresses supplied by the native caller, never file text.
        public static int Read(string args) {
            try {
                var fields = args.Split(',');
                var handle = new IntPtr(Int64.Parse(fields[0], CultureInfo.InvariantCulture));
                var result = new IntPtr(Int64.Parse(fields[1], CultureInfo.InvariantCulture));
                int limit = Int32.Parse(fields[2], CultureInfo.InvariantCulture);
                var text = new StringBuilder(4096, limit);
                using (var file = new FileStream(new SafeFileHandle(handle, false), FileAccess.Read, 65536)) {
                    file.Position = 0;
                    Extract(file, text);
                }
                Marshal.WriteIntPtr(result, Marshal.StringToCoTaskMemUni(text.ToString()));
                return 0;
            } catch (OutOfMemoryException) { return 8; }
              catch (NotSupportedException) { return 50; }
              catch (InvalidDataException) { return 223; }
              catch (UnauthorizedAccessException) { return 5; }
              catch (Exception) { return 11; }
        }
    }
}
