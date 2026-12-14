param(
    [Parameter(Mandatory = $true)][string]$OutputPath,
    [string]$ComparePath = "",
    [int]$ProcessId = 0
)

$ErrorActionPreference = 'Stop'
if (-not $ProcessId) {
    $target = Get-Process LEGOMARVEL | Select-Object -First 1
    if (-not $target) { throw 'LEGOMARVEL.exe não está em execução.' }
    $ProcessId = $target.Id
}

$source = @'
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

public static class LmshMemoryScan {
    [StructLayout(LayoutKind.Explicit, Size = 48)]
    private struct Mbi64 {
        [FieldOffset(0)] public ulong BaseAddress;
        [FieldOffset(8)] public ulong AllocationBase;
        [FieldOffset(16)] public uint AllocationProtect;
        [FieldOffset(24)] public ulong RegionSize;
        [FieldOffset(32)] public uint State;
        [FieldOffset(36)] public uint Protect;
        [FieldOffset(40)] public uint Type;
    }

    private struct Vector3 { public float X, Y, Z; }

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern UIntPtr VirtualQueryEx(IntPtr process, IntPtr address, out Mbi64 info, UIntPtr length);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool ReadProcessMemory(IntPtr process, IntPtr address, byte[] buffer, UIntPtr size, out UIntPtr read);

    private const uint PROCESS_VM_READ = 0x0010;
    private const uint PROCESS_QUERY_INFORMATION = 0x0400;
    private const uint MEM_COMMIT = 0x1000;
    private const uint PAGE_NOACCESS = 0x01;
    private const uint PAGE_GUARD = 0x100;
    private const uint PAGE_READONLY = 0x02;
    private const uint PAGE_READWRITE = 0x04;
    private const uint PAGE_WRITECOPY = 0x08;
    private const uint PAGE_EXECUTE_READ = 0x20;
    private const uint PAGE_EXECUTE_READWRITE = 0x40;
    private const uint PAGE_EXECUTE_WRITECOPY = 0x80;
    private const int ChunkSize = 1024 * 1024;

    private static bool Readable(uint protect) {
        if ((protect & PAGE_GUARD) != 0) return false;
        uint kind = protect & 0xff;
        return kind == PAGE_READONLY || kind == PAGE_READWRITE || kind == PAGE_WRITECOPY ||
               kind == PAGE_EXECUTE_READ || kind == PAGE_EXECUTE_READWRITE || kind == PAGE_EXECUTE_WRITECOPY;
    }

    private static float F32(byte[] b, int at) { return BitConverter.ToSingle(b, at); }
    private static bool Plausible(float f) { return !float.IsNaN(f) && !float.IsInfinity(f) && Math.Abs(f) <= 10000.0f; }

    private static Dictionary<uint, Vector3> Load(string path) {
        var result = new Dictionary<uint, Vector3>();
        if (String.IsNullOrWhiteSpace(path) || !File.Exists(path)) return result;
        using (var reader = new StreamReader(path)) {
            string line;
            while ((line = reader.ReadLine()) != null) {
                var p = line.Split(',');
                if (p.Length != 4) continue;
                uint address; float x, y, z;
                if (UInt32.TryParse(p[0], NumberStyles.HexNumber, CultureInfo.InvariantCulture, out address) &&
                    Single.TryParse(p[1], NumberStyles.Float, CultureInfo.InvariantCulture, out x) &&
                    Single.TryParse(p[2], NumberStyles.Float, CultureInfo.InvariantCulture, out y) &&
                    Single.TryParse(p[3], NumberStyles.Float, CultureInfo.InvariantCulture, out z))
                    result[address] = new Vector3 { X = x, Y = y, Z = z };
            }
        }
        return result;
    }

    public static string Scan(int pid, string outputPath, string comparePath) {
        var previous = Load(comparePath);
        string diffPath = outputPath + ".diff.csv";
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(outputPath)));
        IntPtr process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, false, pid);
        if (process == IntPtr.Zero) throw new InvalidOperationException("OpenProcess falhou: " + Marshal.GetLastWin32Error());
        long candidates = 0, changed = 0, bytesReadTotal = 0;
        var buffer = new byte[ChunkSize + 8];
        try {
            using (var writer = new StreamWriter(outputPath, false, new UTF8Encoding(false)))
            using (var diff = new StreamWriter(diffPath, false, new UTF8Encoding(false))) {
                ulong cursor = 0x10000;
                while (cursor < 0x7fff0000UL) {
                    Mbi64 mbi;
                    var queried = VirtualQueryEx(process, new IntPtr(unchecked((long)cursor)), out mbi, new UIntPtr(48));
                    if (queried == UIntPtr.Zero) break;
                    ulong start = mbi.BaseAddress;
                    ulong end = start + mbi.RegionSize;
                    if (end <= cursor) break;
                    if (mbi.State == MEM_COMMIT && Readable(mbi.Protect) && mbi.Type == 0x20000) {
                        ulong pos = start;
                        while (pos < end) {
                            int request = (int)Math.Min((ulong)ChunkSize, end - pos);
                            UIntPtr got;
                            bool ok = ReadProcessMemory(process, new IntPtr(unchecked((long)pos)), buffer, new UIntPtr((uint)request), out got);
                            int actual = ok ? (int)got.ToUInt64() : 0;
                            if (actual >= 12) {
                                bytesReadTotal += actual;
                                for (int i = 0; i + 12 <= actual; i += 4) {
                                    float x = F32(buffer, i), y = F32(buffer, i + 4), z = F32(buffer, i + 8);
                                    if ((!x.Equals(0.0f) || !y.Equals(0.0f) || !z.Equals(0.0f)) && Plausible(x) && Plausible(y) && Plausible(z)) {
                                        uint address = unchecked((uint)(pos + (ulong)i));
                                        writer.Write(address.ToString("X8", CultureInfo.InvariantCulture));
                                        writer.Write(','); writer.Write(x.ToString("R", CultureInfo.InvariantCulture));
                                        writer.Write(','); writer.Write(y.ToString("R", CultureInfo.InvariantCulture));
                                        writer.Write(','); writer.WriteLine(z.ToString("R", CultureInfo.InvariantCulture));
                                        candidates++;
                                        Vector3 old;
                                        if (previous.TryGetValue(address, out old) &&
                                            (Math.Abs(old.X - x) > 0.05f || Math.Abs(old.Y - y) > 0.05f || Math.Abs(old.Z - z) > 0.05f)) {
                                            diff.Write(address.ToString("X8", CultureInfo.InvariantCulture));
                                            diff.Write(','); diff.Write(x.ToString("R", CultureInfo.InvariantCulture));
                                            diff.Write(','); diff.Write(y.ToString("R", CultureInfo.InvariantCulture));
                                            diff.Write(','); diff.Write(z.ToString("R", CultureInfo.InvariantCulture));
                                            diff.Write(','); diff.Write((x - old.X).ToString("R", CultureInfo.InvariantCulture));
                                            diff.Write(','); diff.Write((y - old.Y).ToString("R", CultureInfo.InvariantCulture));
                                            diff.Write(','); diff.WriteLine((z - old.Z).ToString("R", CultureInfo.InvariantCulture));
                                            changed++;
                                        }
                                    }
                                }
                            }
                            pos += (ulong)request;
                        }
                    }
                    cursor = end;
                }
            }
        } finally { CloseHandle(process); }
        return "PID=" + pid + "; bytes=" + bytesReadTotal + "; vectors=" + candidates + "; changed=" + changed + "; snapshot=" + outputPath + "; diff=" + diffPath;
    }
}
'@

Add-Type -TypeDefinition $source -Language CSharp
[LmshMemoryScan]::Scan($ProcessId, $OutputPath, $ComparePath)
