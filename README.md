![](data/pics/kdenlive-logo.png)

# Kdenlive (MCP)

[Kdenlive](https://kdenlive.org) 26.08 に、AI から操作できる窓口（[MCP](https://modelcontextprotocol.io) サーバー）を足した **非公式の改変版** です。
KDE や Kdenlive の開発チームが作った・確認したものではありません。この版の不具合を、Kdenlive の公式の窓口へ報告しないでください。
報告先はこのリポジトリの [Issues](https://github.com/radishsprouts/kdenlive-mcp/issues) です。保証はありません。

*An unofficial modified build of Kdenlive 26.08 with a built-in MCP server, so AI clients can edit videos in the running application. Not made or endorsed by KDE or the Kdenlive team. Please report bugs in this build to this repository, not to the official Kdenlive channels.*

## ダウンロードと入れ方（Windows）

インストーラーは [Releases](https://github.com/radishsprouts/kdenlive-mcp/releases/latest) にあります。

1. `Kdenlive-MCP-<版>-Setup.exe` をダウンロードして実行します（Windows 64 ビット。管理者権限は要りません）
   - コード署名が無いので、SmartScreen の警告が出ます。「詳細情報」→「実行」で進んでください
   - 同じ場所の `.sha256` ファイルで、ダウンロードした物のハッシュを確かめられます
2. スタートメニューの「Kdenlive (MCP)」→「AI とつなぐ設定」を開くと、Claude Code と Claude Desktop に「kdenlive」という名前で登録されます
3. Claude を完全に終了して起動し直し、「Kdenlive を起動して、今の状態を教えて」と頼みます

更新は、新しいインストーラーをそのまま実行するだけです。設定とプロジェクトは残り、AI との接続の設定もやり直す必要はありません。
ふつうの Kdenlive と同時に入れられます（設定ファイルは共通です）。消す時は、Windows の「設定」→「アプリ」から「Kdenlive (MCP)」を消してください。Claude への登録も一緒に消えます。

詳しい説明は [`packaging/windows/payload/README.txt`](packaging/windows/payload/README.txt)（インストーラーにも入っています）にあります。

### 追加で入れると使えるもの

- **文字起こし**: whisper.cpp の道具はインストーラーに入っています。Vulkan に対応した GPU と、モデルのファイル `ggml-large-v3-turbo.bin`（約 1.6GB）が別途要ります。入手先と置き場所は同梱の説明書に書いてあります
- **読み上げ**: [VOICEVOX](https://voicevox.hiroshiba.jp) を標準の場所に入れてください。合成した音声を公開する時は、VOICEVOX と各キャラクターの公式の利用規約に従ってください

## 元の Kdenlive との違い

- 起動中の Kdenlive が `http://127.0.0.1:8767/mcp`（Streamable HTTP）で待ち受けます。AI は、素材の読み込み、カット、字幕、エフェクト、音量、書き出し、画面の確認などを行えます。編集は「元に戻す」の履歴に入ります
- 素材の解析（無音・場面の切り替わり・音量・拍）、文字起こし（whisper.cpp）、読み上げと立ち絵の口パク（VOICEVOX）のツールがあります
- AI の操作と再生が重なった時に落ちる問題などを直してあります
- 編集の画面と機能は、元の Kdenlive と同じです

窓口のコードは [`src/aicontrol/`](src/aicontrol)、疎通試験は [`tools/ai-control-smoke/`](tools/ai-control-smoke) にあります。

ほかの MCP クライアントから直接つなぐ時は、HTTP の `Authorization: Bearer <トークン>` が要ります。トークンは起動のたびに作られ、`~/.mcp-debugbridge/tokens/` に書かれます。
Claude Code / Claude Desktop へは、同梱の中継サーバー経由で登録されます（Kdenlive が起動していなくてもツールの一覧が見え、頼むと起動します）。

### 安全のための作り

- 待ち受けは `127.0.0.1`（同じ PC の中）だけです。外のネットワークからは届きません。接続にはトークンが要ります
- 窓口は起動すると常に開きます。止めるには、環境変数 `KDENLIVE_AI_CONTROL` を `0` にして起動します
- AI の操作の記録は、この PC の中だけに保存されます。外部へ送信する作りにはなっていません

## インストーラーを作る

配布用のインストーラーは、手元でも GitHub Actions でも、同じ [`packaging/windows/make-installer.ps1`](packaging/windows/make-installer.ps1) で作ります。
中継サーバーの jar（[`packaging/windows/relay/`](packaging/windows/relay) に同梱）、同梱 JRE（Eclipse Temurin から jlink）、whisper.cpp、ライセンスの文とソース一式まで入ります。
作る途中で、足りない DLL、再配布できない設定の FFmpeg、ライセンスの文が無いライブラリを見つけて止まります。最後に、開発環境の無い PC に近い形で起動し、AI の窓口が答えることと、日本語のフォルダでも素材を読めることを確かめます。

**手元で作る**: [Craft](https://community.kde.org/Craft)（MinGW）で Kdenlive をビルドできる環境で、`make-installer.bat` を実行します。Craft の場所などは、同じフォルダの `make-installer.local.bat`（git に入れない）で指定します。

```bat
set "KDENLIVE_CRAFT_ROOT=C:\CraftRoot"
```

指定できる項目は `packaging/windows/make-installer.ps1` の先頭にあります。

**GitHub Actions で作る**: [`.github/workflows/windows-installer.yml`](.github/workflows/windows-installer.yml) が、Craft の依存の準備、FFmpeg の作り直し、whisper.cpp（Vulkan）のビルド、インストーラーの作成と起動確認までを行います。

- タグ `v<版>-ai<番号>`（例 `v26.08.3-ai1`）を push すると、インストーラーと `.sha256` を [Releases](https://github.com/radishsprouts/kdenlive-mcp/releases) に公開します
- 手動実行（workflow_dispatch）では、インストーラーを Actions の成果物に置きます。`release_tag` を指定した時だけ Releases にも公開します
- タグの版とソースのバージョン（`CMakeLists.txt`）が合わない時は、作らずに止まります

## ライセンス

Kdenlive 本体と AI の窓口は、元の Kdenlive と同じ GPL-3.0-only（または KDE e.V. が認めた後のバージョン）です。文は [`LICENSES/`](LICENSES) にあります。
インストーラーには、この版を作った時のソース一式（インストール先の `source` フォルダ）と、同梱物の一覧・ライセンスの文・ソースの入手先（インストール先の `licenses` フォルダ）が入っています。
一緒に入っている物（中継サーバー、Java の実行環境、文字起こしの道具、ライブラリ）は、それぞれのライセンスの条件に従ってください。
「Kdenlive」の名前とロゴは、元のプロジェクトのものです。

---

以下は、元の Kdenlive の README です。

# Kdenlive

Kdenlive is a powerful, free and open-source video editor that brings professional-grade video editing capabilities to everyone. Whether you're creating a simple family video or working on a complex project, Kdenlive provides the tools you need to bring your vision to life.

For more information about Kdenlive's features, tutorials, and community, please visit our [official website](https://kdenlive.org).

There you can also find downloads for both stable releases and experimental daily builds for Kdenlive.

## Contributing to Kdenlive

Kdenlive is a community-driven project, and we welcome contributions from everyone! There are many ways to contribute beyond coding:

- Help translate Kdenlive into your language
- Report and triage bugs
- Write documentation
- Create tutorials
- Help other users on forums and bug trackers

Visit [kdenlive.org](https://kdenlive.org) to learn more about non-code contributions.

## Developer Information

### Technology Stack

Kdenlive is written in C++ and is using these technologies and frameworks:

- **Core Framework**: MLT for video editing functionality
- **GUI Framework**: Qt and KDE Frameworks 6
- **Additional Libraries**: frei0r (video effects), LADSPA (audio effects)

### Getting Started

1. Check out our [build instructions](dev-docs/build.md) to set up your development environment
2. Familiarize yourself with the [architecture](dev-docs/architecture.md) and [coding guidelines](dev-docs/coding.md)
4. If the MLT library is new to you check out [MLT Introduction](dev-docs/mlt-intro.md)
3. Join our Matrix channel `#kdenlive-dev:kde.org` for developer discussions and support

### Contributing Code

Kdenlive's primary development happens on [KDE Invent](https://invent.kde.org/multimedia/kdenlive). While we maintain a GitHub mirror, all code contributions should be submitted through KDE's GitLab instance. For more information about KDE's development infrastructure, visit the [KDE GitLab documentation](https://community.kde.org/Infrastructure/GitLab).

### Finding Things to Work On

- Browse open issues on [KDE Invent](https://invent.kde.org/multimedia/kdenlive/-/issues), for example those labeled with [First Task](https://invent.kde.org/multimedia/kdenlive/-/issues?label_name%5B%5D=First%20Task)
- Check the [KDE Bug Tracker](https://bugs.kde.org) for reported issues
- Look for issues tagged with "good first issue" or "help wanted"

Need help getting started? Join our Matrix channel `#kdenlive-dev:kde.org` - our community is friendly and always ready to help new contributors!

Please get in touch with us before working on a task, either by commenting in the issue or through our Matrix channel.
