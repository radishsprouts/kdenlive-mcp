## Kdenlive {{KDENLIVE_VERSION}}（AI 操作用の窓口つき） {{TAG}}

Kdenlive {{KDENLIVE_VERSION}} をもとに、AI から Kdenlive を操作するための窓口（MCP サーバー）を足した Windows 用のインストーラーです。

**非公式の改変版です。** KDE や Kdenlive の開発チームが作った・確認したものではありません。
不具合は公式の窓口へ報告せず、このリポジトリの [Issues](https://github.com/radishsprouts/kdenlive-mcp/issues) へお願いします。
保証はありません。

### 入れ方

1. 下の `Kdenlive-MCP-{{ASSET_TAG}}-Setup.exe` をダウンロードして実行します（Windows 64 ビット。管理者権限は要りません）
2. スタートメニューの「Kdenlive (MCP)」→「AI とつなぐ設定」を開くと、Claude Code と Claude Desktop に登録されます
3. Claude を起動し直して、「Kdenlive を起動して、今の状態を教えて」と頼んでください

更新は、新しいインストーラーをそのまま実行するだけです。設定とプロジェクトは残ります。
ふつうの Kdenlive と同時に入れられます（設定ファイルは共通です）。

### 元の Kdenlive との違い

- 起動中の Kdenlive が `http://127.0.0.1:8767/mcp`（Streamable HTTP）で待ち受けます。AI は素材の読み込み、カット、字幕、エフェクト、音量、書き出し、画面の確認などを行えます。編集は「元に戻す」の履歴に入ります
- 素材の解析（無音・場面の切り替わり・音量・拍）、文字起こし（whisper.cpp）、読み上げと立ち絵の口パク（VOICEVOX）のツールがあります
- 編集の画面と機能は、元の Kdenlive と同じです

待ち受けは `127.0.0.1`（同じ PC の中）だけです。接続には、起動のたびに作られるトークンが要ります。
窓口を止めるには、環境変数 `KDENLIVE_AI_CONTROL` を `0` にして Kdenlive を起動してください。

文字起こしには、Vulkan に対応した GPU と、モデルのファイル `ggml-large-v3-turbo.bin`（約 1.6GB）が別途要ります。
入手先と置き場所は、インストール先の `mcp\README.txt` に書いてあります。
読み上げには [VOICEVOX](https://voicevox.hiroshiba.jp) を別途入れてください。合成した音声を公開する時は、VOICEVOX と各キャラクターの公式の利用規約に従ってください。

### 署名が無いこと（SmartScreen の警告）

このインストーラーにはコード署名がありません。実行すると Windows の SmartScreen が「Windows によって PC が保護されました」と警告します。
続けるには「詳細情報」を押し、「実行」を選んでください。

### ファイルの確認

同じ場所に `.sha256` のファイルがあります。ダウンロードしたインストーラーのハッシュと照らし合わせられます。

```powershell
Get-FileHash .\Kdenlive-MCP-{{ASSET_TAG}}-Setup.exe -Algorithm SHA256
```

### ライセンスとソース

Kdenlive 本体と AI の窓口は、GNU General Public License バージョン 3（または KDE e.V. が認めた後のバージョン）で配布しています。
このバージョンを作った時のソース一式は、インストーラーの中（インストール先の `source` フォルダ）に入っています。
一緒に入っている物（中継サーバー、Java の実行環境、文字起こしの道具、ライブラリ）は、それぞれのライセンスの条件に従ってください。
一覧とライセンスの文、ソースの入手先は、インストール先の `licenses\THIRD-PARTY.txt` と `licenses` フォルダにあります。
