"""Build-only dependencies for Pulse's optional search pack. No runtime downloads."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import tempfile
from urllib.request import urlopen
import zipfile

ROOT = Path(__file__).resolve().parents[1]
BGE = "https://huggingface.co/Xenova/bge-small-zh-v1.5/resolve/75c43b069aac4d136ba6bc1122f995fedcfd2781/"
OCR = "https://huggingface.co/PaddlePaddle/PP-OCRv6_small_"
SOURCES = {
    "bge-zh-int8.onnx": (BGE + "onnx/model_quantized.onnx", "15b717c382bcb518ba457b93ea6850ede7f4f1cd8937454aa06972366cd19bcc"),
    "vocab.txt": (BGE + "vocab.txt", "45bbac6b341c319adc98a532532882e91a9cefc0329aa57bac9ae761c27b291c"),
    "det.onnx": (OCR + "det_onnx/resolve/28fe5895c24fd108c19eb3e8479f4ab385fbfc62/inference.onnx", "d73e0058b7a8086bbd57f3d10b8bcd4ff95363f67e06e2762b5e814fe9c9410e"),
    "rec.onnx": (OCR + "rec_onnx/resolve/b8f84f0b80c529de40b4fbb3544b84fa7233a513/inference.onnx", "5435fd747c9e0efe15a96d0b378d5bd157e9492ed8fd80edf08f30d02fa24634"),
    "onnxruntime.nupkg": ("https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/1.22.0/microsoft.ml.onnxruntime.1.22.0.nupkg",
                          "d571e63a2329baacb713f441e65ad75284de354db6e1ac435fe4bebbb417986a"),
}


def digest(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def obtain(cache, name, url, expected):
    path = cache / name
    if not path.exists():
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            part = Path(tmp) / name
            with urlopen(url, timeout=180) as src, part.open("wb") as dst:
                shutil.copyfileobj(src, dst)
            if digest(part) != expected:
                raise ValueError(f"Unexpected search dependency: {url}")
            part.replace(path)
    if digest(path) != expected:
        raise ValueError(f"Corrupt search dependency: {path}")
    return path


def prepare(out, cache):
    out.mkdir(parents=True, exist_ok=True)
    cache.mkdir(parents=True, exist_ok=True)
    assets = {k: obtain(cache, k, *v) for k, v in SOURCES.items()}
    resources = ROOT / "packs/search"
    if digest(resources / "dictionary.txt") != "769e7fa79bb297b5f18d8dbd149e364a45bc61f2b3f574e5ea836f0b261c23a6":
        raise ValueError("PP-OCR character table mismatch")
    with zipfile.ZipFile(assets.pop("onnxruntime.nupkg")) as ort:
        for name in ["onnxruntime.dll", "onnxruntime_providers_shared.dll"]:
            (out / name).write_bytes(ort.read("runtimes/win-x64/native/" + name))
        for name in ["LICENSE", "ThirdPartyNotices.txt"]:
            (out / ("ort-" + name.removesuffix(".txt") + ".txt")).write_bytes(ort.read(name))
        headers = out / "search-ort/include"
        headers.mkdir(parents=True, exist_ok=True)
        for name in ort.namelist():
            if name.startswith("build/native/include/") and name.endswith(".h"):
                (headers / Path(name).name).write_bytes(ort.read(name))
    for name in ("dictionary.txt", "LICENSE-PaddleOCR.txt", "BGE-LICENSE.txt"):
        assets[name] = resources / name
    for name, path in assets.items():
        if path.resolve() != (out / name).resolve():
            shutil.copyfile(path, out / name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    prepare(args.out, Path(os.environ.get("PULSE_SEARCH_ASSET_CACHE") or args.out / "search-ort/downloads"))
