param(
    [string]$Nickname = 'CartDriverQA',
    [ValidateRange(1024, 65534)][int]$Port = 27352,
    [string]$RunId = ('cart-leave-pose-' + (Get-Date -Format 'yyyyMMdd-HHmmss')),
    [string]$RuntimeRoot,
    [string]$GamePath = 'D:\SteamLibrary\steamapps\common\KingdomComeDeliverance2'
)
$ErrorActionPreference = 'Stop'
$modRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$buildRoot = Join-Path $modRoot 'builds\build-64'
$bin = Join-Path $buildRoot 'bin'
if (-not (Select-String -LiteralPath (Join-Path $buildRoot 'CMakeCache.txt') -Pattern '^KCDC_AGENT_TESTING:BOOL=ON$' -Quiet)) {
    throw 'Build KCDCClient with -DKCDC_AGENT_TESTING=ON through builds\build.bat first.'
}
if (-not (Test-Path -LiteralPath (Join-Path $GamePath 'Bin\Win64MasterMasterSteamPGO\KingdomCome.exe'))) { throw 'GamePath must name the installed game directory.' }
if (Get-NetUDPEndpoint -LocalPort $Port -ErrorAction SilentlyContinue) { throw "Port $Port is in use; stop the previous QA server or select another port." }
$slots = Join-Path $modRoot 'scripts\kcdc-qa-slots.ps1'
$slotArgs = @{}
if ($RuntimeRoot) { $slotArgs.RuntimeRoot = $RuntimeRoot }

# Bundles are prepared in an ignored build directory, then staged into the permanent slots.
$bundles = Join-Path $modRoot ('builds\qa-bundles\' + $RunId)
$serverDir = Join-Path $bundles 'server'
$clientDir = Join-Path $bundles 'client'
New-Item -ItemType Directory -Path $serverDir, $clientDir | Out-Null
$clientExecutables = @('KCDCLauncher.exe', 'cef_subprocess.exe', 'crashpad_handler.exe', 'MafiaHubUpdater.exe')
foreach ($file in Get-ChildItem -LiteralPath $bin -File) {
    if ($file.Extension -eq '.dll') { Copy-Item -LiteralPath $file.FullName -Destination $serverDir }
    if ($file.Extension -in @('.dll', '.pak', '.dat', '.bin') -or $file.Name -in $clientExecutables -or $file.Name -in @('kcdc.patterns', 'steam_appid.txt', 'vk_swiftshader_icd.json')) {
        Copy-Item -LiteralPath $file.FullName -Destination $clientDir
    }
}
Copy-Item -LiteralPath (Join-Path $bin 'KCDCServer.exe') -Destination $serverDir
Copy-Item -LiteralPath (Join-Path $bin 'locales') -Destination $clientDir -Recurse
Copy-Item -LiteralPath (Join-Path $bin 'files') -Destination $clientDir -Recurse
New-Item -ItemType Directory -Path (Join-Path $serverDir 'resources') | Out-Null
Copy-Item -LiteralPath (Join-Path $bin 'resources\kcdc-gamemode') -Destination (Join-Path $serverDir 'resources') -Recurse
$entry = Join-Path $serverDir 'resources\kcdc-gamemode\dist\server'
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'cart_leave_pose.js') -Destination (Join-Path $entry 'cart_leave_pose_qa.js')
Add-Content -LiteralPath (Join-Path $entry 'index.js') -Value "`nrequire('./cart_leave_pose_qa.js')(commands);"
@{ game_executable_name = 'KingdomCome.exe'; game_path = $GamePath; game_path_manual = $false; mod_dll_name = 'KCDCClient.dll'; steam_app_id = 1771300 } | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $clientDir 'KCDC_launcher.json')
$config = Get-Content -LiteralPath (Join-Path $bin 'server.json') -Raw | ConvertFrom-Json
$config.port = $Port
$config.host = '127.0.0.1'
$config.mod.world_resources = @()
$config | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath (Join-Path $serverDir 'server.json')

& $slots -Action Stage -Slot server -RunId $RunId -Source $serverDir @slotArgs | Out-Null
& $slots -Action Stage -Slot client-a -RunId $RunId -Source $clientDir @slotArgs | Out-Null

$intent = 'Cart leave pose: server cart stays beside driver'
Write-Host "QA intent: $intent. Expected: after the driver trots a cart_b and climbs down at once, cart.position on the server stays within a few metres of the driver, and the server logs where the driver left it."
$server = & $slots -Action Launch -Slot server -RunId $RunId -Executable KCDCServer.exe @slotArgs | ConvertFrom-Json
$previousIntent = $env:KCDC_TEST_INTENT
try {
    $env:KCDC_TEST_INTENT = $intent
    $link = 'kcdc://127.0.0.1:' + $Port + '?nickname=' + [Uri]::EscapeDataString($Nickname)
    $client = & $slots -Action Launch -Slot client-a -RunId $RunId -Executable KCDCLauncher.exe -Arguments $link @slotArgs | ConvertFrom-Json
} finally { $env:KCDC_TEST_INTENT = $previousIntent }
$session = [ordered]@{ runId = $RunId; intent = $intent; nickname = $Nickname; port = $Port; serverPid = $server.processId; launcherPid = $client.processId; bundles = $bundles }
$session | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $bundles 'session.json')
$session | ConvertTo-Json
