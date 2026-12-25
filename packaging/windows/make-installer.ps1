# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# Kdenlive（MCP 対応版）のインストーラーを作る。リポジトリの make-installer.bat をダブルクリックすると動く。
#   1. Craft でビルドしてパッケージ（.7z）を作る（-SkipBuild で、前に作ったパッケージを使う）
#      Craft の FFmpeg が再配布できない設定なら、先に build-ffmpeg.ps1 で作り直す（初回だけ）
#   2. 中継サーバー・Java の実行環境・文字起こしの道具・接続の設定・ライセンスとソースを足す
#   3. Craft の場所を PATH から外して起動し、AI の窓口が答えることと、日本語のフォルダでも素材を読めることを確かめる（-SkipCheck で省く）
#   4. NSIS でインストーラーにする
# 場所はすべて引数か環境変数で変えられる。PC ごとの設定は make-installer.local.bat に書く（git の対象外）。
param(
    [string]$CraftRoot = $(if ($env:KDENLIVE_CRAFT_ROOT) { $env:KDENLIVE_CRAFT_ROOT } else { 'C:\CraftRoot' }),
    # 再配布できる OpenJDK 25 以降（Eclipse Temurin など）。空なら、Gradle が入れた Temurin と標準の場所から探す
    [string]$JdkHome = $env:KDENLIVE_INSTALLER_JDK,
    # mcp-debugbridge-relay.jar と mcp-debugbridge-relay-impl.jar のあるフォルダ
    [string]$RelayDir = $(if ($env:KDENLIVE_INSTALLER_RELAY) { $env:KDENLIVE_INSTALLER_RELAY } else { Join-Path $env:USERPROFILE '.mcp-debugbridge\relay' }),
    # whisper.cpp（Vulkan）の実行ファイルのフォルダ。無ければ、文字起こしの道具なしで作る
    [string]$WhisperDir = $env:KDENLIVE_INSTALLER_WHISPER,
    # できたインストーラーの置き場所（/build*/ は git の対象外）
    [string]$OutputDir = '',
    # 使うパッケージ（.7z）を直接指定する。指定するとビルドしない
    [string]$Package = '',
    [switch]$SkipBuild,
    [switch]$SkipCheck
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$payload = Join-Path $PSScriptRoot 'payload'
if (-not $OutputDir) { $OutputDir = Join-Path $repo 'build-installer' }
$work = Join-Path $OutputDir 'work'
$stage = Join-Path $work 'stage'
$sevenZip = Join-Path $CraftRoot 'dev-utils\bin\7za.exe'
$makensis = Join-Path $CraftRoot 'dev-utils\nsis\makensis.exe'

function Write-Step([string]$text) { Write-Host ''; Write-Host "== $text" -ForegroundColor Cyan }

function Assert-Exists([string]$path, [string]$what) {
    if (-not (Test-Path -LiteralPath $path)) { throw "$what がありません: $path" }
}

# 外部のプログラムを実行し、失敗したら止める
function Invoke-Tool([string]$what, [string]$exe, [string[]]$arguments) {
    & $exe @arguments | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "$what に失敗しました（終了コード $LASTEXITCODE）" }
}

function Get-ProcessesUnder([string]$folder) {
    $prefix = $folder.TrimEnd('\') + '\'
    return @(Get-Process | Where-Object { $_.Path -and $_.Path.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase) })
}

function Remove-Folder([string]$path) {
    if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Recurse -Force }
}

function Get-SourceVersion {
    $cmake = [IO.File]::ReadAllText((Join-Path $repo 'CMakeLists.txt'))
    $parts = foreach ($key in 'MAJOR', 'MINOR', 'MICRO') {
        if ($cmake -notmatch "RELEASE_SERVICE_VERSION_$key `"(\d+)`"") { throw "CMakeLists.txt からバージョンを読めません（$key）" }
        $Matches[1]
    }
    return $parts
}

# Craft の環境（python・git など）でコマンドを動かす。craftenv.ps1 は環境変数を大きく変えるので、別のプロセスにする
function Invoke-InCraft([string]$what, [string]$command) {
    $craftEnv = Join-Path $CraftRoot 'craft\craftenv.ps1'
    Assert-Exists $craftEnv 'Craft'
    Invoke-Tool $what 'powershell.exe' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-Command', "& '$craftEnv'; $command; exit `$LASTEXITCODE")
}

function Invoke-CraftBuild {
    if ((Get-ProcessesUnder (Join-Path $CraftRoot 'bin') | Where-Object { $_.ProcessName -eq 'kdenlive' })) {
        throw 'Kdenlive が動いています。終了してから、もう一度実行してください。'
    }
    Invoke-Tool 'FFmpeg の用意' 'powershell.exe' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
        (Join-Path $PSScriptRoot 'build-ffmpeg.ps1'), '-CraftRoot', $CraftRoot)
    foreach ($arguments in '--configure --make --install --qmerge kdenlive', '--package kdenlive') {
        Write-Host "craft $arguments"
        Invoke-InCraft "craft $arguments" "craft $arguments"
    }
}

function Find-Package([datetime]$since) {
    $found = Get-ChildItem -LiteralPath (Join-Path $CraftRoot 'tmp') -Filter 'kdenlive-*.7z' |
        Where-Object { $_.Name -notmatch '-(dbg|logs)\.7z$' -and $_.LastWriteTime -ge $since } |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $found) { throw "Craft のパッケージ（kdenlive-*.7z）が $(Join-Path $CraftRoot 'tmp') にできていません" }
    return $found.FullName
}

# Craft のパッケージは、依存の登録漏れがあると DLL が欠ける（例: aubio が使う libfftw3f.dll）。
# ビルドした PC では Craft の bin にあるので動き、相手の PC でだけ起動しなくなる。読み込む DLL をたどって、欠けた分を足す
function Add-MissingDlls {
    $objdump = Join-Path $CraftRoot 'mingw64\bin\objdump.exe'
    Assert-Exists $objdump 'objdump（Craft の mingw64）'
    $bin = Join-Path $stage 'bin'
    $queue = @(Get-ChildItem -LiteralPath $stage -Recurse -File | Where-Object { $_.Extension -in '.exe', '.dll' } |
            ForEach-Object { $_.FullName.Substring($stage.Length + 1) })
    Push-Location $stage
    try {
        while ($queue.Count -gt 0) {
            $needed = for ($i = 0; $i -lt $queue.Count; $i += 40) {
                $files = ($queue[$i..([Math]::Min($i + 39, $queue.Count - 1))] | ForEach-Object { "`"$_`"" }) -join ' '
                & cmd.exe /d /c "`"$objdump`" -p $files 2>nul | findstr /C:`"DLL Name:`""
            }
            if (-not $needed) { throw '読み込む DLL の一覧を読めません（objdump）' }
            $queue = @()
            foreach ($name in $needed | ForEach-Object { ($_ -replace '^.*DLL Name:\s*', '').Trim() } | Sort-Object -Unique) {
                $source = Join-Path $CraftRoot "bin\$name"
                if (-not (Test-Path -LiteralPath (Join-Path $bin $name)) -and (Test-Path -LiteralPath $source)) {
                    Copy-Item -LiteralPath $source -Destination $bin
                    Write-Host "パッケージに無かった DLL を足しました: $name"
                    $queue += "bin\$name"
                }
            }
        }
    } finally { Pop-Location }
}

# 再配布できない部品（nonfree）が入った FFmpeg を配らない
function Assert-Redistributable {
    $text = (& (Join-Path $stage 'bin\ffmpeg.exe') -hide_banner -L) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $text -notmatch 'GNU General Public License' -or $text -match 'nonfree') {
        throw 'パッケージの FFmpeg が、再配布できない設定です。-SkipBuild を付けずに実行してください（FFmpeg から作り直します）'
    }
}

function Find-Jdk {
    if ($JdkHome) { $found = $JdkHome } else {
        $found = Get-ChildItem -Path (Join-Path $env:USERPROFILE '.gradle\jdks\eclipse_adoptium-*'), 'C:\Program Files\Eclipse Adoptium\jdk-*' -Directory -ErrorAction SilentlyContinue |
            Where-Object { (Test-Path -LiteralPath (Join-Path $_.FullName 'bin\jlink.exe')) -and $_.Name -match '-(\d+)' -and [int]$Matches[1] -ge 25 } |
            Select-Object -First 1 -ExpandProperty FullName
        if (-not $found) { throw 'Java 25 以降の Eclipse Temurin が見つかりません。https://adoptium.net/ から入れるか、KDENLIVE_INSTALLER_JDK で場所を指定してください' }
    }
    Assert-Exists (Join-Path $found 'bin\jlink.exe') 'JDK'
    # Oracle JDK は OpenJDK と配布の条件が違うので、同梱に使わない
    if ([IO.File]::ReadAllText((Join-Path $found 'release')) -match 'IMPLEMENTOR="Oracle') { throw "Oracle の JDK は同梱に使いません。Eclipse Temurin を指定してください: $found" }
    return $found
}

# Visual C++ の再配布用の DLL のフォルダ（VC\Redist。System32 の物は再配布用ではない）
function Find-VcRedist {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    Assert-Exists $vswhere 'Visual Studio'
    $folders = foreach ($root in & $vswhere -all -products '*' -property installationPath) {
        Get-ChildItem -Path (Join-Path $root 'VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT') -Directory -ErrorAction SilentlyContinue
    }
    $newest = $folders | Sort-Object { [version]$_.Parent.Parent.Name } | Select-Object -Last 1
    if (-not $newest) { throw 'Visual Studio の再配布用の DLL（VC\Redist\MSVC）が見つかりません' }
    return $newest.Parent.FullName
}

# ライセンスの文、同梱物の一覧とソースの入手先、このソフトのソース一式を入れる
function Add-Licenses {
    $dest = Join-Path $stage 'licenses'
    [void](New-Item -ItemType Directory -Force -Path $dest)
    $list = Join-Path $work 'files.txt'
    $json = Join-Path $work 'sources.json'
    [IO.File]::WriteAllLines($list, [string[]](Get-ChildItem -LiteralPath $stage -Recurse -File | ForEach-Object { $_.FullName.Substring($stage.Length + 1) } |
                Where-Object { $_ -notlike 'mcp\*' }))
    Invoke-InCraft '同梱物の一覧' "python '$(Join-Path $PSScriptRoot 'craft-sources.py')' '$CraftRoot' '$list' '$json'"
    $packages = [IO.File]::ReadAllText($json) | ConvertFrom-Json

    $collected = Join-Path $PSScriptRoot 'licenses'
    $missing = @()
    $lines = foreach ($package in $packages) {
        $name = $package.package.Split('/')[-1]
        if ($name -ne 'kdenlive') {
            $from = Join-Path $collected $name
            if (Test-Path -LiteralPath $from) { Copy-Item -LiteralPath $from -Destination $dest -Recurse } else { $missing += $package.package }
            if (-not $package.url) { throw "ソースの入手先が分かりません: $($package.package)" }
            "$name $($package.version)`r`n    $($package.url -replace '\|\|', '  commit/tag: ')"
        }
    }
    if ($missing.Count -gt 0) {
        $keep = Join-Path $OutputDir 'sources.json'
        Copy-Item -LiteralPath $json -Destination $keep -Force
        throw "ライセンスの文がまだ無いライブラリがあります: $($missing -join ', ')`n次のコマンドで集めてから、もう一度実行してください:`npython `"$(Join-Path $PSScriptRoot 'collect-licenses.py')`" `"$keep`" `"$(Join-Path $OutputDir 'license-sources')`""
    }
    foreach ($name in 'mcp-relay', '7-zip', 'nsis') { Copy-Item -LiteralPath (Join-Path $collected $name) -Destination $dest -Recurse }
    Copy-Item -LiteralPath (Join-Path $repo 'LICENSES') -Destination (Join-Path $dest 'kdenlive') -Recurse
    Copy-Item -LiteralPath (Join-Path $repo 'COPYING') -Destination $dest
    if (Test-Path -LiteralPath (Join-Path $stage 'mcp\whisper')) { Copy-Item -LiteralPath (Join-Path $collected 'whisper.cpp') -Destination $dest -Recurse }

    $blueprints = & git -C (Join-Path $CraftRoot 'etc\blueprints\locations\craft-blueprints-kde') rev-parse HEAD
    if ($LASTEXITCODE -ne 0) { throw 'Craft の blueprint のコミットを読めません' }
    $text = [IO.File]::ReadAllText((Join-Path $payload 'THIRD-PARTY.txt')).Replace('@BLUEPRINTS@', $blueprints).Replace('@PACKAGES@', ($lines -join "`r`n"))
    [IO.File]::WriteAllText((Join-Path $dest 'THIRD-PARTY.txt'), $text, (New-Object Text.UTF8Encoding($true)))

    # 作った時のソースそのもの（コミットしていない変更を含む）を同梱し、入手先が無くなっても渡せるようにする
    $source = Join-Path $stage 'source'
    [void](New-Item -ItemType Directory -Path $source)
    $sourceList = Join-Path $work 'source-files.txt'
    $files = & git -C $repo -c core.quotepath=off ls-files -co --exclude-standard | Where-Object { Test-Path -LiteralPath (Join-Path $repo $_) }
    [IO.File]::WriteAllLines($sourceList, [string[]]$files, (New-Object Text.UTF8Encoding($false)))
    Push-Location $repo
    try { Invoke-Tool 'ソースの圧縮' $sevenZip @('a', '-tzip', '-mx=7', '-scsUTF-8', '-bso0', '-bsp0', (Join-Path $source 'kdenlive-mcp-source.zip'), "@$sourceList") } finally { Pop-Location }
}

function Add-McpFiles([string]$mcp) {
    [void](New-Item -ItemType Directory -Force -Path $mcp)
    Copy-Item -Path (Join-Path $payload 'README.txt'), (Join-Path $payload 'setup-claude.ps1'), (Join-Path $payload 'voicevox-characters.md') -Destination $mcp

    $jars = foreach ($name in 'mcp-debugbridge-relay.jar', 'mcp-debugbridge-relay-impl.jar') {
        $jar = Join-Path $RelayDir $name
        Assert-Exists $jar '中継サーバー'
        Copy-Item -LiteralPath $jar -Destination $mcp
        Join-Path $mcp $name
    }

    # 中継サーバーが使うモジュールだけの Java を作る。相手の PC に Java は要らない
    $jdk = Find-Jdk
    $jdeps = Join-Path $jdk 'bin\jdeps.exe'
    $modules = @('java.management', 'jdk.charsets', 'jdk.zipfs')
    foreach ($jar in $jars) {
        $line = & $jdeps --ignore-missing-deps --multi-release 25 --print-module-deps $jar | Select-Object -Last 1
        if ($LASTEXITCODE -ne 0 -or -not $line) { throw "jdeps に失敗しました: $jar" }
        $modules += $line.Trim().Split(',')
    }
    Invoke-Tool 'jlink' (Join-Path $jdk 'bin\jlink.exe') @('--add-modules', (($modules | Select-Object -Unique) -join ','),
        '--strip-debug', '--no-header-files', '--no-man-pages', '--compress', 'zip-6', '--output', (Join-Path $mcp 'jre'))

    if ($WhisperDir -and (Test-Path -LiteralPath (Join-Path $WhisperDir 'whisper-cli.exe'))) {
        $whisper = Join-Path $mcp 'whisper'
        [void](New-Item -ItemType Directory -Path $whisper)
        foreach ($name in 'whisper-cli.exe', 'whisper.dll', 'ggml.dll', 'ggml-base.dll', 'ggml-cpu.dll', 'ggml-vulkan.dll') {
            Copy-Item -LiteralPath (Join-Path $WhisperDir $name) -Destination $whisper
        }
        # Visual C++ の実行時 DLL（入っていない PC がある）
        $redist = Find-VcRedist
        foreach ($name in 'CRT\msvcp140.dll', 'CRT\vcruntime140.dll', 'CRT\vcruntime140_1.dll', 'OpenMP\vcomp140.dll') {
            $dll = Get-Item -Path (Join-Path $redist "Microsoft.VC*.$name") -ErrorAction SilentlyContinue | Select-Object -First 1
            if (-not $dll) { throw "Visual C++ の再配布用の DLL がありません: $name（$redist）" }
            Copy-Item -LiteralPath $dll.FullName -Destination $whisper
        }
    } else {
        Write-Warning "whisper-cli.exe が無いので、文字起こしの道具を入れずに作ります: $WhisperDir"
    }
}

# 開発環境の無い PC に近い形（PATH は Windows だけ）で起動し、AI の窓口からツールの一覧を受け取る。
# 一覧は中継サーバーのキャッシュとして同梱する（Kdenlive を一度も起動していない間も、AI からツールが見える）
#
# 利用者の名前が日本語の PC では、インストール先のパスにも日本語が入る。その形でも素材を読めることまで確かめる
function Invoke-CheckTool([int]$port, [string]$token, [string]$request) {
    $client = New-Object Net.WebClient
    $client.Encoding = [Text.Encoding]::UTF8
    $client.Headers['Authorization'] = "Bearer $token"
    $client.Headers['Content-Type'] = 'application/json'
    $client.Headers['Accept'] = 'application/json, text/event-stream'
    try { return $client.UploadString("http://127.0.0.1:$port/mcp", $request) } finally { $client.Dispose() }
}

function Write-SilentWav([string]$path) {
    $rate = 48000
    $writer = New-Object IO.BinaryWriter([IO.File]::Create($path))
    try {
        $writer.Write([Text.Encoding]::ASCII.GetBytes('RIFF')); $writer.Write([int](36 + $rate * 2))
        $writer.Write([Text.Encoding]::ASCII.GetBytes('WAVEfmt ')); $writer.Write([int]16)
        $writer.Write([int16]1); $writer.Write([int16]1); $writer.Write([int]$rate); $writer.Write([int]($rate * 2))
        $writer.Write([int16]2); $writer.Write([int16]16)
        $writer.Write([Text.Encoding]::ASCII.GetBytes('data')); $writer.Write([int]($rate * 2))
        $writer.Write((New-Object byte[] ($rate * 2)))
    } finally { $writer.Dispose() }
}

function Test-MediaImport([int]$port, [string]$token, [string]$folder) {
    $wav = Join-Path $folder '確認 音声.wav'
    Write-SilentWav $wav
    $deadline = (Get-Date).AddSeconds(60)
    while ((Invoke-CheckTool $port $token '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"kdenlive_status","arguments":{}}}') -notmatch '\\*"loading\\*":\s*false') {
        if ((Get-Date) -gt $deadline) { throw '作った Kdenlive のプロジェクトが、1 分待っても開きません' }
        Start-Sleep -Milliseconds 500
    }
    $path = $wav.Replace('\', '/')
    $reply = Invoke-CheckTool $port $token ('{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"media_import","arguments":{"paths":["' + $path + '"]}}}')
    if ($reply -notmatch 'bin_id') { throw "作った Kdenlive が素材を読み込めません: $reply" }
}

function Test-AndCollectTools([string]$toolsFile) {
    $packed = $stage
    $stage = Join-Path $work '確認 stage'
    Remove-Folder $stage
    Move-Item -LiteralPath $packed -Destination $stage
    $listener = New-Object Net.Sockets.TcpListener([Net.IPAddress]::Loopback, 0)
    $listener.Start(); $port = $listener.LocalEndpoint.Port; $listener.Stop()
    $tokenDir = Join-Path $work 'check-tokens'
    Remove-Folder $tokenDir
    [void](New-Item -ItemType Directory -Path $tokenDir)
    $configName = 'kdenlive-installer-checkrc'
    $exe = Join-Path $stage 'bin\kdenlive.exe'

    $start = New-Object Diagnostics.ProcessStartInfo($exe, "--no-welcome --config $configName")
    $start.UseShellExecute = $false
    $start.WorkingDirectory = Join-Path $stage 'bin'
    # Craft・開発用の設定を引き継がない
    foreach ($key in @($start.EnvironmentVariables.Keys)) {
        if ($key -match '^(QT_|QML|MLT_|KDE|XDG_|CRAFT|FREI0R|LADSPA|PYTHON|KDENLIVE_)') { $start.EnvironmentVariables.Remove($key) }
    }
    $start.EnvironmentVariables['PATH'] = "$env:SystemRoot\System32;$env:SystemRoot"
    $start.EnvironmentVariables['KDENLIVE_AI_CONTROL_PORT'] = "$port"
    $start.EnvironmentVariables['KDENLIVE_AI_TOKEN_DIR'] = $tokenDir
    $process = $null
    try {
        $process = [Diagnostics.Process]::Start($start)
        $tokenFile = Join-Path $tokenDir "app-kdenlive-$port.token"
        $body = '{"jsonrpc":"2.0","id":1,"method":"tools/list"}'
        $text = $null
        $lastError = ''
        $deadline = (Get-Date).AddSeconds(120)
        while (-not $text) {
            if ($process.HasExited) { throw "作った Kdenlive が起動の途中で終了しました（終了コード $($process.ExitCode)）" }
            if ((Get-Date) -gt $deadline) { throw "作った Kdenlive の AI の窓口が、2 分待っても答えません。$lastError" }
            Start-Sleep -Seconds 1
            if (-not (Test-Path -LiteralPath $tokenFile)) { continue }
            $token = [IO.File]::ReadAllText($tokenFile).Trim()
            try { $text = Invoke-CheckTool $port $token $body } catch { $lastError = "$_" }
        }
        Test-MediaImport $port $token $tokenDir

        $process.Refresh()
        $foreign = @($process.Modules | Where-Object {
                -not $_.FileName.StartsWith($stage + '\', [StringComparison]::OrdinalIgnoreCase) -and
                $_.FileName.StartsWith($CraftRoot.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase) })
        if ($foreign.Count -gt 0) { throw "インストール先の外の DLL を読んでいます: $($foreign.FileName -join ', ')" }

        # 応答は {"id":1,"jsonrpc":"2.0","result":{"tools":[...]}}。中身を作り直さず、そのまま写す
        $from = $text.IndexOf('{"tools":')
        if ($from -lt 0 -or -not $text.TrimEnd().EndsWith('}}')) { throw 'ツールの一覧の形が想定と違います' }
        $cache = '{"version":1,' + $text.TrimEnd().Substring($from + 1)
        $cache = $cache.Substring(0, $cache.Length - 1)
        $count = @(($cache | ConvertFrom-Json).tools).Count
        if ($count -lt 1) { throw 'ツールの一覧が空です' }
    } finally {
        # 自分が起動した物（作業フォルダの中のプログラム）だけを止める
        if ($process -and -not $process.HasExited) { [void]$process.CloseMainWindow(); [void]$process.WaitForExit(8000) }
        foreach ($left in Get-ProcessesUnder $stage) { Stop-Process -Id $left.Id -Force -ErrorAction SilentlyContinue; try { [void]$left.WaitForExit(5000) } catch { } }
        Remove-Item -Path (Join-Path $env:LOCALAPPDATA "$configName*") -Force -ErrorAction SilentlyContinue
        Remove-Folder $tokenDir
        Move-Item -LiteralPath $stage -Destination $packed
    }
    [void](New-Item -ItemType Directory -Force -Path (Split-Path -Parent $toolsFile))
    [IO.File]::WriteAllText($toolsFile, $cache, (New-Object Text.UTF8Encoding($false)))
    Write-Host "起動と素材の読み込みを確かめました（AI のツール $count 個）" -ForegroundColor Green
}

try {
    $begin = Get-Date
    Assert-Exists $sevenZip '7-Zip（Craft の dev-utils）'
    Assert-Exists $makensis 'NSIS（Craft の dev-utils）'

    $version = @(Get-SourceVersion)
    $commit = (& git -C $repo rev-parse --short HEAD)
    if ($LASTEXITCODE -ne 0) { throw 'git でコミットを読めません' }
    $dirty = [bool](& git -C $repo status --porcelain)
    $versionText = $version -join '.'
    $displayVersion = "$versionText ($($begin.ToString('yyyy-MM-dd HH:mm')), $commit$(if ($dirty) { '+' }))"
    $setup = Join-Path $OutputDir "Kdenlive-MCP-$versionText-$($begin.ToString('yyyyMMdd-HHmm'))-Setup.exe"
    Write-Host "Kdenlive (MCP) $displayVersion"
    if ($dirty) { Write-Warning 'コミットしていない変更があります。変更を含めて作ります（バージョンの表示に + が付きます）' }

    if ($Package) {
        Assert-Exists $Package 'パッケージ'
    } elseif ($SkipBuild) {
        $Package = Find-Package ([datetime]::MinValue)
        Write-Warning "ビルドを省き、前に作ったパッケージを使います: $Package"
    } else {
        Write-Step '1/4 Kdenlive をビルドしてパッケージにします'
        Invoke-CraftBuild
        $Package = Find-Package $begin
    }

    Write-Step '2/4 AI とつなぐ道具を足します'
    Remove-Folder $work
    [void](New-Item -ItemType Directory -Force -Path $stage)
    Invoke-Tool '展開' $sevenZip @('x', '-y', '-bso0', '-bsp0', "-o$stage", $Package)
    foreach ($name in 'kdenlive.exe', 'kdenlive_render.exe', 'melt.exe', 'ffmpeg.exe', 'ffprobe.exe') {
        Assert-Exists (Join-Path $stage "bin\$name") 'パッケージの中身'
    }
    Add-MissingDlls
    Assert-Redistributable
    Add-McpFiles (Join-Path $stage 'mcp')
    Add-Licenses

    if ($SkipCheck) {
        Write-Warning '起動の確認を省きます。ツールの一覧は、Kdenlive を最初に起動した時に AI へ届きます'
    } else {
        Write-Step '3/4 作った Kdenlive を起動して確かめます（ウィンドウが少しの間開きます）'
        Test-AndCollectTools (Join-Path $stage 'mcp\relay\tools-app-kdenlive.json')
    }

    Write-Step '4/4 インストーラーにします'
    $list = Join-Path $stage 'installed-files.txt'
    $names = @(Get-ChildItem -LiteralPath $stage -Force | ForEach-Object { $_.Name }) + 'installed-files.txt'
    [IO.File]::WriteAllLines($list, [string[]]($names | Select-Object -Unique), (New-Object Text.UTF8Encoding($false)))
    $sizeKb = [int]((Get-ChildItem -LiteralPath $stage -Recurse -File -Force | Measure-Object Length -Sum).Sum / 1KB)
    $bundle = Join-Path $work 'bundle'
    [void](New-Item -ItemType Directory -Path $bundle)
    Copy-Item -LiteralPath $sevenZip -Destination $bundle
    Invoke-Tool '圧縮' $sevenZip @('a', '-t7z', '-mx=7', '-bso0', '-bsp0', (Join-Path $bundle 'payload.7z'), (Join-Path $stage '*'))
    Invoke-Tool 'NSIS' $makensis @('/V2', '/INPUTCHARSET', 'UTF8', "/DOUTFILE=$setup", "/DSTAGE=$bundle", "/DSCRIPTS=$payload",
        "/DICON=$(Join-Path $repo 'data\icons\kdenlive.ico')", "/DDISPLAY_VERSION=$displayVersion",
        "/DFILE_VERSION=$(($version | ForEach-Object { [int]$_ }) -join '.').0", "/DINSTALL_KB=$sizeKb", (Join-Path $PSScriptRoot 'installer.nsi'))
    Assert-Exists $setup 'インストーラー'
    Remove-Folder $work

    Write-Host ''
    Write-Host 'インストーラーができました:' -ForegroundColor Green
    Write-Host "  $setup"
    Write-Host ("  {0:N0} MB / {1:N0} 分" -f ((Get-Item -LiteralPath $setup).Length / 1MB), ((Get-Date) - $begin).TotalMinutes)
    exit 0
} catch {
    Write-Host ''
    Write-Host "インストーラーを作れませんでした: $_" -ForegroundColor Red
    Write-Host $_.ScriptStackTrace -ForegroundColor DarkGray
    exit 1
}
