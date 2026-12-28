<p align="center"><img src="data/pics/kdenlive-logo.png" alt="Kdenlive"></p>

<h1 align="center">Kdenlive (MCP)</h1>

<p align="center">
<b>動画編集ソフト Kdenlive を、Claude などの AI に話しかけて操作できるようにした Windows 版です。</b><br>
カット、字幕、BGM の音量、書き出しまで、起動中の Kdenlive の画面の上で AI が編集します。
</p>

<p align="center">
<a href="https://github.com/radishsprouts/kdenlive-mcp/releases/latest"><b>⬇ インストーラーをダウンロード（Windows 10 / 11・64 ビット）</b></a>
</p>

<p align="center"><img src="data/pics/kdenlive-mcp-screenshot.png" alt="AI が組み立てたタイムラインを開いている Kdenlive の画面" width="900"></p>

> [!NOTE]
> [Kdenlive](https://kdenlive.org) 26.08 をもとにした **非公式の改変版** です。KDE や Kdenlive の開発チームが作った・確認したものではありません。
> 不具合は公式の窓口ではなく、このリポジトリの [Issues](https://github.com/radishsprouts/kdenlive-mcp/issues) へお願いします。
>
> *An unofficial modified build of Kdenlive 26.08 with a built-in [MCP](https://modelcontextprotocol.io) server, so AI clients can edit videos in the running application. Not made or endorsed by KDE or the Kdenlive team.*

## 頼めること

起動した後は、ふつうの言葉で頼むだけです。

- 「このフォルダの動画を読み込んで、無音の部分をカットして」
- 「話している内容を文字起こしして、字幕を付けて」
- 「BGM を入れて、声が入っている間だけ音量を下げて」
- 「冒頭に 3 秒のタイトルを入れて、フェードでつないで」
- 「書き出して、音量と真っ黒なコマが無いかを確かめて」

| 分野 | AI ができること |
|---|---|
| 編集 | 素材の読み込み、カット、移動、速度の変更、トランジション、エフェクト、キーフレーム |
| 文字 | タイトル、字幕の追加と見た目の変更、文字起こし |
| 音 | 音量、フェード、BGM の自動調整、読み上げ（VOICEVOX） |
| 解析 | 無音、場面の切り替わり、音量、拍の検出 |
| 確認 | 画面やコマの画像の取得、書き出し、書き出した動画の検査 |

AI の編集は「元に戻す」で取り消せます。自分の手での編集と、自由に行き来できます。

## 使い始める

1. **入れる** — [Releases](https://github.com/radishsprouts/kdenlive-mcp/releases/latest) から `Kdenlive-MCP-…-Setup.exe` をダウンロードして実行します。管理者権限は要りません。
2. **つなぐ** — スタートメニューの「Kdenlive (MCP)」→「AI とつなぐ設定」を開きます。Claude Code と Claude Desktop に自動で登録されます。
3. **頼む** — Claude を完全に終了して起動し直し、「Kdenlive を起動して、今の状態を教えて」と頼みます。

> [!IMPORTANT]
> 署名の無いインストーラーなので、実行すると「Windows によって PC が保護されました」と出ます。「詳細情報」→「実行」で進めます。
> 同じ場所にある `.sha256` のファイルで、ダウンロードした物が正しいかを確かめられます。

**更新**は、新しいインストーラーを実行するだけです。設定、プロジェクト、AI との接続はそのまま残ります。
**消す**時は、Windows の「設定」→「アプリ」から「Kdenlive (MCP)」を消します。Claude への登録も一緒に消えます。

### 追加で入れると使えるもの

| 機能 | 要る物 |
|---|---|
| 文字起こし | Vulkan に対応した GPU と、モデルのファイル `ggml-large-v3-turbo.bin`（約 1.6 GB）。[入手先と置き場所](packaging/windows/payload/README.txt) |
| 読み上げ、立ち絵の口パク | [VOICEVOX](https://voicevox.hiroshiba.jp)。音声を公開する時は、VOICEVOX と各キャラクターの利用規約に従ってください |

## よくある質問

**ふつうの Kdenlive と一緒に入れられますか？**
はい。ただし設定ファイルは共通です。AI が操作できるのは、先に起動した 1 つだけです。

**動画や操作の内容が、外へ送られませんか？**
この Kdenlive が AI の窓口として待ち受けるのは、同じ PC の中（`127.0.0.1`）だけです。接続には、起動のたびに作られるトークンが要ります。操作の記録も PC の中だけに残ります。ただし、AI が受け取った内容（素材の名前、文字起こし、画面の画像など）は、お使いの AI サービスへ送られます。

**AI の窓口を止められますか？**
環境変数 `KDENLIVE_AI_CONTROL` を `0` にして起動すると、開きません。

**Claude 以外の AI でも使えますか？**
MCP に対応したアプリなら使えます。「AI とつなぐ設定」の最後に出る設定（JSON）を、そのアプリの MCP の設定に貼ってください。

## 開発する人へ

- AI の窓口は `http://127.0.0.1:8767/mcp`（Streamable HTTP）です。直接つなぐ時は、`Authorization: Bearer <トークン>` を付けます。トークンは `~/.mcp-debugbridge/tokens/` に書かれます
- 窓口のコード: [`src/aicontrol/`](src/aicontrol)　疎通試験: [`tools/ai-control-smoke/`](tools/ai-control-smoke)
- インストーラーの作り方（手元・GitHub Actions）: [`packaging/windows/README.md`](packaging/windows/README.md)
- 元の Kdenlive の README: [`README.upstream.md`](README.upstream.md)

## ライセンス

元の Kdenlive と同じ GPL-3.0-only（または KDE e.V. が認めた後のバージョン）です。文は [`LICENSES/`](LICENSES) にあります。
ソース一式、同梱しているソフトの一覧とライセンスの文は、インストール先の `source` と `licenses` フォルダに入っています。同梱物は、それぞれのライセンスに従います。
「Kdenlive」の名前とロゴは、元のプロジェクトのものです。保証はありません。
