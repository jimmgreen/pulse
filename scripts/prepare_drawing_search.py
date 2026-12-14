"""Build the on-demand .NET Framework DWG reader from pinned NuGet artifacts."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import zipfile

from prepare_search_pack import ROOT, obtain

# Package SHA-256 covers the complete NuGet archive, including its signature.
PACKAGES = {
    "ACadSharp": ("3.8.67", "net48", "c4d64485ed78044338c0a92766735719fbdd13b345c7e4b4c5fe302d593653bd"),
    "System.Memory": ("4.6.3", "net462", "26078aeb758c9ae985e8bf851f973026061da6a5eb4837204d0c2d2204c72955"),
    "System.Buffers": ("4.6.1", "net462", "b00451e91d016fbec091ad1e361f3a7015e1d91d4047f7e48a74455b2a673d79"),
    "System.Numerics.Vectors": ("4.6.1", "net462", "2bc500a86dcb02f2032d6d877f9e2d6e9e4a79080e57239b4198679d4031f2c7"),
    "System.Runtime.CompilerServices.Unsafe": (
        "6.1.2", "net462", "5f6a7f53af3465f92beb6da873ebe0e496206c313313b98badee4355a6b25937"),
}


def prepare(out):
    cache = Path(os.environ.get("PULSE_DRAWING_ASSET_CACHE") or os.environ.get("PULSE_SEARCH_ASSET_CACHE")
                 or out / "search-ort/downloads")
    cache.mkdir(exist_ok=True, parents=True)
    out.mkdir(exist_ok=True, parents=True)
    for name, (version, target, digest) in PACKAGES.items():
        key = name.lower()
        package = key + "." + version + ".nupkg"
        url = f"https://api.nuget.org/v3-flatcontainer/{key}/{version}/{package}"
        with zipfile.ZipFile(obtain(cache, package, url, digest)) as data:
            (out / (name + ".dll")).write_bytes(data.read(f"lib/{target}/{name}.dll"))
    for notice in ("ACadSharp-LICENSE.txt", "Drawing-Notices.txt"):
        shutil.copyfile(ROOT / "packs/search" / notice, out / notice)
    compiler = Path(os.environ["SystemRoot"]) / "Microsoft.NET/Framework64/v4.0.30319/csc.exe"
    subprocess.run([compiler, "/nologo", "/target:library", "/optimize+", "/platform:anycpu", "/warnaserror+",
                    "/reference:" + str(out / "ACadSharp.dll"), "/out:" + str(out / "Pulse.Drawing.dll"),
                    ROOT / "src/index/search_pack/DrawingText.cs"], check=True)


if __name__ == "__main__":
    prepare(Path(sys.argv[1]).resolve())
