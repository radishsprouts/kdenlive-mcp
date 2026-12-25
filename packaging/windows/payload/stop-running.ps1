# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# インストーラーが、ファイルを入れ替える前に呼ぶ。
# 指定したフォルダの中のプログラムだけを見る（別の場所の Kdenlive や Java には触らない）。
#   終了コード 0  : 入れ替えてよい（中継サーバーは止めた）
#   終了コード 10 : Kdenlive か書き出しが動いている。編集中の内容を失わないよう、止めずに知らせる
param([Parameter(Mandatory = $true)][string]$Dir)

$root = $Dir.TrimEnd('\') + '\'
$running = @(Get-Process | Where-Object { $_.Path -and $_.Path.StartsWith($root, [StringComparison]::OrdinalIgnoreCase) })
$relayDir = $root + 'mcp\'

if (@($running | Where-Object { -not $_.Path.StartsWith($relayDir, [StringComparison]::OrdinalIgnoreCase) }).Count -gt 0) {
    exit 10
}
foreach ($process in $running) {
    Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
    try { [void]$process.WaitForExit(5000) } catch { }
}
exit 0
