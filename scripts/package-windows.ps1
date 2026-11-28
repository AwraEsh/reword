$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Version = (Get-Content -LiteralPath "$Root/build/reword-version.txt" -Raw).Trim()
if ($Version -cnotmatch '\A[0-9]+\.[0-9]+\.[0-9]+\z') {
    throw 'Expected a three-part version from the configured Reword build.'
}
$Stage = Join-Path $Root 'dist/windows'
New-Item -ItemType Directory -Force $Stage | Out-Null
Copy-Item "$Root/build/Release/reword.exe" $Stage
$BrowserHost = Join-Path $Root 'build/Release/reword-browser-host.exe'
if (!(Test-Path -LiteralPath $BrowserHost -PathType Leaf)) {
    throw 'Build the Windows package with REWORD_BROWSER_HOST=ON.'
}
Copy-Item -LiteralPath $BrowserHost -Destination $Stage
$Browser = Join-Path $Stage 'browser'
New-Item -ItemType Directory -Force $Browser | Out-Null
Copy-Item -LiteralPath "$Root/browser/chromium" -Destination $Browser -Recurse -Force
windeployqt --release --no-translations --qmldir "$Root/qml" "$Stage/reword.exe"
if ($LASTEXITCODE -ne 0) { throw 'Qt deployment failed' }
# Store explicitly uses QSQLITE. Do not ship unused database clients whose
# external runtimes are not part of Reword (PostgreSQL, Mimer, ODBC).
$SqlDrivers = Join-Path $Stage 'sqldrivers'
if (-not (Test-Path -LiteralPath "$SqlDrivers/qsqlite.dll" -PathType Leaf)) {
    throw 'The required bundled SQLite driver is missing'
}
Get-ChildItem -LiteralPath $SqlDrivers -File -Filter '*.dll' |
    Where-Object { $_.Name -ne 'qsqlite.dll' } |
    Remove-Item -Force
Copy-Item "$env:VCPKG_INSTALLATION_ROOT/installed/x64-windows/bin/*hunspell*.dll" $Stage
New-Item -ItemType Directory -Force "$Stage/dictionaries" | Out-Null
Copy-Item "$Root/assets/dictionaries/*" "$Stage/dictionaries"
New-Item -ItemType Directory -Force "$Stage/licenses" | Out-Null
Copy-Item "$Root/THIRD_PARTY.md","$Root/LICENSE" "$Stage/licenses"
# Ship the VC runtime beside the executable; no machine-wide runtime installer.
$Crt = Get-ChildItem 'C:/Program Files/Microsoft Visual Studio/2022/*/VC/Redist/MSVC/*/x64/Microsoft.VC143.CRT' -Directory | Sort-Object FullName -Descending | Select-Object -First 1
if (-not $Crt) { throw 'VC runtime directory not found' }
Copy-Item "$($Crt.FullName)/*.dll" $Stage
# Keep material evidence outside the installer stage until source/notice mapping is complete.
$QtRoot = Split-Path -Parent (Split-Path -Parent (Get-Command windeployqt).Source)
$Materials = Join-Path $Root 'dist/windows-materials'
python "$PSScriptRoot/package_windows_audit.py" --stage $Stage --application "$Root/build/Release/reword.exe" --additional-application $BrowserHost --vendor "qt=$QtRoot" --vendor "vcpkg=$env:VCPKG_INSTALLATION_ROOT/installed" --vendor "vc-runtime=$($Crt.FullName)" --system-directory "$env:WINDIR/System32" --output $Materials
if ($LASTEXITCODE -ne 0) { throw 'Windows material audit failed' }
$QtVersion = & "$QtRoot/bin/qmake.exe" -query QT_VERSION
if ($LASTEXITCODE -ne 0) { throw 'Qt SDK version query failed' }
$VcpkgCommit = git -C $env:VCPKG_INSTALLATION_ROOT rev-parse HEAD
if ($LASTEXITCODE -ne 0) { throw 'vcpkg checkout identity is unavailable' }
$Packages = vcpkg list
if ($LASTEXITCODE -ne 0) { throw 'Installed vcpkg inventory is unavailable' }
@{
  schemaVersion = 1
  qtSdkVersion = "$QtVersion".Trim()
  vcpkgCheckoutCommit = "$VcpkgCommit".Trim()
  installedVcpkgPackages = @($Packages)
  cachedPackageBinding = 'not-established-by-checkout-identity'
  releaseReady = $false
} | ConvertTo-Json -Depth 5 | Set-Content -Encoding utf8 "$Materials/vendor-versions.json"
# Only uninstall files shipped by us; preserve anything the user adds later.
$Uninstall = @()
Get-ChildItem $Stage -File -Recurse | ForEach-Object {
  $Relative = $_.FullName.Substring($Stage.Length + 1)
  $Uninstall += 'Delete "$INSTDIR\' + $Relative + '"'
}
Get-ChildItem $Stage -Directory -Recurse | Sort-Object { $_.FullName.Length } -Descending | ForEach-Object {
  $Relative = $_.FullName.Substring($Stage.Length + 1)
  $Uninstall += 'RMDir "$INSTDIR\' + $Relative + '"'
}
$Uninstall | Set-Content -Encoding utf8 "$Root/dist/uninstall-files.nsh"
$Nsis = 'C:/Program Files (x86)/NSIS/makensis.exe' 
if (-not (Test-Path $Nsis)) { choco install nsis -y --no-progress }
& $Nsis "/DROOT=$Root" "/DREWORD_VERSION=$Version" "$Root/packaging/windows.nsi"
if ($LASTEXITCODE -ne 0) { throw 'Installer creation failed' }
