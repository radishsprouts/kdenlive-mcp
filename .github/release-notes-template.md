## Kdenlive {{KDENLIVE_VERSION}}（AI 操作用の窓口つき）

Kdenlive {{KDENLIVE_VERSION}} をもとに、AI から Kdenlive を操作するための窓口を足した Windows 用のインストーラです（リリース {{TAG}}）。

### 元の Kdenlive

- もとのバージョン: Kdenlive {{KDENLIVE_VERSION}}（本家の安定版 `release/26.08`）
- 編集の機能・画面は本家のものと同じです。違いは次の窓口だけです。

### 足した機能: AI 操作用の窓口

- 起動中の Kdenlive が、MCP サーバー（Streamable HTTP）として待ち受けます。AI のクライアントから、プロジェクトの状態の読み取りや編集の操作ができます。
- 待ち受けは `127.0.0.1`（このパソコンの中）だけです。外のネットワークからは届きません。
- 接続にはトークンが要ります。
- 窓口は Kdenlive を起動すると常に開きます。

### 窓口を止める

環境変数 `KDENLIVE_AI_CONTROL` を `0` にして Kdenlive を起動すると、窓口を開きません。

```powershell
$env:KDENLIVE_AI_CONTROL = "0"
kdenlive.exe
```

（`kdenlive.exe` は、インストールしたフォルダの `bin` の中にあります。同じ PowerShell のウィンドウで起動してください。）

常に止めたい時は、Windows の環境変数（ユーザー）に `KDENLIVE_AI_CONTROL=0` を登録してください。

### 署名が無いこと（SmartScreen の警告）

このインストーラにはコード署名がありません。実行すると Windows の SmartScreen が「Windows によって PC が保護されました」と警告します。続けるには「詳細情報」を押し、「実行」を選んでください。

### ファイルの確認

同じ場所に `.sha256` のファイルがあります。ダウンロードしたインストーラのハッシュと照らし合わせられます。

```powershell
Get-FileHash .\kdenlive-*.exe -Algorithm SHA256
```
