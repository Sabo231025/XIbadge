# P5.3 pages.c split script (one-shot, delete after use)
# Content-anchor based boundaries; emits 4 new C files + trimmed pages.c
$ErrorActionPreference = 'Stop'
$p = 'e:\fun\badge\program\main\pages\pages.c'
$lines = [System.IO.File]::ReadAllLines($p, [System.Text.Encoding]::UTF8)

function Find-Re([string[]]$a, [string]$pattern, [int]$from = 0) {
    for ($i = $from; $i -lt $a.Count; $i++) { if ($a[$i] -match $pattern) { return $i } }
    throw "not found: $pattern"
}

$iWifi0   = Find-Re $lines '^static lv_obj_t \*wifi_screen;'
$iRound   = Find-Re $lines '^static void ui_obj_round_clip'
$iWifiAp  = Find-Re $lines '^static void wifi_page_apply_round_screen'
$iPwm     = Find-Re $lines '^void pwm_init\(void\)'
$iWifiDef = Find-Re $lines '^static void wifi_page_set_status' ($iPwm + 1)
$iSet     = Find-Re $lines '^/\* =+ [^= ]+ =+ \*/$'
$iGal     = Find-Re $lines '^#define GALLERY_MAX_IMGS'
$iHome    = Find-Re $lines '^static esp_err_t nvs_load_img_filename_fallback'
$iP6      = (Find-Re $lines 'P6 ') - 1

if ($lines[$iRound - 1] -ne '' -or $lines[$iWifiAp - 1] -ne '') { throw 'boundary check failed: blank anchor' }

$hdr = $lines[0..36]   # include block, 1-based lines 1..37

function Emit([string]$path, [string]$desc, [object[][]]$ranges) {
    $out = New-Object System.Collections.Generic.List[string]
    $out.Add("/* $desc")
    $out.Add(" * P5.3: split from pages.c (independent compilation unit).")
    $out.Add(" */")
    foreach ($l in $script:hdr) { $out.Add($l) }
    $out.Add('#include "pages_internal.h"')
    $out.Add('')
    $first = $true
    foreach ($r in $ranges) {
        if (-not $first) { $out.Add('') }
        $first = $false
        for ($i = $r[0]; $i -le $r[1]; $i++) { $out.Add($script:lines[$i]) }
    }
    [System.IO.File]::WriteAllLines($path, $out, (New-Object System.Text.UTF8Encoding($false)))
}

$dir = 'e:\fun\badge\program\main\pages'

Emit "$dir\pages_wifi.c" 'WiFi config page (scan list / password keyboard / connect flow)' @(
    ,@($iWifi0, ($iRound - 2))
    ,@($iWifiAp, ($iPwm - 2))
    ,@($iWifiDef, ($iSet - 2))
)

Emit "$dir\pages_settings.c" 'Settings page (brightness/sleep/volume/beep/factory-reset) + home settings btn + first-run hint' @(
    ,@($iSet, ($iGal - 2))
)

Emit "$dir\pages_gallery.c" 'Gallery page (thumb strip / main preview / background decode / swipe / delete)' @(
    ,@($iGal, ($iHome - 2))
)

Emit "$dir\pages_ui.c" 'Aux UI pages: toast / error box / status bar / BLE page / video page / about page / NFC pages / voice overlay / home quick btns / setup wizard' @(
    ,@($iP6, ($lines.Count - 1))
)

$out = New-Object System.Collections.Generic.List[string]
foreach ($l in $hdr) { $out.Add($l) }
$out.Add('#include "pages_internal.h"')
$out.Add('')
for ($i = 38; $i -le ($iWifi0 - 2); $i++) { $out.Add($lines[$i]) }
$out.Add('')
for ($i = ($iRound - 1); $i -le ($iWifiAp - 2); $i++) { $out.Add($lines[$i]) }
$out.Add('')
for ($i = $iPwm; $i -le ($iWifiDef - 2); $i++) { $out.Add($lines[$i]) }
$out.Add('')
for ($i = $iHome; $i -le ($iP6 - 2); $i++) { $out.Add($lines[$i]) }
[System.IO.File]::WriteAllLines($p, $out, (New-Object System.Text.UTF8Encoding($false)))

Write-Output ("anchors: wifi0={0} round={1} wifiAp={2} pwm={3} wifiDef={4} set={5} gal={6} home={7} p6={8} total={9}" -f $iWifi0,$iRound,$iWifiAp,$iPwm,$iWifiDef,$iSet,$iGal,$iHome,$iP6,$lines.Count)
Get-ChildItem $dir -Filter *.c | ForEach-Object { "{0}  {1} lines" -f $_.Name, ([System.IO.File]::ReadAllLines($_.FullName).Count) }
