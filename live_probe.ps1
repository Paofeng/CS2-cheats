# live_probe.ps1 - read cs2 memory, replicate the external's 8 sample rays, run probe_geo.exe
param([string]$Geo = 'C:\Users\Lenovo\source\repos\CS2-All\x64\Release\config\de_dust2_geo.bin',
      [string]$Probe = "$env:TEMP\probe_geo_build\probe_geo.exe")

Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class MP2 {
  [DllImport("kernel32.dll")] public static extern IntPtr OpenProcess(int a, bool b, int p);
  [DllImport("kernel32.dll")] public static extern bool ReadProcessMemory(IntPtr h, IntPtr addr, byte[] buf, int size, out IntPtr read);
}
"@

$cs2 = Get-Process cs2 -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $cs2) { 'no cs2'; exit 1 }
$cm = $cs2.Modules | Where-Object { $_.ModuleName -eq 'client.dll' } | Select-Object -First 1
$base = $cm.BaseAddress.ToInt64()
"client base = 0x{0:X}" -f $base

$j = Get-Content 'C:\Users\Lenovo\source\repos\CS2-All\x64\Release\output\offsets.json' -Raw | ConvertFrom-Json
$off = $j.'client.dll'
$procH = [MP2]::OpenProcess(0x0410, $false, $cs2.Id)

function ReadBytes([Int64]$addr, [int]$size) {
  $b = New-Object byte[] $size
  $r = [IntPtr]::Zero
  if (-not [MP2]::ReadProcessMemory($procH, [IntPtr]$addr, $b, $size, [ref]$r)) { return $null }
  return $b
}
function ReadU64([Int64]$addr) { $b = ReadBytes $addr 8; if ($b) { [BitConverter]::ToInt64($b,0) } else { 0 } }
function ReadI32([Int64]$addr) { $b = ReadBytes $addr 4; if ($b) { [BitConverter]::ToInt32($b,0) } else { 0 } }
function ReadV3([Int64]$addr) {
  $b = ReadBytes $addr 12
  if (-not $b) { return @(0.0,0.0,0.0) }
  return @([double][BitConverter]::ToSingle($b,0), [double][BitConverter]::ToSingle($b,4), [double][BitConverter]::ToSingle($b,8))
}

$lp = ReadU64 ($base + $off.dwLocalPlayerPawn)
if ($lp -eq 0) { 'no local player'; exit 1 }
$lnode = ReadU64 ($lp + 816)
$lpOrg = ReadV3 ($lnode + 200)
$vo = ReadV3 ($lp + 3936)
$myTeam = ReadI32 ($lp + 999)
$eye = @($lpOrg[0], $lpOrg[1], ($lpOrg[2] + $vo[2]))
"lp=0x{0:X} org=({1:N1} {2:N1} {3:N1}) vo.z={4:N1} eye=({5:N1} {6:N1} {7:N1}) team={8} hp={9}" -f $lp,$lpOrg[0],$lpOrg[1],$lpOrg[2],$vo[2],$eye[0],$eye[1],$eye[2],$myTeam,(ReadI32 ($lp+844))

$ges = ReadU64 ($base + $off.dwEntityList)
$elist = $ges + 0x10
$rays = New-Object System.Collections.Generic.List[string]
$entInfo = New-Object System.Collections.Generic.List[object]

for ($ci = 0; $ci -lt 256; $ci++) {
  $chunk = ReadU64 ($elist + 8*$ci + 8)
  if ($chunk -lt 0x100000) { continue }
  for ($item = 0; $item -lt 512; $item++) {
    if ($ci -eq 0 -and $item -eq 0) { continue }
    $ent = ReadU64 ($chunk + 0x70*$item)
    if ($ent -lt 0x100000 -or $ent -eq $lp) { continue }
    $hp = ReadI32 ($ent + 844); $tm = ReadI32 ($ent + 999)
    if ($hp -le 0 -or $hp -gt 100 -or ($tm -ne 2 -and $tm -ne 3)) { continue }
    $node = ReadU64 ($ent + 816); if ($node -lt 0x100000) { continue }
    $foot = ReadV3 ($node + 200)
    $ang  = ReadV3 ($node + 212)
    $bms = $node + 320
    $bArr = ReadU64 ($bms + 0x80); $bcnt = [int](ReadI32 ($bms + 0x90))
    $head = @($foot[0], $foot[1], $foot[2] + 72.0)
    if ($bArr -gt 0x100000 -and $bcnt -gt 6 -and $bcnt -le 200) {
      $bb = ReadBytes $bArr ([Math]::Min($bcnt,128) * 32)
      if ($bb) {
        $r0 = @([double][BitConverter]::ToSingle($bb,0), [double][BitConverter]::ToSingle($bb,4), [double][BitConverter]::ToSingle($bb,8))
        $o = 6*32
        $hx = [double][BitConverter]::ToSingle($bb,$o); $hy = [double][BitConverter]::ToSingle($bb,$o+4); $hz = [double][BitConverter]::ToSingle($bb,$o+8)
        if ((($hx-$r0[0])*($hx-$r0[0]) + ($hy-$r0[1])*($hy-$r0[1]) + ($hz-$r0[2])*($hz-$r0[2])) -lt 90000) { $head = @($hx,$hy,$hz) }
      }
    }
    $bodyH = $head[2] - $foot[2]
    if ($bodyH -lt 20 -or $bodyH -gt 120) { $head = @($foot[0], $foot[1], $foot[2] + 68.0); $bodyH = 68.0 }
    # right vector from ang (pitch=x, yaw=y, roll=z)
    $d2r = [Math]::PI/180.0
    $sp=[Math]::Sin($ang[0]*$d2r); $cp=[Math]::Cos($ang[0]*$d2r)
    $sy=[Math]::Sin($ang[1]*$d2r); $cy=[Math]::Cos($ang[1]*$d2r)
    $sr=[Math]::Sin($ang[2]*$d2r); $cr=[Math]::Cos($ang[2]*$d2r)
    $rgt = @((-1.0*$sr*$sp*$cy + -1.0*$cr*(-$sy)), (-1.0*$sr*$sp*$sy + -1.0*$cr*$cy), (-1.0*$sr*$cp))
    $pts = @(
      @($head[0], $head[1], $head[2]),
      @(($head[0]+$rgt[0]*2.2), ($head[1]+$rgt[1]*2.2), $head[2]),
      @(($head[0]-$rgt[0]*2.2), ($head[1]-$rgt[1]*2.2), $head[2]),
      @($foot[0], $foot[1], ($foot[2]+$bodyH*0.62)),
      @(($foot[0]+$rgt[0]*3.0), ($foot[1]+$rgt[1]*3.0), ($foot[2]+$bodyH*0.62)),
      @(($foot[0]-$rgt[0]*3.0), ($foot[1]-$rgt[1]*3.0), ($foot[2]+$bodyH*0.62)),
      @($foot[0], $foot[1], ($foot[2]+$bodyH*0.42)),
      @($foot[0], $foot[1], ($foot[2]+$bodyH*0.22))
    )
    $wt = @(3,1,1,2,1,1,1,1)
    $wvis = 0.0; $wtot = 0.0
    $lines = @()
    for ($si=0; $si -lt 8; $si++) {
      $wtot += $wt[$si]
      $dx = $eye[0]-$pts[$si][0]; $dy = $eye[1]-$pts[$si][1]; $dz = $eye[2]-$pts[$si][2]
      $len = [Math]::Sqrt($dx*$dx+$dy*$dy+$dz*$dz)
      if ($len -lt 6.0) { $wvis += $wt[$si]; $lines += "pt$si len=$([math]::Round($len,1)) NEAR"; continue }
      $rays.Add(("{0:F2} {1:F2} {2:F2} {3:F2} {4:F2} {5:F2}" -f $pts[$si][0],$pts[$si][1],$pts[$si][2],$eye[0],$eye[1],$eye[2]))
      $lines += "pt$si len=$([math]::Round($len,1))"
    }
    $entInfo.Add([pscustomobject]@{ name="ent$ci-$item"; hp=$hp; team=$tm; foot=$foot; head=$head; H=$bodyH; lines=($lines -join ' ') })
    if ($entInfo.Count -ge 3) { break }
  }
  if ($entInfo.Count -ge 3) { break }
}

"enemies captured: $($entInfo.Count)"
foreach ($e in $entInfo) {
  $mm = @($e.foot) | ForEach-Object { [math]::Round($_,0) }
  $hh = @($e.head) | ForEach-Object { [math]::Round($_,0) }
  "  {0} hp={1} team={2} foot=({3} {4} {5}) head=({6} {7} {8}) H={9:N0}" -f $e.name,$e.hp,$e.team,$mm[0],$mm[1],$mm[2],$hh[0],$hh[1],$hh[2],$e.H
  "     $($e.lines)"
}
"total rays: $($rays.Count)"

$argList = @($Geo) + ($rays | ForEach-Object { $_ -split ' ' })
$out = & $Probe @argList 2>&1 | Where-Object { $_ -like 'ray *' }
$i = 0
foreach ($r in $out) {
  "  [$i] $r"; $i++
}


