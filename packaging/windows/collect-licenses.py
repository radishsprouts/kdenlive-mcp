# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""同梱するライブラリのライセンス文を、それぞれのソースから集めて licenses/<名前>/ に置く。

使い方: python collect-licenses.py <craft-sources.py の出力 JSON> <作業フォルダ> [名前の一部...]
- 既に集めた物は飛ばす。ライブラリが増えた時・make-installer.ps1 が「ライセンス文が無い」と言った時だけ動かす
- ソースは作業フォルダに落とし、展開せずにライセンスの文だけを取り出す（中のプログラムは実行しない）
"""
import json
import re
import subprocess
import sys
import tarfile
import urllib.request
import zipfile
from pathlib import Path

DEST = Path(__file__).resolve().parent / "licenses"
# ライセンスの文が入っているファイルの名前
NAME = re.compile(r"^(licen[cs]es?|copying|copyright|notice|authors?|patents)([-_. ].*)?$|^.*[-_.](licen[cs]e|copying)(\.(txt|md))?$", re.I)
# ソースコード・画像・ビルドの部品は、名前が合っても文書ではない
SKIP_EXT = {".c", ".cc", ".cpp", ".h", ".hpp", ".py", ".js", ".ts", ".qml", ".html", ".htm", ".png", ".svg", ".cmake", ".in", ".sh", ".pl", ".xml", ".json",
            ".java", ".cs", ".rs", ".go", ".m4", ".am", ".build", ".yml", ".yaml", ".qdoc", ".po", ".pot", ".spdx", ".class", ".pdf", ".rtf", ".cfg"}
SKIP_DIR = re.compile(r"(^|/)(tests?|testing|examples?|samples?|docs?/.*/|benchmarks?|fuzz\w*|node_modules|tutorials?|autotests)(/|$)", re.I)
MAX_BYTES = 400_000


# ライセンスだけのファイルが無いソースでは、ライセンスを書いてある README を採る
README = re.compile(r"^[^/]+/readme[^/]*$", re.I)


def wanted(path, reuse):
    parts = path.split("/", 1)
    inner = parts[1] if len(parts) == 2 else path
    if not inner or SKIP_DIR.search(inner.rsplit("/", 1)[0] + "/" if "/" in inner else ""):
        return None
    base = inner.rsplit("/", 1)[-1]
    if "LICENSES/" in inner:
        return inner if reuse else None
    if Path(base).suffix.lower() in SKIP_EXT or not NAME.match(base):
        return None
    return inner


def entries(archive):
    if zipfile.is_zipfile(archive):
        with zipfile.ZipFile(archive) as z:
            for i in z.infolist():
                if not i.is_dir() and i.file_size <= MAX_BYTES:
                    yield i.filename, lambda i=i: z.read(i)
        return
    with tarfile.open(archive) as t:
        for m in t:
            if m.isfile() and m.size <= MAX_BYTES:
                yield m.name, lambda m=m: t.extractfile(m).read()


def fetch(url, work, name):
    if "||" in url or "#commit=" in url:
        repo, rev = re.split(r"\|\||#commit=", url)
        out = work / f"{name}.tar"
        bare = work / f"{name}.git"
        if not bare.exists():
            subprocess.run(["git", "init", "-q", "--bare", str(bare)], check=True)
        subprocess.run(["git", "-C", str(bare), "fetch", "-q", "--depth=1", repo, rev], check=True)
        subprocess.run(["git", "-C", str(bare), "archive", "--format=tar", f"--prefix={name}/", "-o", str(out), "FETCH_HEAD"], check=True)
        return out
    out = work / f"{name}{''.join(Path(url).suffixes[-2:])}"
    if not out.exists():
        request = urllib.request.Request(url, headers={"User-Agent": "curl/8.0"})
        with urllib.request.urlopen(request, timeout=120) as r:
            data = r.read()
        out.write_bytes(data)
    return out


def collect(item, work):
    name = item["package"].rsplit("/", 1)[-1]
    target = DEST / name
    if target.exists():
        return None
    archive = fetch(item["url"], work, name)
    found = {}
    readme = {}
    for path, read in entries(archive):
        if README.match(path):
            data = read()
            if re.search(rb"public domain|licen[cs]e|GPL", data, re.I):
                readme[data] = (path.split("/", 1)[1], data)
        inner = wanted(path, reuse=True)
        if inner:
            data = read()
            # 同じ文は1つだけ残す（浅い場所の物を優先する）
            key = data.strip()
            if key and (key not in found or inner.count("/") < found[key][0].count("/")):
                found[key] = (inner, data)
    found = found or readme
    if not found:
        raise RuntimeError("ライセンスの文が見つからない")
    for inner, data in found.values():
        out = target / inner.replace("/", "__")
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(data)
    return len(found)


def main():
    items = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8-sig"))
    work = Path(sys.argv[2])
    work.mkdir(parents=True, exist_ok=True)
    only = sys.argv[3:]
    failed = 0
    for item in items:
        if only and not any(o in item["package"] for o in only):
            continue
        if not item["url"] or item["package"] == "kde/kdemultimedia/kdenlive":
            continue
        try:
            count = collect(item, work)
            if count is not None:
                print(f"{item['package']}: {count}", flush=True)
        except Exception as error:  # 1つ失敗しても、残りを集める
            failed += 1
            print(f"失敗 {item['package']} {item['url']}: {error}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
