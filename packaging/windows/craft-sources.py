# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""配布物に入ったファイルを、入れた Craft のパッケージと、そのソースの入手先に対応づける。

Craft の環境の python で動かす:
  python craft-sources.py <CraftRoot> <ファイルの相対パスの一覧> <出力 JSON> [対応付けできなかった exe/dll の出力]
出力: [{"package", "version", "url", "webpage", "description"}]
対応付けできなかった exe/dll は、ライセンス文もソースの入手先も無いまま配ることになるので、
一覧を出して呼び出し側で止める。
"""
import json
import re
import sqlite3
import sys
from pathlib import Path

root, list_file, out_file = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
sys.path.insert(0, str(root / "craft" / "bin"))
from Blueprints.CraftPackageObject import CraftPackageObject  # noqa: E402

# Craft がビルド済みの物を取ってくるパッケージの、ソースの入手先
SOURCES = {
    "dev-utils/snoretoast": "https://invent.kde.org/libraries/snoretoast.git||v0.7.0",
    "libs/runtime": "https://ftp.gnu.org/gnu/gcc/gcc-14.2.0/gcc-14.2.0.tar.xz",
}


def norm(name):
    return name.strip().replace("/", "\\").lower()


db = sqlite3.connect(f"file:{(root / 'etc/blueprints/install.db').as_posix()}?mode=ro", uri=True)
owner = {}
by_name = {}
for package, version, name in db.execute(
    "SELECT p.packagePath, p.version, f.filename FROM fileList f JOIN packageList p ON p.packageId = f.packageId"
):
    owner[norm(name)] = (package, version)
    by_name.setdefault(norm(name).rsplit("\\", 1)[-1], (package, version))

used = set()
unmapped = []
for line in list_file.read_text(encoding="utf-8-sig").splitlines():
    name = norm(line)
    # Qt などのプラグインはパッケージにする時に場所が変わるので、DLL はファイル名でも探す
    hit = owner.get(name) or (by_name.get(name.rsplit("\\", 1)[-1]) if name.endswith((".dll", ".exe")) else None)
    if hit:
        used.add(hit)
    elif name.endswith((".dll", ".exe")):
        unmapped.append(line.strip())

result = []
for package, version in sorted(used):
    blueprint = CraftPackageObject.get(package)
    info = blueprint.subinfo
    # 記録のバージョンは「8.1.1-6」（後ろは Craft の修正の番号）。git から作る物はコミットの番号
    base = re.sub(r"-\d+$", "", version or "")
    url = SOURCES.get(package) or info.targets.get(base) or info.svnTargets.get(base) or info.targets.get(info.buildTarget) or info.svnTargets.get(info.buildTarget) or ""
    result.append({"package": package, "version": version, "url": str(url), "webpage": info.webpage or "", "description": info.description or ""})
out_file.write_text(json.dumps(result, ensure_ascii=False, indent=1), encoding="utf-8")
print(f"{len(result)} packages")
if len(sys.argv) > 4:
    Path(sys.argv[4]).write_text("\n".join(sorted(unmapped)), encoding="utf-8")
    print(f"{len(unmapped)} unmapped exe/dll")
