# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# Craft の FFmpeg を、再配布できる設定（GPLv3）でソースから作り直して Craft に入れる。
# Craft の配布キャッシュの FFmpeg は --enable-nonfree 付きで、「再配布不可」と記録されている。
# 使っている機能に nonfree が要る物は無い（OpenSSL 3 は GPLv3 と両立する）ので、このフラグだけを外す。
# Craft の args 設定は blueprint の指定より前に入り打ち消せないため、作る間だけ blueprint の行を外して、終わったら戻す。
param(
    [string]$CraftRoot = $(if ($env:KDENLIVE_CRAFT_ROOT) { $env:KDENLIVE_CRAFT_ROOT } else { 'C:\CraftRoot' }),
    # 今の FFmpeg が再配布できる物でも作り直す
    [switch]$Force
)

$ErrorActionPreference = 'Stop'

function Test-Redistributable {
    $exe = Join-Path $CraftRoot 'bin\ffmpeg.exe'
    if (-not (Test-Path -LiteralPath $exe)) { return $false }
    $savedPath = $env:PATH
    try {
        $env:PATH = (Join-Path $CraftRoot 'bin') + ';' + $env:PATH
        $text = (& $exe -hide_banner -L) -join "`n"
    } finally { $env:PATH = $savedPath }
    return ($LASTEXITCODE -eq 0 -and $text -match 'GNU General Public License' -and $text -notmatch 'nonfree')
}

if (-not $Force -and (Test-Redistributable)) {
    Write-Host 'FFmpeg は再配布できる設定です（作り直しません）'
    exit 0
}

$blueprint = Join-Path $CraftRoot 'etc\blueprints\locations\craft-blueprints-kde\libs\ffmpeg\ffmpeg.py'
$original = [IO.File]::ReadAllBytes($blueprint)
$text = [Text.Encoding]::UTF8.GetString($original)
$patched = $text -replace '(?m)^\s*"--enable-nonfree",\r?\n', ''
if ($patched -eq $text) { throw "blueprint に --enable-nonfree の行がありません。形が変わっています: $blueprint" }

Write-Host 'FFmpeg を、再配布できる設定で作り直します（初回だけ。しばらくかかります）'
try {
    [IO.File]::WriteAllBytes($blueprint, [Text.Encoding]::UTF8.GetBytes($patched))
    $craftEnv = Join-Path $CraftRoot 'craft\craftenv.ps1'
    # ほかで入れた Windows 版の make（scoop など）は MSYS のパスを読めない。その場所を PATH から外し、Craft の msys の make を使わせる
    $script = @"
`$ErrorActionPreference = 'Stop'
& '$craftEnv'
`$env:PATH = ((`$env:PATH -split ';') | Where-Object { `$_ -and (`$_ -like '$CraftRoot*' -or -not (Test-Path (Join-Path `$_ 'make.*'))) }) -join ';'
craft --install-deps libs/ffmpeg
if (`$LASTEXITCODE) { exit `$LASTEXITCODE }
# -i（ignoreInstalled）が無いと、キャッシュから入った状態では作り直しを素通りして nonfree のまま終わる。
# --no-cache は、作り直しの途中で配布キャッシュの nonfree 版を取り直さないため
craft --no-cache -i --fetch --unpack --configure --make --install --qmerge libs/ffmpeg
exit `$LASTEXITCODE
"@
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($script))
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -OutputFormat Text -EncodedCommand $encoded | Out-Host
    $code = $LASTEXITCODE
} finally {
    [IO.File]::WriteAllBytes($blueprint, $original)
}
if ($code -ne 0) { throw "FFmpeg を作れませんでした（終了コード $code）" }
if (-not (Test-Redistributable)) {
    $exe = Join-Path $CraftRoot 'bin\ffmpeg.exe'
    if (Test-Path -LiteralPath $exe) { & $exe -hide_banner -buildconf | Out-Host }
    throw '作り直した FFmpeg が、まだ再配布できない設定です'
}
Write-Host 'FFmpeg を作り直しました' -ForegroundColor Green
exit 0
