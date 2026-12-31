$ErrorActionPreference = 'Stop'
$p = Get-Process cs2 -ErrorAction Stop
$base = ($p.Modules | Where-Object { $_.ModuleName -eq 'client.dll' } | Select-Object -First 1).BaseAddress.ToInt64()
$dwEntityList = 40977808
$dwLocalPlayerPawn = 39185080
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
using System.Collections.Generic;

public static class CS2Probe {
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern IntPtr OpenProcess(int access, bool inherit, int pid);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool ReadProcessMemory(IntPtr h, IntPtr addr, byte[] buf, int size, out IntPtr read);
    static IntPtr h;
    static byte[] R(long a, int n) {
        byte[] b = new byte[n]; IntPtr r;
        if (!ReadProcessMemory(h, (IntPtr)a, b, n, out r)) return null;
        return b;
    }
    static long R64(long a) { var b = R(a, 8); return b == null ? 0 : BitConverter.ToInt64(b, 0); }
    static int R32(long a) { var b = R(a, 4); return b == null ? 0 : BitConverter.ToInt32(b, 0); }
    static string CStr(long a, int max) {
        var b = R(a, max); if (b == null) return "";
        int i = 0; while (i < max && b[i] != 0) i++;
        return Encoding.ASCII.GetString(b, 0, i);
    }
    public static string ClassName(long ent) {
        long vt = R64(ent); if (vt < 0x100000) return "";
        long col = R64(vt - 8); if (col < 0x100000) return "";
        int rva = R32(col + 0xC); if (rva <= 0) return "";
        string s = CStr(Base + rva + 0x10, 160);
        int i = s.IndexOf(".?AV"); if (i >= 0) s = s.Substring(i + 4);
        int at = s.IndexOf('@'); if (at >= 0) s = s.Substring(0, at);
        return s;
    }
    static bool Printable(string s) {
        foreach (char ch in s) if (ch < 0x20 || ch > 0x7E) return false;
        return s.Length > 0;
    }
    public static long Base;
    public static string Run(int pid, long baseAddr, int dwList, int dwPawn) {
        Base = baseAddr;
        h = OpenProcess(0x410, false, pid);
        if (h == IntPtr.Zero) return "OpenProcess failed";
        long ges = R64(baseAddr + dwList);
        long elist = R64(ges + 0x10);
        long pawn = R64(baseAddr + dwPawn);
        long pawnNode = R64(pawn + 0x330);
        var sb = new StringBuilder();
        sb.AppendLine("ges=0x" + ges.ToString("X") + " elist=0x" + elist.ToString("X") + " pawn=0x" + pawn.ToString("X"));
        var counts = new Dictionary<string,int>();
        int nonPlayer = 0, solid = 0, chunkOk = 0, chunkFail = 0, valClass = 0, totalIds = 0;
        byte[] chunkBuf = new byte[0x70 * 512];
        var seen = new HashSet<long>();
        for (int ci = 0; ci < 256; ci++) {
            long chunk = R64(elist + 8 * ci + 8);
            if (chunk < 0x100000) continue;
            IntPtr got; int bytesRead = 0;
            if (ReadProcessMemory(h, (IntPtr)chunk, chunkBuf, chunkBuf.Length, out got)) { chunkOk++; bytesRead = chunkBuf.Length; }
            else { chunkFail++; Array.Clear(chunkBuf, 0, chunkBuf.Length); }
            for (int item = 0; item < 512; item++) {
                if (ci == 0 && item == 0) continue;
                long ent;
                if (bytesRead > 0 && item * 0x70 < bytesRead) ent = BitConverter.ToInt64(chunkBuf, item * 0x70);
                else ent = R64(chunk + 0x70 * item);
                if (ent < 0x100000 || !seen.Add(ent)) continue;
                totalIds++;
                string cls = ClassName(ent);
                if (!Printable(cls)) continue;
                valClass++;
                if (counts.ContainsKey(cls)) counts[cls]++; else counts[cls] = 1;
                int hp = R32(ent + 0x34C), team = R32(ent + 0x3E7);
                if (hp > 0 && hp <= 100 && (team == 2 || team == 3)) continue; // player
                nonPlayer++;
                long colPtr = R64(ent + 0x340);
                if (colPtr < 0x100000) continue;
                var cb = R(colPtr, 0x70);
                if (cb == null) continue;
                byte sType = cb[0x5B];
                ushort sFlags = BitConverter.ToUInt16(cb, 0x5A);
                bool isSolid = (sType >= 1 && sType <= 4 && (sFlags & 0x0C) == 0);
                if (isSolid) solid++;
                if (isSolid || cls.IndexOf("Door", StringComparison.OrdinalIgnoreCase) >= 0
                    || cls.IndexOf("Prop", StringComparison.OrdinalIgnoreCase) >= 0
                    || cls.IndexOf("Smoke", StringComparison.OrdinalIgnoreCase) >= 0) {
                    float mnx = BitConverter.ToSingle(cb, 0x40), mny = BitConverter.ToSingle(cb, 0x44), mnz = BitConverter.ToSingle(cb, 0x48);
                    float mxx = BitConverter.ToSingle(cb, 0x4C), mxy = BitConverter.ToSingle(cb, 0x50), mxz = BitConverter.ToSingle(cb, 0x54);
                    long node = R64(ent + 0x330);
                    byte dorm = 0; float ox = 0, oy = 0, oz = 0;
                    if (node > 0x100000) {
                        var nb = R(node + 0x100, 0x10);
                        if (nb != null) dorm = nb[3];
                        var o = R(node + 0xC8, 12);
                        if (o != null) { ox = BitConverter.ToSingle(o, 0); oy = BitConverter.ToSingle(o, 4); oz = BitConverter.ToSingle(o, 8); }
                    }
                    sb.AppendLine(string.Format("cls={0} hp={1} team={2} sType={3} sFlags=0x{4:X} size=({5:F0},{6:F0},{7:F0}) dorm={8} o=({9:F0},{10:F0},{11:F0})",
                        cls, hp, team, sType, sFlags, mxx - mnx, mxy - mny, mxz - mnz, dorm, ox, oy, oz));
                }
            }
        }
        sb.AppendLine("chunkOk=" + chunkOk + " chunkFail=" + chunkFail + " totalIds=" + totalIds + " validClass=" + valClass + " nonPlayer=" + nonPlayer + " solid=" + solid);
        sb.AppendLine("--- class counts ---");
        var keys = new List<string>(counts.Keys);
        keys.Sort(delegate(string a, string b) { return counts[b].CompareTo(counts[a]); });
        for (int i = 0; i < keys.Count && i < 25; i++) sb.AppendLine(counts[keys[i]] + " " + keys[i]);
        return sb.ToString();
    }
}
"@
[CS2Probe]::Run($p.Id, $base, $dwEntityList, $dwLocalPlayerPawn)
