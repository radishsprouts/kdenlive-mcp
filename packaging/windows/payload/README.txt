Kdenlive（MCP 対応版）
======================

動画編集ソフト Kdenlive に、AI（Claude など）から操作できる窓口（MCP）を足したものです。
ふつうの Kdenlive としても、そのまま使えます。


■ AI とつなぐ

1. スタートメニューの「Kdenlive (MCP)」→「AI とつなぐ設定」を開きます。
   この PC の Claude Code と Claude Desktop を探して、「kdenlive」という名前で登録します。
2. Claude を完全に終了して、起動し直します（Claude Desktop は、右下の通知領域のアイコンからも終了します）。
3. Claude に「Kdenlive を起動して、今の状態を教えて」と頼みます。

ほかの AI アプリを使う時は、「AI とつなぐ設定」の最後に出る設定（JSON）を、そのアプリの MCP の設定に貼ります。


■ 更新する

新しいインストーラーを実行するだけです。前のバージョンを消す必要はありません。
Kdenlive の設定とプロジェクトは残り、AI との接続の設定もやり直す必要はありません。
更新した後は、Claude を起動し直してください。


■ 追加で入れると使えるもの

・文字起こし: Vulkan に対応した GPU と、モデルのファイル ggml-large-v3-turbo.bin（約 1.6GB）が要ります。
  https://huggingface.co/ggerganov/whisper.cpp から取得して、次の場所に置きます。
  %LOCALAPPDATA%\Kdenlive-MCP\whisper\ggml-large-v3-turbo.bin

・読み上げ: VOICEVOX（https://voicevox.hiroshiba.jp）を標準の場所にインストールします。


■ うまくいかない時

・インストーラーに「Windows によって PC が保護されました」と出る時は、「詳細情報」→「実行」を押します。
・ふつうの Kdenlive と同時に入れられますが、設定ファイルは共通です。
・Kdenlive は、一度に1つだけ起動してください。AI が操作できるのは、先に起動した1つだけです。


■ 消す

Windows の「設定」→「アプリ」→「インストールされているアプリ」から「Kdenlive (MCP)」を消します。
Claude に登録した接続の設定も一緒に消えます。


■ ライセンスとソース

このソフトは GNU General Public License バージョン 3 で配布しています。もらった人が、さらにほかの人へ渡すこともできます。
同梱物の一覧とライセンスの文はインストール先の licenses フォルダに、ソース一式は source フォルダにあります。
