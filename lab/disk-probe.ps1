# disk-probe.ps1 - raw storage identifier surfaces for lab use (read-only).
# Prints what the kernel actually returns for a physical drive via:
#   - IOCTL_STORAGE_QUERY_PROPERTY StorageDeviceProperty
#   - IOCTL_STORAGE_QUERY_PROPERTY StorageDeviceUniqueIdProperty
#   - IOCTL_STORAGE_QUERY_PROPERTY StorageDeviceProtocolSpecificProperty (NVMe identify)
#   - IOCTL_SCSI_PASS_THROUGH_DIRECT INQUIRY standard / VPD 0x80 / VPD 0x83
# Output includes raw identifiers: run only inside the lab VM or keep the
# transcript local under runs/ on the laptop.
param(
    [string]$Path = '\\.\PhysicalDrive0',
    [string]$Section = 'all'
)
$ErrorActionPreference = 'Stop'
$src = @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class DiskProbe
{
    const uint GENERIC_READ = 0x80000000;
    const uint GENERIC_WRITE = 0x40000000;
    const uint FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2;
    const uint OPEN_EXISTING = 3;
    const uint IOCTL_STORAGE_QUERY_PROPERTY = 0x002D1400;
    const uint IOCTL_SCSI_PASS_THROUGH_DIRECT = 0x0004D014;

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr CreateFileW(string name, uint access, uint share, IntPtr sec, uint disp, uint flags, IntPtr templ);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(IntPtr h, uint code, byte[] inBuf, int inLen, byte[] outBuf, int outLen, out int ret, IntPtr ov);
    [DllImport("kernel32.dll")]
    static extern bool CloseHandle(IntPtr h);

    public static IntPtr Open(string path)
    {
        IntPtr h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, IntPtr.Zero, OPEN_EXISTING, 0, IntPtr.Zero);
        return h;
    }
    public static void Close(IntPtr h) { CloseHandle(h); }

    static string Asc(byte[] b, int off, int max)
    {
        if (off <= 0 || off >= b.Length) return "";
        int n = 0;
        while (off + n < b.Length && n < max && b[off + n] != 0) n++;
        return Encoding.ASCII.GetString(b, off, n);
    }
    static int U32(byte[] b, int off) { return BitConverter.ToInt32(b, off); }

    static byte[] Query(IntPtr h, int propId, int queryType, byte[] extra, int outLen)
    {
        int inLen = 12 + (extra == null ? 0 : extra.Length);
        byte[] inBuf = new byte[inLen];
        Array.Copy(BitConverter.GetBytes(propId), 0, inBuf, 0, 4);
        Array.Copy(BitConverter.GetBytes(queryType), 0, inBuf, 4, 4);
        if (extra != null) Array.Copy(extra, 0, inBuf, 8, extra.Length);
        byte[] outBuf = new byte[outLen];
        int ret = 0;
        bool ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, inBuf, inLen, outBuf, outLen, out ret, IntPtr.Zero);
        if (!ok) return null;
        if (ret <= 0 || ret > outLen) ret = outLen;
        byte[] r = new byte[ret];
        Array.Copy(outBuf, r, ret);
        return r;
    }

    public static string DeviceProperty(IntPtr h)
    {
        byte[] b = Query(h, 0, 0, null, 1024);
        if (b == null) return "err=" + Marshal.GetLastWin32Error();
        int vendor = U32(b, 12), product = U32(b, 16), rev = U32(b, 20), serial = U32(b, 24), bus = U32(b, 28);
        StringBuilder sb = new StringBuilder();
        sb.AppendLine("size=" + U32(b, 4) + " bus=" + bus);
        sb.AppendLine("vendor=[" + Asc(b, vendor, 64) + "]");
        sb.AppendLine("product=[" + Asc(b, product, 128) + "]");
        sb.AppendLine("revision=[" + Asc(b, rev, 64) + "]");
        sb.AppendLine("serial=[" + Asc(b, serial, 128) + "]");
        return sb.ToString();
    }

    static string AsciiRuns(byte[] b, int max)
    {
        StringBuilder sb = new StringBuilder();
        int i = 0, n = Math.Min(b.Length, max);
        while (i < n)
        {
            if (b[i] >= 0x20 && b[i] < 0x7f)
            {
                int s = i;
                while (i < n && b[i] >= 0x20 && b[i] < 0x7f) i++;
                if (i - s >= 4) sb.Append("  +0x" + s.ToString("X3") + " [" + Encoding.ASCII.GetString(b, s, i - s) + "]\n");
            }
            else i++;
        }
        return sb.ToString();
    }

    public static string DeviceIdProperty(IntPtr h)
    {
        byte[] b = Query(h, 2, 0, null, 4096);
        if (b == null) return "err=" + Marshal.GetLastWin32Error();
        StringBuilder sb = new StringBuilder();
        sb.AppendLine("bytes=" + b.Length + " ver=" + U32(b, 0) + " size=" + U32(b, 4) + " count=" + U32(b, 8));
        sb.Append(AsciiRuns(b, Math.Min(b.Length, 512)));
        for (int o = 0; o < Math.Min(b.Length, 0x80); o += 16)
        {
            sb.Append(o.ToString("X4") + ": ");
            for (int k = 0; k < 16 && o + k < b.Length; k++) sb.Append(b[o + k].ToString("X2") + " ");
            sb.AppendLine();
        }
        return sb.ToString();
    }

    public static string UniqueId(IntPtr h)
    {
        byte[] b = Query(h, 3, 0, null, 4096);
        if (b == null) return "err=" + Marshal.GetLastWin32Error();
        StringBuilder sb = new StringBuilder();
        sb.AppendLine("bytes=" + b.Length + " version=" + U32(b, 0) + " size=" + U32(b, 4) + " idDescSize=" + U32(b, 8) + " numIds=" + U32(b, 12));
        sb.Append(AsciiRuns(b, Math.Min(b.Length, 1200)));
        for (int o = 0; o < Math.Min(b.Length, 0x140); o += 16)
        {
            sb.Append(o.ToString("X4") + ": ");
            for (int k = 0; k < 16 && o + k < b.Length; k++) sb.Append(b[o + k].ToString("X2") + " ");
            sb.Append(" ");
            for (int k = 0; k < 16 && o + k < b.Length; k++) { byte c = b[o + k]; sb.Append(c >= 0x20 && c < 0x7f ? (char)c : '.'); }
            sb.AppendLine();
        }
        return sb.ToString();
    }

    static byte[] PsdInput(int proto, int dataType, int reqValue, int reqSub, int dataLen)
    {
        // STORAGE_PROTOCOL_SPECIFIC_DATA (40 bytes) as STORAGE_PROPERTY_QUERY.AdditionalParameters
        byte[] p = new byte[40];
        Array.Copy(BitConverter.GetBytes(proto), 0, p, 0, 4);
        Array.Copy(BitConverter.GetBytes(dataType), 0, p, 4, 4);
        Array.Copy(BitConverter.GetBytes(reqValue), 0, p, 8, 4);
        Array.Copy(BitConverter.GetBytes(reqSub), 0, p, 12, 4);
        Array.Copy(BitConverter.GetBytes(40), 0, p, 16, 4);
        Array.Copy(BitConverter.GetBytes(dataLen), 0, p, 20, 4);
        return p;
    }

    static string NvmeIdentifyParse(byte[] data)
    {
        if (data == null || data.Length < 72) return "short data";
        string sn = Encoding.ASCII.GetString(data, 4, 20).TrimEnd(' ', '\0');
        string mn = Encoding.ASCII.GetString(data, 24, 40).TrimEnd(' ', '\0');
        string fr = Encoding.ASCII.GetString(data, 64, 8).TrimEnd(' ', '\0');
        return "sn=[" + sn + "]\nmn=[" + mn + "]\nfr=[" + fr + "]";
    }

    public static string ProtocolSpecific(IntPtr h, int propId)
    {
        byte[] p = PsdInput(2, 1, 1, 0, 4096);
        byte[] b = Query(h, propId, 0, p, 8 + 40 + 4096 + 64);
        if (b == null) return "prop " + propId + " err=" + Marshal.GetLastWin32Error();
        int ver = U32(b, 0), size = U32(b, 4);
        int proto = U32(b, 8), dtype = U32(b, 12), reqv = U32(b, 16), reqs = U32(b, 20), off = U32(b, 24), len = U32(b, 28), fixedRet = U32(b, 32);
        StringBuilder sb = new StringBuilder();
        sb.AppendLine("prop=" + propId + " bytes=" + b.Length + " version=" + ver + " size=" + size + " proto=" + proto + " dataType=" + dtype + " req=0x" + reqv.ToString("X") + " sub=" + reqs + " dataOff=" + off + " dataLen=" + len + " fixedRet=" + fixedRet);
        int dataStart = 8 + off;
        if (off >= 40 && dataStart + 512 <= b.Length)
        {
            byte[] d = new byte[Math.Min(len, b.Length - dataStart)];
            Array.Copy(b, dataStart, d, 0, d.Length);
            sb.AppendLine(NvmeIdentifyParse(d));
        }
        else
        {
            sb.AppendLine("no protocol data parsed");
        }
        return sb.ToString();
    }

    [StructLayout(LayoutKind.Sequential)]
    struct SCSI_PASS_THROUGH_DIRECT
    {
        public ushort Length;
        public byte ScsiStatus, PathId, TargetId, Lun, CdbLength, SenseInfoLength, DataIn;
        public uint DataTransferLength;
        public uint TimeOutValue;
        public IntPtr DataBuffer;
        public uint SenseInfoOffset;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 16)] public byte[] Cdb;
    }

    static byte[] ScsiInquiry(IntPtr h, byte page, int alloc)
    {
        SCSI_PASS_THROUGH_DIRECT s = new SCSI_PASS_THROUGH_DIRECT();
        s.Length = (ushort)Marshal.SizeOf(typeof(SCSI_PASS_THROUGH_DIRECT));
        s.CdbLength = 6;
        s.SenseInfoLength = 0;
        s.DataIn = 1;
        s.DataTransferLength = (uint)alloc;
        s.TimeOutValue = 10;
        s.Cdb = new byte[16];
        s.Cdb[0] = 0x12;
        s.Cdb[1] = (byte)(page == 0 ? 0 : 1);
        s.Cdb[2] = page;
        s.Cdb[3] = 0;
        s.Cdb[4] = (byte)alloc;
        s.Cdb[5] = 0;
        byte[] data = new byte[alloc];
        IntPtr p = Marshal.AllocHGlobal(alloc);
        try
        {
            s.DataBuffer = p;
            int sz = Marshal.SizeOf(typeof(SCSI_PASS_THROUGH_DIRECT));
            byte[] buf = new byte[sz];
            IntPtr q = Marshal.AllocHGlobal(sz);
            try
            {
                Marshal.StructureToPtr(s, q, false);
                Marshal.Copy(q, buf, 0, sz);
                byte[] outBuf = new byte[sz];
                int ret = 0;
                bool ok = DeviceIoControl(h, IOCTL_SCSI_PASS_THROUGH_DIRECT, buf, sz, outBuf, sz, out ret, IntPtr.Zero);
                if (!ok) return null;
                Marshal.Copy(outBuf, 0, q, sz);
                SCSI_PASS_THROUGH_DIRECT o = (SCSI_PASS_THROUGH_DIRECT)Marshal.PtrToStructure(q, typeof(SCSI_PASS_THROUGH_DIRECT));
                if (o.ScsiStatus != 0) return null;
                Marshal.Copy(p, data, 0, alloc);
                return data;
            }
            finally { Marshal.FreeHGlobal(q); }
        }
        finally { Marshal.FreeHGlobal(p); }
    }

    [StructLayout(LayoutKind.Sequential)]
    struct SCSI_PASS_THROUGH
    {
        public ushort Length;
        public byte ScsiStatus, PathId, TargetId, Lun, CdbLength, SenseInfoLength, DataIn;
        public uint DataTransferLength;
        public uint TimeOutValue;
        public UIntPtr DataBufferOffset;
        public uint SenseInfoOffset;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 16)] public byte[] Cdb;
    }

    public static string InquiryBuffered(IntPtr h)
    {
        int sz = Marshal.SizeOf(typeof(SCSI_PASS_THROUGH));
        int alloc = 255;
        byte[] buf = new byte[sz + alloc];
        SCSI_PASS_THROUGH s = new SCSI_PASS_THROUGH();
        s.Length = (ushort)sz;
        s.CdbLength = 6;
        s.DataIn = 1;
        s.DataTransferLength = (uint)alloc;
        s.TimeOutValue = 10;
        s.DataBufferOffset = (UIntPtr)(uint)sz;
        s.Cdb = new byte[16];
        s.Cdb[0] = 0x12; s.Cdb[1] = 1; s.Cdb[2] = 0x80; s.Cdb[3] = 0; s.Cdb[4] = (byte)alloc; s.Cdb[5] = 0;
        IntPtr q = Marshal.AllocHGlobal(sz);
        try
        {
            Marshal.StructureToPtr(s, q, false);
            Marshal.Copy(q, buf, 0, sz);
            int ret = 0;
            bool ok = DeviceIoControl(h, 0x0004D004, buf, buf.Length, buf, buf.Length, out ret, IntPtr.Zero);
            if (!ok) return "buffered inquiry err=" + Marshal.GetLastWin32Error();
            int len = (buf[sz + 2] << 8) | buf[sz + 3];
            if (len > alloc) len = alloc;
            return "buffered vpd80 len=" + len + " [" + Encoding.ASCII.GetString(buf, sz + 4, len) + "]";
        }
        finally { Marshal.FreeHGlobal(q); }
    }

    [StructLayout(LayoutKind.Sequential)]
    struct ATA_PASS_THROUGH_EX
    {
        public ushort Length;
        public ushort AtaFlags;
        public byte PathId, TargetId, Lun, ReservedAsUchar;
        public uint DataTransferLength;
        public uint TimeOutValue;
        public uint ReservedAsUlong;
        public UIntPtr DataBufferOffset;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 8)] public byte[] PreviousTaskFile;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 8)] public byte[] CurrentTaskFile;
    }
    [StructLayout(LayoutKind.Sequential)]
    struct ATA_PASS_THROUGH_DIRECT
    {
        public ushort Length;
        public ushort AtaFlags;
        public byte PathId, TargetId, Lun, ReservedAsUchar;
        public uint DataTransferLength;
        public uint TimeOutValue;
        public uint ReservedAsUlong;
        public IntPtr DataBuffer;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 8)] public byte[] PreviousTaskFile;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 8)] public byte[] CurrentTaskFile;
    }

    public static string AtaIdentify(IntPtr h)
    {
        StringBuilder sb = new StringBuilder();
        // non-direct
        int sz = Marshal.SizeOf(typeof(ATA_PASS_THROUGH_EX));
        int alloc = 512;
        byte[] buf = new byte[sz + alloc];
        ATA_PASS_THROUGH_EX a = new ATA_PASS_THROUGH_EX();
        a.Length = (ushort)sz;
        a.AtaFlags = 0x02; // DATA_IN
        a.DataTransferLength = (uint)alloc;
        a.TimeOutValue = 10;
        a.DataBufferOffset = (UIntPtr)(uint)sz;
        a.PreviousTaskFile = new byte[8];
        a.CurrentTaskFile = new byte[8];
        a.CurrentTaskFile[6] = 0xEC;
        IntPtr q = Marshal.AllocHGlobal(sz);
        try
        {
            Marshal.StructureToPtr(a, q, false);
            Marshal.Copy(q, buf, 0, sz);
            int ret = 0;
            bool ok = DeviceIoControl(h, 0x0004D02C, buf, buf.Length, buf, buf.Length, out ret, IntPtr.Zero);
            if (!ok) sb.AppendLine("ata buffered err=" + Marshal.GetLastWin32Error());
            else sb.AppendLine("ata buffered " + AtaParse(buf, sz));
        }
        finally { Marshal.FreeHGlobal(q); }
        // direct
        int sz2 = Marshal.SizeOf(typeof(ATA_PASS_THROUGH_DIRECT));
        ATA_PASS_THROUGH_DIRECT d = new ATA_PASS_THROUGH_DIRECT();
        d.Length = (ushort)sz2;
        d.AtaFlags = 0x02;
        d.DataTransferLength = 512;
        d.TimeOutValue = 10;
        d.PreviousTaskFile = new byte[8];
        d.CurrentTaskFile = new byte[8];
        d.CurrentTaskFile[6] = 0xEC;
        IntPtr p = Marshal.AllocHGlobal(512);
        IntPtr q2 = Marshal.AllocHGlobal(sz2);
        try
        {
            d.DataBuffer = p;
            Marshal.StructureToPtr(d, q2, false);
            byte[] inb = new byte[sz2]; byte[] outb = new byte[sz2];
            Marshal.Copy(q2, inb, 0, sz2);
            int ret = 0;
            bool ok = DeviceIoControl(h, 0x0004D030, inb, sz2, outb, sz2, out ret, IntPtr.Zero);
            if (!ok) sb.AppendLine("ata direct err=" + Marshal.GetLastWin32Error());
            else
            {
                byte[] data = new byte[512];
                Marshal.Copy(p, data, 0, 512);
                sb.AppendLine("ata direct " + AtaParse(data, 0));
            }
        }
        finally { Marshal.FreeHGlobal(q2); Marshal.FreeHGlobal(p); }
        return sb.ToString();
    }

    static string AtaParse(byte[] b, int off)
    {
        Func<int, int, string> s = (o, n) =>
        {
            StringBuilder t = new StringBuilder();
            for (int k = 0; k + 1 < n; k += 2) { t.Append((char)b[off + o + k + 1]); t.Append((char)b[off + o + k]); }
            return t.ToString().Trim();
        };
        return "serial=[" + s(20, 20) + "] fw=[" + s(46, 8) + "] model=[" + s(54, 40) + "]";
    }

    public static string Inquiry(IntPtr h)
    {
        StringBuilder sb = new StringBuilder();
        byte[] std = ScsiInquiry(h, 0, 36);
        if (std == null) sb.AppendLine("std inquiry: err=" + Marshal.GetLastWin32Error());
        else sb.AppendLine("std: vendor=[" + Encoding.ASCII.GetString(std, 8, 8).TrimEnd() + "] product=[" + Encoding.ASCII.GetString(std, 16, 16).TrimEnd() + "] rev=[" + Encoding.ASCII.GetString(std, 32, 4).TrimEnd() + "]");
        byte[] v80 = ScsiInquiry(h, 0x80, 255);
        if (v80 == null) sb.AppendLine("vpd80: err=" + Marshal.GetLastWin32Error());
        else
        {
            int len = (v80[2] << 8) | v80[3];
            if (len > v80.Length - 4) len = v80.Length - 4;
            sb.AppendLine("vpd80: page=0x" + v80[1].ToString("X2") + " len=" + len + " [" + Encoding.ASCII.GetString(v80, 4, len) + "]");
        }
        byte[] v83 = ScsiInquiry(h, 0x83, 255);
        if (v83 == null) sb.AppendLine("vpd83: err=" + Marshal.GetLastWin32Error());
        else
        {
            int len = (v83[2] << 8) | v83[3];
            if (len > v83.Length - 4) len = v83.Length - 4;
            sb.AppendLine("vpd83: page=0x" + v83[1].ToString("X2") + " len=" + len);
            sb.Append(AsciiRuns(v83, 4 + len));
        }
        return sb.ToString();
    }
}
'@
Add-Type -TypeDefinition $src -Language CSharp
$h = [DiskProbe]::Open($Path)
if ($h -eq [IntPtr]::Zero -or $h -eq [IntPtr](-1)) { Write-Output ("open_failed=" + [Runtime.InteropServices.Marshal]::GetLastWin32Error()); exit 1 }
try {
    if ($Section -eq 'all' -or $Section -eq 'dev') { Write-Output "== device"; Write-Output ([DiskProbe]::DeviceProperty($h)) }
    if ($Section -eq 'all' -or $Section -eq 'uid') { Write-Output "== uniqueid"; Write-Output ([DiskProbe]::UniqueId($h)) }
    if ($Section -eq 'all' -or $Section -eq 'devid') { Write-Output "== deviceid"; Write-Output ([DiskProbe]::DeviceIdProperty($h)) }
    if ($Section -eq 'all' -or $Section -eq 'nvme') {
        Write-Output "== protocol-specific device"; Write-Output ([DiskProbe]::ProtocolSpecific($h, 50))
        Write-Output "== protocol-specific adapter"; Write-Output ([DiskProbe]::ProtocolSpecific($h, 49))
    }
    if ($Section -eq 'all' -or $Section -eq 'scsi') { Write-Output "== scsi inquiry"; Write-Output ([DiskProbe]::Inquiry($h)) }
    if ($Section -eq 'all' -or $Section -eq 'scsi-buf') { Write-Output "== scsi inquiry (buffered)"; Write-Output ([DiskProbe]::InquiryBuffered($h)) }
    if ($Section -eq 'all' -or $Section -eq 'ata') { Write-Output "== ata identify"; Write-Output ([DiskProbe]::AtaIdentify($h)) }
} finally { [DiskProbe]::Close($h) }
