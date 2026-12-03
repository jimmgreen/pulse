using System;
using System.IO;
using System.Linq;
using System.Web.Script.Serialization;
using F = System.Windows.Forms;
using W = Microsoft.Win32;
public class ManagedFixture {
    [STAThread] public static int Main(string[] args) {
        if (args.Length != 4) return 2;
        bool save=args[1]=="save", ok=false;
        string[] paths=new string[0]; int index=0;
        string types=save?"Engineering|*.step;*.stp":"All|*.*|Engineering|*.step";
        if(args[0]=="winforms") {
            using(F.FileDialog d=save?(F.FileDialog)new F.SaveFileDialog():new F.OpenFileDialog()) {
                if(!save)((F.OpenFileDialog)d).Multiselect=true;
                d.InitialDirectory=args[2]; d.Title=args[3]; d.Filter=types;d.FilterIndex=save?1:2;d.AddExtension=true;d.DefaultExt="step";d.RestoreDirectory=true;
                ok=d.ShowDialog()==F.DialogResult.OK;if(ok){paths=d.FileNames;index=d.FilterIndex-1;}
            }
        } else {
            W.FileDialog d=save?(W.FileDialog)new W.SaveFileDialog():new W.OpenFileDialog();
            if(!save)((W.OpenFileDialog)d).Multiselect=true;
            d.InitialDirectory=args[2];d.Title=args[3];d.Filter=types;d.FilterIndex=save?1:2;d.AddExtension=true;d.DefaultExt="step";d.RestoreDirectory=true;
            ok=d.ShowDialog()==true;if(ok){paths=d.FileNames;index=d.FilterIndex-1;}
        }
        // Reject any path outside this fixture before reading even one byte.
        string root=Path.GetFullPath(args[2]).TrimEnd(Path.DirectorySeparatorChar)+Path.DirectorySeparatorChar;
        if(paths.Any(x=>!String.Equals(Path.GetDirectoryName(Path.GetFullPath(x))+Path.DirectorySeparatorChar,root,StringComparison.OrdinalIgnoreCase)))return 3;
        Console.OutputEncoding=new System.Text.UTF8Encoding(false);
        var reply=new {version=1,status=ok?"accepted":"cancelled",paths=paths,filterIndex=ok?(int?)index:null,content=ok&&!save?paths.Select(x=>File.ReadAllText(x)).ToArray():new string[0]};
        Console.WriteLine(new JavaScriptSerializer().Serialize(reply));return ok?0:1;
    }
}
