#!/usr/bin/env python3
"""Подготовить локальный некоммерческий стенд xumx + BeatNet+ + VGGish/DEAM до конфигурации CMake."""
import argparse
import hashlib
import io
from pathlib import Path
import tarfile
import urllib.request

BEAT = "624eb3b3b9a3e984a35478a283f82ac92cbe37ff"
XUMX = "a15c8f0ed6f34e0931183633bee193ebe51e67cc"


def fetch(url, digest, local):
    print("Reading", local or url, flush=True)
    if local:
        data = local.read_bytes()
    else:
        with urllib.request.urlopen(url, timeout=120) as response:
            data = response.read()
    found = hashlib.sha256(data).hexdigest()
    if found != digest:
        raise ValueError(f"{url} unexpected SHA256 {found}, expected {digest}")
    return data


def prepare():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--deam-only", action="store_true", help="Add VGGish + DEAM to an existing installation")
    parser.add_argument("--build", type=Path, default=Path(__file__).parent / "build")
    parser.add_argument("--cache", type=Path, help="Directory with previously downloaded archives, licenses and models")
    args = parser.parse_args()
    root = args.build / "music_models"
    root.mkdir(exist_ok=True, parents=True)
    print("Preparing unchanged MTG models for local non-commercial use in", root)
    base = "https://essentia.upf.edu/models"
    for name, url, sha in [
        ("essentia.LICENSE", f"{base}/LICENSE", "f0c076094cc08acb265ea3304ec522cf331917d19bdd271ed69f10ef174f3ea4"),
        ("audioset-vggish-3.onnx", f"{base}/feature-extractors/vggish/audioset-vggish-3.onnx",
         "b0b7db5247b20b8db66aae82bdfb4a298d38a34df200dd19b2de355227c8dd49"),
        ("deam-audioset-vggish-2.onnx", f"{base}/classification-heads/deam/deam-audioset-vggish-2.onnx",
         "81bfefc228e51ebceeb025d9f5d9867b00ea66ea706d1dcdd391e3c468132864"),
    ]:
        dest = root / name
        if not dest.exists() or hashlib.sha256(dest.read_bytes()).hexdigest() != sha:
            dest.write_bytes(fetch(url, sha, args.cache and args.cache / name))
    if args.deam_only:
        print("VGGish + DEAM verified. Reconfigure CMake before building VibeChat.")
        return
    print("BeatNet+ weights are for non-commercial use only. Local experiment in", root)
    archive = fetch(f"https://codeload.github.com/key2/beatnetplus.cpp/tar.gz/{BEAT}",
                    "93100deda0b8acd421876abcb8fdf6cd4095b6d0ee8b038c6bc86060f1f6af14",
                    args.cache and args.cache / "bp.tar.gz")
    with tarfile.open(fileobj=io.BytesIO(archive)) as files:
        for entry in files:
            if not entry.isfile():
                continue
            name = entry.name.split("/", 1)[1]
            if name.startswith("src/") or name in ("third_party/pocketfft_hdronly.h", "models/generic-f32.gguf", "LICENSE"):
                dest = root / "beatnet" / name
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(files.extractfile(entry).read())
    for name, url, sha in [
        ("xumx.LICENSE", f"https://raw.githubusercontent.com/sevagh/xumx-sliCQ/{XUMX}/LICENSE",
         "834c2210810b08a8c105eae93611a4c63d470e56d655a31263e07d0fb65d0829"),
        ("xumx.onnx", f"https://media.githubusercontent.com/media/sevagh/xumx-sliCQ/{XUMX}/pretrained_model_realtime/xumx_slicq_v2.onnx",
         "1f0cf2e927a63127ed38337b44a28cc1ce36124ceccf3f85c8b8cc9f1bd718a1"),
    ]:
        dest = root / name
        if not dest.exists() or hashlib.sha256(dest.read_bytes()).hexdigest() != sha:
            dest.write_bytes(fetch(url, sha, args.cache and args.cache / name))
    print("Music models verified. Reconfigure CMake before building VibeChat.")


if __name__ == "__main__":
    prepare()
