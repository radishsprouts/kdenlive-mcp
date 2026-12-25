![](data/pics/kdenlive-logo.png)

# Kdenlive (MCP)

[Kdenlive](https://kdenlive.org) 26.08 に、AI から操作できる窓口（[MCP](https://modelcontextprotocol.io) サーバー）を足した **非公式の改変版** です。
KDE や Kdenlive の開発チームが作った・確認したものではありません。この版の不具合を、Kdenlive の公式の窓口へ報告しないでください。

*An unofficial modified build of Kdenlive 26.08 with a built-in MCP server, so AI clients can edit videos in the running application. Not made or endorsed by KDE or the Kdenlive team.*

## 元の Kdenlive との違い

- 起動中の Kdenlive が `http://127.0.0.1:8767/mcp`（Streamable HTTP）で待ち受けます。AI は、素材の読み込み、カット、字幕、エフェクト、音量、書き出し、画面の確認などを行えます。編集は「元に戻す」の履歴に入ります
- 素材の解析（無音・場面の切り替わり・音量・拍）、文字起こし（whisper.cpp）、読み上げと立ち絵の口パク（VOICEVOX）のツールがあります
- AI の操作と再生が重なった時に落ちる問題などを直してあります
- 編集の画面と機能は、元の Kdenlive と同じです

窓口のコードは [`src/aicontrol/`](src/aicontrol)、疎通試験は [`tools/ai-control-smoke/`](tools/ai-control-smoke) にあります。

## 使い方

1. インストーラーで Kdenlive (MCP) を入れます（Windows 64 ビット）
2. スタートメニューの「Kdenlive (MCP)」→「AI とつなぐ設定」を開くと、Claude Code と Claude Desktop に登録されます
3. Claude を起動し直して、「Kdenlive を起動して、今の状態を教えて」と頼みます

詳しい説明は [`packaging/windows/payload/README.txt`](packaging/windows/payload/README.txt) にあります。

ほかの MCP クライアントから直接つなぐ時は、HTTP の `Authorization: Bearer <トークン>` が要ります。トークンは起動のたびに作られ、`~/.mcp-debugbridge/tokens/` に書かれます。

### 安全のための作り

- 待ち受けは `127.0.0.1`（同じ PC の中）だけです。接続にはトークンが要ります
- 窓口は起動すると常に開きます。止めるには、環境変数 `KDENLIVE_AI_CONTROL` を `0` にして起動します

## インストーラーを作る

[Craft](https://community.kde.org/Craft)（MinGW）で Kdenlive をビルドできる環境で、`make-installer.bat` を実行します。Craft の場所などは、同じフォルダの `make-installer.local.bat`（git に入れない）で指定します。

```bat
set "KDENLIVE_CRAFT_ROOT=C:\CraftRoot"
```

指定できる項目は [`packaging/windows/make-installer.ps1`](packaging/windows/make-installer.ps1) の先頭にあります。

## ライセンス

元の Kdenlive と同じ GPL-3.0-only（または KDE e.V. が認めた後のバージョン）です。文は [`LICENSES/`](LICENSES) にあります。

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
