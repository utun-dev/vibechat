"""Сборка автономного Git Review для Linux и Windows x64."""

import argparse
import gzip
import hashlib
import json
import logging
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory
import urllib.request
import zipfile

SOURCE = Path(__file__).resolve().parent
HOST = "windows" if os.name == "nt" else "linux"
GO = {
    "linux": ("tar.gz", "625e6b3f7170876645a980a9c5813c1bba8b3182ba2d06f002b8dcbb599b9f1f"),
    "windows": ("zip", "9c7ccefaccc9865cc5493fb02f6eddc053d45acbc6e86f30ab6c400613d7fcf4"),
}
GRAMMARS = "markdown cpp shell powershell bat python go javascript typescript yaml ini sql html xml css rust kotlin".split()
ENTRY = """
export * from "./node_modules/monaco-editor/esm/vs/editor/editor.api.js";
export { MarkdownView } from "./web/markdown.mjs";
import "./node_modules/monaco-editor/esm/vs/editor/browser/coreCommands.js";
import "./node_modules/monaco-editor/esm/vs/editor/contrib/bracketMatching/browser/bracketMatching.js";
import "./node_modules/monaco-editor/esm/vs/editor/contrib/clipboard/browser/clipboard.js";
import "./node_modules/monaco-editor/esm/vs/editor/contrib/find/browser/findController.js";
import "./node_modules/monaco-editor/esm/vs/editor/contrib/tokenization/browser/tokenization.js";
import "./node_modules/monaco-editor/esm/vs/base/browser/ui/codicons/codicon/codicon.css";
import { languages } from "./node_modules/monaco-editor/esm/vs/editor/editor.api.js";

// Подсветка исходника и примеров кода в Markdown использует одни грамматики.
function register(id, {conf, language}) {
    languages.register({id});
    languages.setLanguageConfiguration(id, conf);
    languages.setMonarchTokensProvider(id, language);
}
"""
for grammar in GRAMMARS:
    ENTRY += f'import * as {grammar} from "./node_modules/monaco-editor/esm/vs/languages/definitions/{grammar}/{grammar}.js";\n'
    ENTRY += f'register("{grammar}", {grammar});\n'
ENTRY += 'register("c", cpp);\n'


def ensure_go(root):
    if shutil.which("go"):
        return
    suffix, digest = GO[HOST]
    archive = root / ("go1.26.12." + HOST + "-amd64." + suffix)
    logging.info("Go не найден. Загружаем %s во временную папку", archive.name)
    urllib.request.urlretrieve("https://go.dev/dl/" + archive.name, archive)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != digest:
        raise ValueError("Не совпадает SHA-256 дистрибутива Go")
    if HOST == "windows":
        with zipfile.ZipFile(archive) as src:
            src.extractall(root)
    else:
        with tarfile.open(archive) as src:
            src.extractall(root, filter="data") if hasattr(tarfile, "data_filter") else src.extractall(root)
    os.environ["PATH"] = str(root / "go" / "bin") + os.pathsep + os.environ["PATH"]


def bundle(root):
    npm = "npm.cmd" if os.name == "nt" else "npm"
    logging.info("Собираем Monaco и грамматики подсветки")
    subprocess.run([npm, "install", "--prefix", str(root), "--no-audit", "--no-fund", "--prefer-offline",
                    "monaco-editor@0.58.0", "esbuild@0.28.2", "markdown-it@14.1.1"], cwd=root, check=True)
    (root / "editor.js").write_text(ENTRY, encoding="utf-8")
    modules = root / "node_modules"
    esbuild = modules / ".bin" / ("esbuild.cmd" if os.name == "nt" else "esbuild")
    subprocess.run([esbuild, "editor.js", "--bundle", "--minify", "--global-name=monaco", "--legal-comments=inline",
                    "--loader:.ttf=dataurl", "--outfile=monaco.js"], cwd=root, check=True)
    notices = []
    for package in ("monaco-editor", "markdown-it", "entities", "linkify-it", "mdurl", "punycode.js", "uc.micro"):
        for path in sorted((modules / package).glob("LICENSE*")):
            notices.extend([package, path.read_text(encoding="utf-8")])
    notices.append((modules / "monaco-editor" / "ThirdPartyNotices.txt").read_text(encoding="utf-8"))
    goroot = Path(subprocess.check_output(["go", "env", "GOROOT"], text=True).strip())
    for name in ("LICENSE", "PATENTS"):
        if (goroot / name).is_file():
            notices.extend(["Go", (goroot / name).read_text(encoding="utf-8")])
    subprocess.run(["go", "mod", "download"], cwd=root, check=True)
    deps = json.loads(subprocess.check_output(["go", "mod", "edit", "-json"], cwd=root))
    for dep in deps["Require"]:
        mod = json.loads(subprocess.check_output(["go", "list", "-m", "-json", dep["Path"]], cwd=root))
        for path in sorted(Path(mod["Dir"]).glob("LICENSE*")):
            notices.extend([dep["Path"], path.read_text(encoding="utf-8")])
        if dep["Path"] == "github.com/jchv/go-webview2":
            license_file = Path(mod["Dir"]) / "webviewloader" / "sdk" / "LICENSE.txt"
            notices.extend(["Microsoft WebView2 Loader", license_file.read_text(encoding="utf-8")])
    (root / "licenses.txt").write_text("\n\n".join(notices), encoding="utf-8")
    for name in ("monaco.js", "monaco.css", "licenses.txt"):
        data = (root / name).read_bytes()
        (root / "web" / (name + ".gz")).write_bytes(gzip.compress(data, compresslevel=9, mtime=0))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=("linux", "windows", "both"), default=HOST)
    parser.add_argument("--out", type=Path, help="каталог готовых файлов (по умолчанию bin/<система>-x64 рядом со скриптом)")
    parser.add_argument("--test", action="store_true", help="перед сборкой запустить тесты на этом компьютере")
    opts = parser.parse_args()
    temporary = Path.home() / "codex-tmp"
    temporary.mkdir(exist_ok=True)
    with TemporaryDirectory(prefix="git-review-build-", dir=temporary) as work:
        root = Path(work)
        ensure_go(root)
        for mask in ("*.go", "go.mod", "go.sum"):
            for path in SOURCE.glob(mask):
                shutil.copyfile(path, root / path.name)
        shutil.copytree(SOURCE / "web", root / "web")
        bundle(root)
        if opts.test:
            shutil.copyfile(SOURCE / "markdown_test.mjs", root / "markdown_test.mjs")
            subprocess.run(["node", "--test", "markdown_test.mjs"], cwd=root, check=True)
            subprocess.run(["go", "test", "-trimpath", "-count=1", "-v", "."], cwd=root, check=True)
        for target in (["linux", "windows"] if opts.target == "both" else [opts.target]):
            output = opts.out.resolve() if opts.out else SOURCE / "bin" / (target + "-x64")
            output.mkdir(exist_ok=True, parents=True)
            cc = os.environ.get("CC", "gcc") if target == HOST else "x86_64-w64-mingw32-gcc" if target == "windows" else "x86_64-linux-gnu-gcc"
            binary = output / ("git-review.exe" if target == "windows" else "git-review")
            env = dict(os.environ, GOOS=target, GOARCH="amd64", CGO_ENABLED="1", CC=cc)
            logging.info("Сборка %s/amd64, CC=%s", target, cc)
            flags = "-s -w -H=windowsgui" if target == "windows" else "-s -w"
            subprocess.run(["go", "build", "-mod=readonly", "-trimpath", "-ldflags=" + flags, "-o", binary, "."],
                           cwd=root, env=env, check=True)
            logging.info("Готово: %s (%.1f МиБ)", binary, binary.stat().st_size / 2**20)


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        logging.error("Сборка Git Review не завершена. %s", error)
        sys.exit(1)
