# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# インストール先のファイルを入れ替える・消す。触るのは installed-files.txt に載っている最上位の項目だけで、
# 利用者が同じフォルダに置いたファイルには触らない。
#   -Dir <フォルダ>          : <フォルダ>\_new に展開済みの新しいファイルへ入れ替える。失敗したら元に戻す
#   -Dir <フォルダ> -Remove  : インストールしたファイルを消す
#   終了コード 0 : 成功 / 1 : 失敗（理由を標準出力に書く）
param([Parameter(Mandatory = $true)][string]$Dir, [switch]$Remove)

$ErrorActionPreference = 'Stop'
$listName = 'installed-files.txt'
$new = Join-Path $Dir '_new'
$old = Join-Path $Dir '_old'

function Read-List([string]$folder) {
    $file = Join-Path $folder $listName
    if (-not (Test-Path -LiteralPath $file)) { return @() }
    # 最上位の名前だけを受け付ける（壊れた一覧で、フォルダの外を消さない）
    return @([IO.File]::ReadAllLines($file) | Where-Object { $_ -and $_ -notmatch '[\\/:*?"<>|]' -and $_ -notin '.', '..' })
}

# ウイルス対策ソフトなどが短い間ファイルを掴むことがあるので、少し待ってやり直す
function Invoke-Retry([scriptblock]$action) {
    for ($i = 1; ; $i++) {
        try { & $action; return } catch {
            if ($i -ge 8) { throw }
            Start-Sleep -Milliseconds 700
        }
    }
}

function Remove-Tree([string]$path) {
    if (Test-Path -LiteralPath $path) {
        Invoke-Retry { if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Recurse -Force } }
    }
}

function Move-Entry([string]$from, [string]$to) {
    Invoke-Retry { Move-Item -LiteralPath $from -Destination $to -Force }
}

try {
    if ($Remove) {
        foreach ($name in Read-List $Dir) { Remove-Tree (Join-Path $Dir $name) }
        Remove-Tree $new
        Remove-Tree $old
        exit 0
    }

    $incoming = @(Read-List $new)
    if ($incoming.Count -eq 0) { throw "新しいファイルの一覧がありません: $new" }

    # 前回の途中で止まった入れ替えがあれば、足りない項目を元に戻してから始める
    if (Test-Path -LiteralPath $old) {
        foreach ($entry in Get-ChildItem -LiteralPath $old -Force) {
            $target = Join-Path $Dir $entry.Name
            if (-not (Test-Path -LiteralPath $target)) { Move-Entry $entry.FullName $target }
        }
        Remove-Tree $old
    }

    [void](New-Item -ItemType Directory -Path $old)
    $outgoing = @(@(Read-List $Dir) + $incoming | Select-Object -Unique)
    $movedOut = @()
    $movedIn = @()
    try {
        foreach ($name in $outgoing) {
            $path = Join-Path $Dir $name
            if (Test-Path -LiteralPath $path) {
                Move-Entry $path (Join-Path $old $name)
                $movedOut += $name
            }
        }
        foreach ($name in $incoming) {
            Move-Entry (Join-Path $new $name) (Join-Path $Dir $name)
            $movedIn += $name
        }
    } catch {
        $reason = $_
        foreach ($name in $movedIn) { Move-Entry (Join-Path $Dir $name) (Join-Path $new $name) }
        foreach ($name in $movedOut) { Move-Entry (Join-Path $old $name) (Join-Path $Dir $name) }
        throw $reason
    }
    # ここまで来れば入れ替えは済んでいる。古いファイルの消し残りは、次の更新で消える
    try { Remove-Tree $new; Remove-Tree $old } catch { Write-Output "古いファイルを消し切れませんでした: $_" }
    exit 0
} catch {
    Write-Output "$_"
    exit 1
}
