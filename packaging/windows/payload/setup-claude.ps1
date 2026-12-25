# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# インストールした Kdenlive を、AI（Claude Code・Claude Desktop）の MCP に登録する。
#   （引数なし）  : 利用者が画面で使う。見つかった Claude に登録し、ほかの AI アプリ用の設定も表示する
#   -WriteConfig : 中継サーバーの設定 relay.json を書くだけ（インストーラーが呼ぶ）
#   -Remove      : このフォルダを指す登録だけを消す（アンインストーラーが呼ぶ）
param([switch]$WriteConfig, [switch]$Remove)

$ErrorActionPreference = 'Stop'
$name = 'kdenlive'
$mcpDir = $PSScriptRoot
$installDir = Split-Path -Parent $mcpDir
$java = Join-Path $mcpDir 'jre\bin\java.exe'
$relayConfig = Join-Path $mcpDir 'relay.json'
$relayArgs = @(
    "-Drelay.launcher.rundir=$(Join-Path $mcpDir 'relay-run')",
    '-jar', (Join-Path $mcpDir 'mcp-debugbridge-relay.jar'),
    '--target', $name,
    '--config', $relayConfig
)

function Write-Utf8([string]$path, [string]$text) {
    [IO.File]::WriteAllText($path, $text, (New-Object Text.UTF8Encoding($false)))
}

function Write-RelayConfig {
    $config = [ordered]@{
        apps     = [ordered]@{
            $name = [ordered]@{
                url         = 'http://127.0.0.1:8767/mcp'
                launch      = [ordered]@{
                    command = Join-Path $installDir 'bin\kdenlive.exe'
                    args    = @()
                    cwd     = Join-Path $installDir 'bin'
                }
                processName = 'kdenlive.exe'
                label       = 'Kdenlive'
                ready       = [ordered]@{
                    tool      = 'kdenlive_status'
                    arguments = @{}
                    when      = @(
                        [ordered]@{ path = 'project.loading'; equals = $false },
                        [ordered]@{ path = 'dialog.open'; equals = $false }
                    )
                }
            }
        }
        # AI アプリが終わると標準入力が閉じて止まる。使っていないだけの間は止めない
        lifetime = [ordered]@{ idleMinutes = 0; watchParent = $false }
        tokenDir = ''
    }
    Write-Utf8 $relayConfig ($config | ConvertTo-Json -Depth 10)
}

# ---- Claude Code ----

function Find-ClaudeCode {
    # .ps1 の起動役は「--」を自分の引数として取り除くので、exe か cmd だけを使う
    $found = Get-Command claude -CommandType Application -ErrorAction SilentlyContinue |
        Where-Object { $_.Extension -in '.exe', '.cmd' } | Select-Object -First 1
    if ($found) { return $found.Source }
    $native = Join-Path $env:USERPROFILE '.local\bin\claude.exe'
    if (Test-Path -LiteralPath $native) { return $native }
    return $null
}

function Invoke-Claude([string]$claude, [string[]]$arguments) {
    # 標準エラーの出力を例外にしない（成否は終了コードで見る）
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    # claude は UTF-8 で書き出す。日本語の Windows の既定（CP932）で読むと、パスの日本語が化けて自分の登録か見分けられない
    $encoding = [Console]::OutputEncoding
    try { [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false) } catch { }
    try {
        $output = & $claude @arguments 2>&1 | ForEach-Object { "$_" }
        return [pscustomobject]@{ Code = $LASTEXITCODE; Text = ($output -join "`n") }
    } finally {
        try { [Console]::OutputEncoding = $encoding } catch { }
        $ErrorActionPreference = $previous
    }
}

function Test-Ours([string]$text) {
    return $text -and $text.Replace('/', '\').IndexOf($mcpDir + '\', [StringComparison]::OrdinalIgnoreCase) -ge 0
}

function Register-ClaudeCode([string]$claude) {
    $current = Invoke-Claude $claude @('mcp', 'get', $name)
    if ($current.Code -eq 0) {
        if (-not (Test-Ours $current.Text)) {
            Write-Host "Claude Code には、別の場所を指す「$name」がすでに登録されています。" -ForegroundColor Yellow
            if ((Read-Host 'この Kdenlive に置き換えますか？ (y/N)') -notmatch '^[yY]') {
                Write-Host 'Claude Code の登録は変えませんでした。'
                return
            }
        }
        [void](Invoke-Claude $claude @('mcp', 'remove', '-s', 'user', $name))
    }
    $added = Invoke-Claude $claude (@('mcp', 'add', '-s', 'user', $name, '--', $java) + $relayArgs)
    if ($added.Code -eq 0) {
        Write-Host 'Claude Code に登録しました。' -ForegroundColor Green
    } else {
        Write-Host "Claude Code に登録できませんでした: $($added.Text)" -ForegroundColor Red
    }
}

# ---- Claude Desktop ----

function Find-DesktopFolders {
    # ストア形式（MSIX）は、設定がパッケージのフォルダの中にある。従来の形式は %APPDATA%\Claude
    $folders = @(Get-ChildItem -Path (Join-Path $env:LOCALAPPDATA 'Packages') -Directory -Filter 'Claude_*' -ErrorAction SilentlyContinue |
            ForEach-Object { Join-Path $_.FullName 'LocalCache\Roaming\Claude' })
    $folders += Join-Path $env:APPDATA 'Claude'
    return @($folders | Where-Object { Test-Path -LiteralPath $_ })
}

function Edit-DesktopConfig([string]$folder, [bool]$remove) {
    $file = Join-Path $folder 'claude_desktop_config.json'
    $config = New-Object psobject
    if (Test-Path -LiteralPath $file) {
        $text = [IO.File]::ReadAllText($file)
        if ($text.Trim()) {
            try { $config = $text | ConvertFrom-Json } catch {
                Write-Host "Claude Desktop の設定を読めないので、変えませんでした: $file" -ForegroundColor Red
                return
            }
        }
    } elseif ($remove) {
        return
    }
    $servers = $config.PSObject.Properties['mcpServers']
    if ($remove) {
        if (-not $servers -or -not $servers.Value.PSObject.Properties[$name]) { return }
        if (-not (Test-Ours "$($servers.Value.$name.command)")) { return }
        $servers.Value.PSObject.Properties.Remove($name)
    } else {
        if (-not $servers) {
            $config | Add-Member -NotePropertyName mcpServers -NotePropertyValue (New-Object psobject)
        }
        $existing = $config.mcpServers.PSObject.Properties[$name]
        if ($existing -and -not (Test-Ours "$($existing.Value.command)")) {
            Write-Host "Claude Desktop には、別の場所を指す「$name」がすでに登録されています。" -ForegroundColor Yellow
            if ((Read-Host 'この Kdenlive に置き換えますか？ (y/N)') -notmatch '^[yY]') {
                Write-Host 'Claude Desktop の登録は変えませんでした。'
                return
            }
        }
        $config.mcpServers | Add-Member -Force -NotePropertyName $name -NotePropertyValue ([pscustomobject][ordered]@{ command = $java; args = $relayArgs })
    }
    if (Test-Path -LiteralPath $file) {
        Copy-Item -LiteralPath $file -Destination "$file.kdenlive-backup" -Force
    }
    Write-Utf8 $file ($config | ConvertTo-Json -Depth 64)
    if (-not $remove) {
        Write-Host "Claude Desktop に登録しました: $file" -ForegroundColor Green
    }
}

# ---- 入口 ----

if ($WriteConfig) {
    Write-RelayConfig
    exit 0
}

if ($Remove) {
    try {
        $claude = Find-ClaudeCode
        if ($claude) {
            $current = Invoke-Claude $claude @('mcp', 'get', $name)
            if ($current.Code -eq 0 -and (Test-Ours $current.Text)) {
                [void](Invoke-Claude $claude @('mcp', 'remove', '-s', 'user', $name))
            }
        }
        foreach ($folder in Find-DesktopFolders) { Edit-DesktopConfig $folder $true }
    } catch {
        Write-Host "登録を消せませんでした: $_"
    }
    exit 0
}

try {
    Write-Host 'Kdenlive を AI とつなぐ設定' -ForegroundColor Cyan
    Write-Host ''
    if (-not (Test-Path -LiteralPath $relayConfig)) { Write-RelayConfig }

    $found = $false
    $claude = Find-ClaudeCode
    if ($claude) {
        $found = $true
        Register-ClaudeCode $claude
    }
    foreach ($folder in Find-DesktopFolders) {
        $found = $true
        Edit-DesktopConfig $folder $false
    }
    if ($found) {
        Write-Host ''
        Write-Host 'Claude を完全に終了して起動し直すと、Kdenlive を操作できるようになります。'
    } else {
        Write-Host 'Claude Code と Claude Desktop が見つかりませんでした。入れた後に、もう一度この設定を開いてください。' -ForegroundColor Yellow
    }

    Write-Host ''
    Write-Host 'ほかの AI アプリでは、次の設定を MCP の設定に貼ってください:'
    Write-Host ''
    $servers = [ordered]@{ mcpServers = [ordered]@{ $name = [ordered]@{ command = $java; args = $relayArgs } } }
    Write-Host ($servers | ConvertTo-Json -Depth 10)
} catch {
    Write-Host "設定の途中で失敗しました: $_" -ForegroundColor Red
}
Write-Host ''
[void](Read-Host 'Enter キーで閉じます')
