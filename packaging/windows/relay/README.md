<!-- SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL -->
# 中継サーバーの jar

AI アプリ（Claude Code など）と Kdenlive の間に入る中継サーバーの実行ファイルです。
インストーラーの `mcp` フォルダへそのまま入ります。

- `mcp-debugbridge-relay.jar` — 起動役（小さい方）。AI アプリに登録されるのはこちらです
- `mcp-debugbridge-relay-impl.jar` — 本体。起動役が一時フォルダへ写して動かします

中継サーバーのソースはこのリポジトリにはありません。ビルド済みの jar をここに置き、
GitHub Actions でも手元でも同じ物がインストーラーに入るようにしています。
`make-installer.ps1` は、置き場所を指定しない限りこのフォルダの jar を使い、
`SHA256SUMS.txt` と照らし合わせて、違う物が混ざっていたら止まります。

## 更新のしかた

1. 中継サーバー側で jar を作り直す（`:relay:installRelay` 相当の成果物）
2. 上の 2 ファイルを差し替える
3. `SHA256SUMS.txt` を作り直す

```powershell
Get-FileHash mcp-debugbridge-relay.jar, mcp-debugbridge-relay-impl.jar -Algorithm SHA256
```

部品のライセンスは `packaging/windows/licenses/mcp-relay/` にあり、
同梱物の一覧とソースの入手先はインストーラーの `licenses\THIRD-PARTY.txt` に書かれます。
部品が増減したら、そちらも合わせて直してください。
