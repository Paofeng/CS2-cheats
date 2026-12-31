$ErrorActionPreference = 'Stop'
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class M {
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr OpenProcess(int a, bool b, int pid);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern bool ReadProcessMemory(IntPtr h, long addr, byte[] buf, int size, out IntPtr read);
  public static IntPtr H;
  public static byte[] R(long addr, int n){ var b=new byte[n]; IntPtr r; if(!ReadProcessMemory(H, addr, b, n, out r)) return null; return b; }
  public static long U64(long a){ var b=R(a,8); return b==null?0:BitConverter.ToInt64(b,0); }
  public static int U32(long a){ var b=R(a,4); return b==null?0:BitConverter.ToInt32(b,0); }
  public static int U16(long a){ var b=R(a,2); return b==null?0:BitConverter.ToUInt16(b,0); }
  public static byte U8(long a){ var b=R(a,1); return b==null?(byte)0:b[0]; }
}
"@

$out = 'C:\Users\Lenovo\source\repos\CS2-All\x64\Release\output'
$off = Get-Content "$out\offsets.json" -Raw | ConvertFrom-Json
$cd = Get-Content "$out\client_dll.json" -Raw | ConvertFrom-Json

function F($cls, $f) { $cd.classes.$cls.fields.$f }

$procs = Get-Process cs2 -ErrorAction SilentlyContinue
$p = $procs | Select-Object -First 1
if (-not $p) { 'ERROR no cs2'; exit 1 }
$client = $p.Modules | Where-Object { $_.ModuleName -eq 'client.dll' } | Select-Object -First 1
if (-not $client) { 'ERROR no client.dll module'; exit 1 }
[M]::H = [M]::OpenProcess(0x0010 + 0x0400, $false, $p.Id)
$cb = $client.BaseAddress.ToInt64()
"cs2 pid=$($p.Id) client=0x{0:X}" -f $cb
$dwLPP = [int64]$off.dwLocalPlayerPawn
$dwEL  = [int64]$off.dwEntityList
$dwLPC = [int64]$off.dwLocalPlayerController
"dwLocalPlayerPawn=0x{0:X} dwEntityList=0x{1:X}" -f @($dwLPP,$dwEL)

$lp = [M]::U64($cb + $dwLPP)
$ctrl = [M]::U64($cb + $dwLPC)
"lp=0x{0:X} ctrl=0x{1:X}" -f @($lp,$ctrl)
if ($lp -le 0x100000) { 'lp invalid'; exit 1 }
$hp = [M]::U32($lp + [int64](F 'C_BaseEntity' 'm_iHealth'))
$team = [M]::U32($lp + [int64](F 'C_BaseEntity' 'm_iTeamNum'))
$flags = [M]::U32($lp + [int64](F 'C_BaseEntity' 'm_fFlags'))
$mScopedOff = [int64](F 'C_CSPlayerPawn' 'm_bIsScoped')
$scoped = [M]::U8($lp + $mScopedOff)
"hp=$hp team=$team flags=0x{0:X} scopedByte(off=0x{1:X})=$scoped" -f @($flags,$mScopedOff)
$wsOff = [int64](F 'C_BasePlayerPawn' 'm_pWeaponServices')
$ws = [M]::U64($lp + $wsOff)
"wsOff=0x{0:X} ws=0x{1:X}" -f @($wsOff,$ws)
if ($ws -le 0x100000) { 'ws invalid'; exit 1 }
$hActOff = [int64](F 'CPlayer_WeaponServices' 'm_hActiveWeapon')
$wh = [M]::U32($ws + $hActOff) -band 0x7FFF
"hActiveWeapon rawIdx=$wh (0x{0:X})" -f $wh
$clipOff = [int64](F 'C_BasePlayerWeapon' 'm_iClip1')
$recoilOff = [int64](F 'C_BasePlayerWeapon' 'm_iRecoilIndex')
$amOff = [int64](F 'C_EconEntity' 'm_AttributeManager')
$itemOff = [int64](F 'C_AttributeContainer' 'm_Item')
$defOff = [int64](F 'C_EconItemView' 'm_iItemDefinitionIndex')
"clipOff=0x{0:X} recoilOff=0x{1:X} am=0x{2:X} item=0x{3:X} def=0x{4:X}" -f @($clipOff,$recoilOff,$amOff,$itemOff,$defOff)

$ges = [M]::U64($cb + $dwEL)
$elist = [M]::U64($ges + 0x10)
"ges=0x{0:X} elist=0x{1:X}" -f @($ges,$elist)
for ($o=0; $o -lt 0x40; $o+=8) { "ges+0x{0:X} = 0x{1:X}" -f @($o,[M]::U64($ges+$o)) }
for ($o=0; $o -lt 0x20; $o+=8) { "elist[+0x{0:X}] = 0x{1:X}" -f @($o,[M]::U64($elist+$o)) }

foreach ($cand in @(@('widx', $wh), @('widx+5119', $wh+5119), @('widx+512', $wh+512), @('widx-512', $wh-512), @('widx-1', $wh-1))) {
  $name = $cand[0]; $I = [int64]$cand[1]
  $chunk = [M]::U64($elist + 8 * ($I -shr 9) + 8)
  $ent = [M]::U64($chunk + 0x70 * ($I -band 0x1FF))
  $clip = [M]::U32($ent + $clipOff)
  $rec = [M]::U32($ent + $recoilOff)
  $def = [M]::U16($ent + $amOff + $itemOff + $defOff)
  $attr = [M]::U64($ent + $amOff)
  $item = [M]::U64($attr + $itemOff)
  "{0,-10} I={1,6} chunk=0x{2:X} ent=0x{3:X} clip={4} rec={5} attr=0x{6:X} item=0x{7:X} def={8}" -f @($name,$I,$chunk,$ent,$clip,$rec,$attr,$item,$def)
}

# also standard layout used by many sources: chunk = [ges + 0x10 + 8*(I>>9)]
foreach ($cand in @(@('std+widx', $wh), @('std+widx+5119', $wh+5119))) {
  $name = $cand[0]; $I = [int64]$cand[1]
  $chunk = [M]::U64($ges + 0x10 + 8 * ($I -shr 9))
  $ent = [M]::U64($chunk + 0x70 * ($I -band 0x1FF))
  $def = [M]::U16($ent + $amOff + $itemOff + $defOff)
  "{0,-14} I={1,6} chunk=0x{2:X} ent=0x{3:X} def={4}" -f @($name,$I,$chunk,$ent,$def)
}
