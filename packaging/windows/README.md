<!-- SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL -->
# インストーラーを作る

配布用のインストーラーは、手元でも GitHub Actions でも、同じ [`packaging/windows/make-installer.ps1`](make-installer.ps1) で作ります。
中継サーバーの jar（[`packaging/windows/relay/`](relay) に同梱）、同梱 JRE（Eclipse Temurin から jlink）、whisper.cpp、ライセンスの文とソース一式まで入ります。
作る途中で、足りない DLL、再配布できない設定の FFmpeg、ライセンスの文が無いライブラリを見つけて止まります。最後に、開発環境の無い PC に近い形で起動し、AI の窓口が答えることと、日本語のフォルダでも素材を読めることを確かめます。

**手元で作る**: [Craft](https://community.kde.org/Craft)（MinGW）で Kdenlive をビルドできる環境で、`make-installer.bat` を実行します。Craft の場所などは、同じフォルダの `make-installer.local.bat`（git に入れない）で指定します。

```bat
set "KDENLIVE_CRAFT_ROOT=C:\CraftRoot"
```

指定できる項目は `packaging/windows/make-installer.ps1` の先頭にあります。

**GitHub Actions で作る**: [`.github/workflows/windows-installer.yml`](../../.github/workflows/windows-installer.yml) が、Craft の依存の準備、FFmpeg の作り直し、whisper.cpp（Vulkan）のビルド、インストーラーの作成と起動確認までを行います。

- タグ `v<バージョン>-ai<番号>`（例 `v26.08.3-ai1`）を push すると、インストーラーと `.sha256` を [Releases](https://github.com/radishsprouts/kdenlive-mcp/releases) に公開します
- 手動実行（workflow_dispatch）では、インストーラーを Actions の成果物に置きます。`release_tag` を指定した時だけ Releases にも公開します
- タグのバージョンとソースのバージョン（`CMakeLists.txt`）が合わない時は、作らずに止まります
