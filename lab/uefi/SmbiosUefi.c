// smbios.c - hwid-lab Phase 3 UEFI SMBIOS layer (freestanding, no CRT/EDK2).
//
// Runs before Windows Boot Manager as a one-shot firmware boot application
// (bcdedit copy of {bootmgr} + path override, one-shot {fwbootmgr} bootsequence).
// Modes, selected by \EFI\hwidlab\smbios-config.txt (mode=probe|patch, seed=...):
//
//   probe  Dump the firmware SMBIOS entry point(s), walk the structure table,
//          write a text report + raw table to the ESP, then chainload Windows.
//   patch  Same, then deterministically rewrite a copy of the table from seed:
//            Type 1  Serial Number, UUID, SKU Number, Family
//            Type 2  Serial Number            (only if the firmware has one)
//            Type 3  Serial Number
//            Type 17 Serial Number, Part Number (each populated DIMM/device,
//                    index-based; Size == 0 empty slots are skipped)
//          re-serialize, build new SMBIOS 3.0 and/or 2.1 entry points, replace
//          the UEFI configuration tables via InstallConfigurationTable, write
//          the report + raw before/after tables, then chainload Windows.
//   copy   Diagnostic: re-install an unchanged relocated copy of the table
//          (isolates Windows acceptance of a relocated table from content).
//
// Optional config keys:
//   fields=<decimal bitmask>  limits what patch rewrites (1=T1 strings,
//                             2=T1 UUID, 4=T3 serial, 8=T17, 16=T2; default 31)
//   chain=skip                diagnostic: write the report and return to the
//                             firmware instead of chainloading Windows
//
// Derivation (mirrors HwidCtl.cpp conventions):
//   hash   = SHA-256("hwidlab/smbios/v1/" + domain + ":" + seed)
//   token  = first N symbols of hash bytes & 31 over Crockford base32
//            "0123456789ABCDEFGHJKMNPQRSTVWXYZ"
//   UUID   = first 16 hash bytes, RFC 4122 version 4 / variant bits, stored
//            in SMBIOS little-endian layout (so WMI shows the standard string)
//   domains: system-uuid, system-serial, system-sku, system-family,
//            baseboard-serial, chassis-serial, memory-serial:<n>, memory-part:<n>
//
// Firmware changes are volatile: the original table lives in firmware memory
// and is restored on every normal boot; `vmctl reset` discards the clone.
//
// Output files (on the ESP, \EFI\hwidlab\):
//   smbios-report.txt      human-readable log of the run
//   smbios-raw-before.bin  raw structure table as the firmware provided it
//   smbios-raw-after.bin   rebuilt table (patch mode only)
//   smbios-chainload-failed.txt  only if LoadImage/StartImage of bootmgfw failed

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef u64 UINTN;
typedef u64 EFI_STATUS;
typedef void *EFI_HANDLE;
#define EFI_SUCCESS 0ULL

typedef struct { u32 d1; u16 d2; u16 d3; u8 d4[8]; } GUID;
typedef struct { GUID VendorGuid; void *VendorTable; } CONFIG_TABLE;
typedef struct { u64 Sig; u32 Rev; u32 HdrSize; u32 Crc; u32 Res; } TABLE_HDR;

typedef struct {
    TABLE_HDR Hdr;
    u16 *FwVendor;
    u32 FwRev;
    u32 Pad0;
    EFI_HANDLE ConInHandle;
    void *ConIn;
    EFI_HANDLE ConOutHandle;
    void *ConOut;
    EFI_HANDLE StdErrHandle;
    void *StdErr;
    void *RuntimeServices;
    void *BootServices;
    UINTN NumberOfTableEntries;
    CONFIG_TABLE *ConfigurationTable;
} SYSTEM_TABLE;

typedef struct {
    void *Reset;
    EFI_STATUS (*OutputString)(void *This, u16 *String);
} TEXT_OUT;

typedef struct {
    u64 Revision;
    EFI_STATUS (*OpenVolume)(void *This, void **Root);
} SFS;

typedef struct {
    u64 Revision;
    EFI_STATUS (*Open)(void *This, void **NewHandle, u16 *Name, u64 Mode, u64 Attr);
    EFI_STATUS (*Close)(void *This);
    EFI_STATUS (*Delete)(void *This);
    EFI_STATUS (*Read)(void *This, UINTN *Size, void *Buf);
    EFI_STATUS (*Write)(void *This, UINTN *Size, void *Buf);
} FILE_PROTO;

typedef struct {
    u64 Revision;
    EFI_HANDLE ParentHandle;
    SYSTEM_TABLE *SystemTable;
    EFI_HANDLE DeviceHandle;
    void *FilePath;
    void *Reserved;
    u32 LoadOptionsSize;
    u32 Pad1;
    void *LoadOptions;
    void *ImageBase;
    u64 ImageSize;
    u32 ImageCodeType;
    u32 ImageDataType;
    void *Unload;
} LOADED_IMAGE;

typedef struct {
    TABLE_HDR Hdr;
    void *RaiseTPL;
    void *RestoreTPL;
    EFI_STATUS (*AllocatePages)(u32 Type, u32 MemType, UINTN Pages, u64 *Memory);
    EFI_STATUS (*FreePages)(u64 Memory, UINTN Pages);
    void *GetMemoryMap;
    EFI_STATUS (*AllocatePool)(u32 PoolType, UINTN Size, void **Buffer);
    EFI_STATUS (*FreePool)(void *Buffer);
    void *CreateEvent;
    void *SetTimer;
    void *WaitForEvent;
    void *SignalEvent;
    void *CloseEvent;
    void *CheckEvent;
    void *InstallProtocolInterface;
    void *ReinstallProtocolInterface;
    void *UninstallProtocolInterface;
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE Handle, GUID *Protocol, void **Interface);
    void *Reserved;
    void *RegisterProtocolNotify;
    void *LocateHandle;
    void *LocateDevicePath;
    EFI_STATUS (*InstallConfigurationTable)(GUID *Guid, void *Table);
    EFI_STATUS (*LoadImage)(u8 BootPolicy, EFI_HANDLE ParentImageHandle, void *DevicePath,
                            void *SourceBuffer, UINTN SourceSize, EFI_HANDLE *ImageHandle);
    EFI_STATUS (*StartImage)(EFI_HANDLE ImageHandle, UINTN *ExitDataSize, u16 **ExitData);
} BOOT_SERVICES;

// ---------------------------------------------------------------------------
// GUIDs (16-byte layout matches the EFI_GUID binary form)
// ---------------------------------------------------------------------------
static GUID gLoadedImage = {0x5B1B31A1, 0x9562, 0x11D2, {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static GUID gSfs = {0x964E5B22, 0x6459, 0x11D2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static GUID gDevicePathGuid = {0x09576E91, 0x6D3F, 0x11D2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static GUID gSmbios2Guid = {0xEB9D2D31, 0x2D88, 0x11D3, {0x9A, 0x16, 0x00, 0x90, 0x27, 0x3F, 0xC1, 0x4D}};
static GUID gSmbios3Guid = {0xF2FD1544, 0x9794, 0x4A2C, {0x99, 0x2E, 0xE5, 0xBB, 0xCF, 0x20, 0xE3, 0x94}};

// ---------------------------------------------------------------------------
// Tiny libc
// ---------------------------------------------------------------------------
static void mem_copy(void *dst, const void *src, u32 n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n--) *d++ = *s++;
}
static void mem_zero(void *dst, u32 n) {
    u8 *d = (u8 *)dst;
    while (n--) *d++ = 0;
}
static int mem_cmp(const void *a, const void *b, u32 n) {
    const u8 *x = (const u8 *)a;
    const u8 *y = (const u8 *)b;
    while (n--) {
        if (*x != *y) return (*x < *y) ? -1 : 1;
        ++x;
        ++y;
    }
    return 0;
}
static u32 s_len(const char *s) {
    u32 n = 0;
    while (s[n]) ++n;
    return n;
}
static int s_eq(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
static void s_copy(char *dst, u32 cap, const char *src) {
    u32 i = 0;
    if (cap == 0) return;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; ++i; }
    dst[i] = 0;
}
static void copy_span(char *dst, u32 cap, const char *src, u32 len) {
    u32 i = 0;
    if (cap == 0) return;
    while (i < len && i + 1 < cap) { dst[i] = src[i]; ++i; }
    dst[i] = 0;
}
static u16 rd16(const u8 *p) { return (u16)((u16)p[0] | ((u16)p[1] << 8)); }
static u32 rd32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u64 rd64(const u8 *p) {
    u64 v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | (u64)p[i];
    return v;
}
static void wr16(u8 *p, u16 v) { p[0] = (u8)(v & 0xFF); p[1] = (u8)(v >> 8); }
static void wr32(u8 *p, u32 v) {
    p[0] = (u8)(v & 0xFF); p[1] = (u8)((v >> 8) & 0xFF); p[2] = (u8)((v >> 16) & 0xFF); p[3] = (u8)(v >> 24);
}
static void wr64(u8 *p, u64 v) {
    for (int i = 0; i < 8; ++i) p[i] = (u8)((v >> (8 * i)) & 0xFF);
}

// ---------------------------------------------------------------------------
// Report buffer
// ---------------------------------------------------------------------------
static char g_rep[24576];
static u32 g_rep_len;

static void r_reset(void) { g_rep_len = 0; }
static void r_ch(char c) {
    if (g_rep_len + 1 < sizeof(g_rep)) g_rep[g_rep_len++] = c;
}
static void r_s(const char *s) { while (*s) r_ch(*s++); }
static void r_hex(u64 v, int digits) {
    static const char H[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0; --i) r_ch(H[(v >> (i * 4)) & 0xF]);
}
static void r_dec(u64 v) {
    char t[24];
    int n = 0;
    if (v == 0) { r_ch('0'); return; }
    while (v) { t[n++] = (char)('0' + (int)(v % 10)); v /= 10; }
    while (n > 0) r_ch(t[--n]);
}
static void r_guid(const GUID *g) {
    r_hex(g->d1, 8); r_ch('-'); r_hex(g->d2, 4); r_ch('-'); r_hex(g->d3, 4); r_ch('-');
    for (int i = 0; i < 2; ++i) r_hex(g->d4[i], 2);
    r_ch('-');
    for (int i = 2; i < 8; ++i) r_hex(g->d4[i], 2);
}
// Print a UUID from SMBIOS raw (little-endian first three fields) layout.
static void r_uuid_le(const u8 *raw) {
    r_hex(raw[3], 2); r_hex(raw[2], 2); r_hex(raw[1], 2); r_hex(raw[0], 2); r_ch('-');
    r_hex(raw[5], 2); r_hex(raw[4], 2); r_ch('-');
    r_hex(raw[7], 2); r_hex(raw[6], 2); r_ch('-');
    r_hex(raw[8], 2); r_hex(raw[9], 2); r_ch('-');
    for (int i = 10; i < 16; ++i) r_hex(raw[i], 2);
}

// ---------------------------------------------------------------------------
// SHA-256 (FIPS 180-4)
// ---------------------------------------------------------------------------
static const u32 K256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

static u32 rotr(u32 x, u32 n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(u32 h[8], const u8 *p) {
    u32 w[64];
    u32 i;
    for (i = 0; i < 16; ++i) {
        w[i] = ((u32)p[i * 4] << 24) | ((u32)p[i * 4 + 1] << 16) | ((u32)p[i * 4 + 2] << 8) | (u32)p[i * 4 + 3];
    }
    for (i = 16; i < 64; ++i) {
        u32 s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (i = 0; i < 64; ++i) {
        u32 s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        u32 ch = (e & f) ^ ((~e) & g);
        u32 t1 = hh + s1 + ch + K256[i] + w[i];
        u32 s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        u32 maj = (a & b) ^ (a & c) ^ (b & c);
        u32 t2 = s0 + maj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void sha256(const u8 *data, u32 len, u8 out[32]) {
    u32 h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    u32 i = 0;
    while (len - i >= 64) { sha256_block(h, data + i); i += 64; }
    u8 tail[128];
    u32 rem = len - i;
    u32 k;
    for (k = 0; k < rem; ++k) tail[k] = data[i + k];
    tail[rem] = 0x80;
    u32 total = (rem < 56) ? 64 : 128;
    for (k = rem + 1; k < total - 8; ++k) tail[k] = 0;
    u64 bits = (u64)len * 8ULL;
    for (k = 0; k < 8; ++k) tail[total - 8 + k] = (u8)(bits >> (56 - 8 * k));
    sha256_block(h, tail);
    if (total == 128) sha256_block(h, tail + 64);
    for (k = 0; k < 8; ++k) {
        out[k * 4] = (u8)(h[k] >> 24); out[k * 4 + 1] = (u8)(h[k] >> 16);
        out[k * 4 + 2] = (u8)(h[k] >> 8); out[k * 4 + 3] = (u8)h[k];
    }
}

static int sha256_selftest(void) {
    static const u8 expect[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    u8 got[32];
    sha256((const u8 *)"abc", 3, got);
    return mem_cmp(got, expect, 32) == 0;
}

// ---------------------------------------------------------------------------
// Derivation
// ---------------------------------------------------------------------------
static const char kAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

static void derive_hash(const char *seed, const char *domain, u8 out[32]) {
    char msg[256];
    u32 p = 0;
    const char *s = "hwidlab/smbios/v1/";
    while (*s) msg[p++] = *s++;
    while (*domain && p < 160) msg[p++] = *domain++;
    msg[p++] = ':';
    while (*seed && p < 250) msg[p++] = *seed++;
    sha256((const u8 *)msg, p, out);
}

static void derive_token(const char *seed, const char *domain, char *out, u32 n) {
    u8 h[32];
    derive_hash(seed, domain, h);
    for (u32 i = 0; i < n; ++i) out[i] = kAlphabet[h[i] & 31];
    out[n] = 0;
}

static void derive_prefixed(const char *seed, const char *domain, const char *prefix, u32 n, char *out) {
    u8 h[32];
    u32 p = 0;
    derive_hash(seed, domain, h);
    while (*prefix) out[p++] = *prefix++;
    for (u32 i = 0; i < n; ++i) out[p++] = kAlphabet[h[i] & 31];
    out[p] = 0;
}

// SMBIOS UUID raw layout (bytes_le): the standard UUID value b[0..15] is stored
// as b3 b2 b1 b0 b5 b4 b7 b6 b8..b15. Version/variant bits are set on the value.
static void derive_uuid_le(const char *seed, const char *domain, u8 raw[16]) {
    u8 h[32];
    derive_hash(seed, domain, h);
    h[6] = (u8)((h[6] & 0x0F) | 0x40);
    h[8] = (u8)((h[8] & 0x3F) | 0x80);
    raw[0] = h[3]; raw[1] = h[2]; raw[2] = h[1]; raw[3] = h[0];
    raw[4] = h[5]; raw[5] = h[4];
    raw[6] = h[7]; raw[7] = h[6];
    for (int i = 8; i < 16; ++i) raw[i] = h[i];
}

static void make_domain(char *out, const char *base, u32 index) {
    // base + ":" + decimal(index)
    u32 p = 0;
    while (*base) out[p++] = *base++;
    out[p++] = ':';
    char t[12];
    int n = 0;
    if (index == 0) t[n++] = '0';
    while (index) { t[n++] = (char)('0' + (int)(index % 10)); index /= 10; }
    while (n > 0) out[p++] = t[--n];
    out[p] = 0;
}

// ---------------------------------------------------------------------------
// UEFI file helpers (root of the volume we were loaded from)
// ---------------------------------------------------------------------------
static BOOT_SERVICES *g_bs;
static FILE_PROTO *g_root;

static EFI_STATUS open_root(SYSTEM_TABLE *ST, EFI_HANDLE ImageHandle) {
    LOADED_IMAGE *li = 0;
    g_bs = (BOOT_SERVICES *)ST->BootServices;
    if (!g_bs) return 1;
    EFI_STATUS st = g_bs->HandleProtocol(ImageHandle, &gLoadedImage, (void **)&li);
    if (st != EFI_SUCCESS || !li) return 2;
    SFS *sfs = 0;
    st = g_bs->HandleProtocol(li->DeviceHandle, &gSfs, (void **)&sfs);
    if (st != EFI_SUCCESS || !sfs) return 3;
    void *root = 0;
    st = sfs->OpenVolume(sfs, &root);
    if (st != EFI_SUCCESS || !root) return 4;
    g_root = (FILE_PROTO *)root;
    return 0;
}

static EFI_STATUS write_file(const u16 *name, const void *data, u32 len) {
    FILE_PROTO *f = 0;
    EFI_STATUS st = g_root->Open(g_root, (void **)&f, (u16 *)name, 3ULL, 0);
    if (st == EFI_SUCCESS && f) f->Delete(f);
    f = 0;
    st = g_root->Open(g_root, (void **)&f, (u16 *)name, 0x8000000000000003ULL, 0);
    if (st != EFI_SUCCESS || !f) return 10;
    const u8 *p = (const u8 *)data;
    u32 total = 0;
    while (total < len) {
        UINTN chunk = (UINTN)(len - total);
        st = f->Write(f, &chunk, (void *)(p + total));
        if (st != EFI_SUCCESS || chunk == 0) { f->Close(f); return 11; }
        total += (u32)chunk;
    }
    st = f->Close(f);
    return (st == EFI_SUCCESS) ? 0 : 12;
}

// Returns length, or 0xFFFFFFFF on error / buffer too small.
static u32 read_file(const u16 *name, u8 *buf, u32 cap) {
    FILE_PROTO *f = 0;
    EFI_STATUS st = g_root->Open(g_root, (void **)&f, (u16 *)name, 1ULL, 0);
    if (st != EFI_SUCCESS || !f) return 0xFFFFFFFFu;
    u32 total = 0;
    for (;;) {
        UINTN chunk = (UINTN)(cap - total);
        st = f->Read(f, &chunk, (void *)(buf + total));
        if (st != EFI_SUCCESS) { f->Close(f); return 0xFFFFFFFFu; }
        if (chunk == 0) break;
        total += (u32)chunk;
        if (total >= cap) { f->Close(f); return 0xFFFFFFFFu; }
    }
    f->Close(f);
    return total;
}

static const u16 kCfgPath[] = L"\\EFI\\hwidlab\\smbios-config.txt";
static const u16 kReportPath[] = L"\\EFI\\hwidlab\\smbios-report.txt";
static const u16 kRawBeforePath[] = L"\\EFI\\hwidlab\\smbios-raw-before.bin";
static const u16 kRawAfterPath[] = L"\\EFI\\hwidlab\\smbios-raw-after.bin";
static const u16 kChainFailPath[] = L"\\EFI\\hwidlab\\smbios-chainload-failed.txt";

// ---------------------------------------------------------------------------
// SMBIOS structures / entry points
// ---------------------------------------------------------------------------
typedef struct {
    u8 present;
    u8 anchor_ok;
    u8 checksum_ok;
    u8 kind;         // 2 = SMBIOS 2.x (32-bit) entry point, 3 = SMBIOS 3.0 (64-bit)
    u8 raw_len;
    u8 major, minor, docrev, rev;
    u8 raw[64];
    u32 max_size;    // SMBIOS3: table maximum size; 2.x: structure table length
    u64 table_addr;  // SMBIOS3: 64-bit; 2.x: 32-bit
    u16 num_struct;  // 2.x only
} EPS;

#define MAX_STRUC 192
#define MAX_STRS 24
#define STR_MAX 255
#define RAW_CAP 65535

typedef struct {
    u8 fmt[256];     // formatted area incl. 4-byte header (fmt[0]=type, fmt[1]=len)
    u16 handle;
    u8 nstr;
    u8 pad;
    char strs[MAX_STRS][STR_MAX + 1];
} STRUC;

static STRUC g_struc[MAX_STRUC];
static u32 g_nstruc;
static u32 g_used;          // actual table bytes consumed up to and incl. Type 127
static u32 g_counts[256];
static u8 g_raw[RAW_CAP];
static u8 g_cfg[2048];

static void eps3_parse(const u8 *p, EPS *e) {
    mem_zero(e, sizeof(EPS));
    e->present = 1;
    e->kind = 3;
    e->anchor_ok = (mem_cmp(p, "_SM3_", 5) == 0) ? 1 : 0;
    u8 l = p[6];
    if (l < 24 || l > 64) l = 24;
    e->raw_len = l;
    mem_copy(e->raw, p, l);
    e->major = p[7]; e->minor = p[8]; e->docrev = p[9]; e->rev = p[10];
    e->max_size = rd32(p + 0x0C);
    e->table_addr = rd64(p + 0x10);
    // SMBIOS 3.0: checksum covers the whole entry point structure (length bytes).
    u8 sum = 0;
    for (u32 i = 0; i < l; ++i) sum = (u8)(sum + p[i]);
    e->checksum_ok = (sum == 0) ? 1 : 0;
}

static void eps2_parse(const u8 *p, EPS *e) {
    mem_zero(e, sizeof(EPS));
    e->present = 1;
    e->kind = 2;
    e->anchor_ok = (mem_cmp(p, "_SM_", 4) == 0 && mem_cmp(p + 0x10, "_DMI_", 5) == 0) ? 1 : 0;
    u8 l = p[5];
    if (l < 31 || l > 64) l = 31;
    e->raw_len = l;
    mem_copy(e->raw, p, l);
    e->major = p[6]; e->minor = p[7];
    e->max_size = rd16(p + 0x16);
    e->table_addr = (u64)rd32(p + 0x18);
    e->num_struct = rd16(p + 0x1C);
    u8 s1 = 0, s2 = 0;
    for (u32 i = 0; i < 16; ++i) s1 = (u8)(s1 + p[i]);
    for (u32 i = 0x10; i <= 0x1E; ++i) s2 = (u8)(s2 + p[i]);
    e->checksum_ok = (s1 == 0 && s2 == 0) ? 1 : 0;
}

static void report_eps(const char *label, const EPS *e) {
    r_s(label);
    if (!e->present) { r_s(": absent\r\n"); return; }
    r_s(": anchor="); r_s(e->anchor_ok ? "ok" : "BAD");
    r_s(" checksum="); r_s(e->checksum_ok ? "ok" : "BAD");
    r_s(" epslen=0x"); r_hex(e->raw_len, 2);
    r_s(" version="); r_dec(e->major); r_ch('.'); r_dec(e->minor);
    r_s(" docrev="); r_dec(e->docrev);
    r_s(" rev="); r_dec(e->rev);
    if (e->kind == 3) {
        r_s(" max_size=0x"); r_hex(e->max_size, 8);
        r_s(" table=0x"); r_hex(e->table_addr, 16);
    } else {
        r_s(" table_len=0x"); r_hex(e->max_size, 4);
        r_s(" nstruct="); r_dec(e->num_struct);
        r_s(" table=0x"); r_hex(e->table_addr, 8);
        r_s(" bcd=0x"); r_hex(e->raw[0x1E], 2);
    }
    r_s("\r\n");
}

// Parse the raw structure table into g_struc; returns 0 or negative error.
static int parse_table(const u8 *t, u32 n) {
    u32 p = 0;
    g_nstruc = 0;
    g_used = 0;
    mem_zero(g_counts, sizeof(g_counts));
    while (p < n) {
        if (n - p < 4) return -1;
        u8 type = t[p];
        u32 fl = (u32)t[p + 1];
        if (fl < 4 || fl > n - p) return -2;
        if (g_nstruc >= MAX_STRUC) return -3;
        STRUC *s = &g_struc[g_nstruc];
        mem_copy(s->fmt, t + p, fl);
        s->handle = rd16(t + p + 2);
        s->nstr = 0;
        // String-set: NUL-terminated strings followed by an extra NUL (an
        // empty set is 00 00). Scan for the first pair of NUL bytes.
        u32 q = p + fl;
        u32 qe = q;
        while (qe + 1 < n && !(t[qe] == 0 && t[qe + 1] == 0)) ++qe;
        if (qe + 1 >= n) return -4;
        u32 r = q;
        while (r < qe) {
            u32 e = r;
            while (e < qe && t[e] != 0) ++e;
            // t[qe] is NUL, so the string always terminates at e <= qe.
            u32 sl = e - r;
            if (sl > STR_MAX) return -7;
            if (s->nstr >= MAX_STRS) return -6;
            mem_copy(s->strs[s->nstr], t + r, sl);
            s->strs[s->nstr][sl] = 0;
            s->nstr++;
            r = e + 1;
        }
        q = qe + 2;
        g_counts[type]++;
        g_nstruc++;
        p = q;
        if (type == 127) { g_used = p; return 0; }
    }
    return -8;
}

static void report_counts(const char *label) {
    r_s(label);
    r_s(" total="); r_dec(g_nstruc);
    r_s(" end=0x"); r_hex(g_used, 4);
    r_s(" [");
    u32 first = 1;
    for (u32 ty = 0; ty < 256; ++ty) {
        if (g_counts[ty] == 0) continue;
        if (!first) r_ch(' ');
        first = 0;
        r_s("type"); r_dec(ty); r_ch('='); r_dec(g_counts[ty]);
    }
    r_s("]\r\n");
    r_s(label); r_s("_inventory: system="); r_dec(g_counts[1]);
    r_s(" board="); r_dec(g_counts[2]);
    r_s(" chassis="); r_dec(g_counts[3]);
    r_s(" memoryDevice="); r_dec(g_counts[17]);
    r_s("\r\n");
}

static u32 serialize_table(u8 *out, u32 cap) {
    u32 p = 0;
    for (u32 i = 0; i < g_nstruc; ++i) {
        STRUC *s = &g_struc[i];
        u32 fl = (u32)s->fmt[1];
        if (p + fl + 2 > cap) return 0;
        mem_copy(out + p, s->fmt, fl);
        p += fl;
        for (u32 j = 0; j < (u32)s->nstr; ++j) {
            u32 sl = s_len(s->strs[j]);
            if (p + sl + 1 > cap) return 0;
            mem_copy(out + p, s->strs[j], sl);
            p += sl;
            out[p++] = 0;
        }
        if (p + 1 > cap) return 0;
        out[p++] = 0; // extra NUL terminating the string-set
        if (s->nstr == 0) {
            if (p + 1 > cap) return 0;
            out[p++] = 0; // empty string-set is 00 00
        }
    }
    return p;
}

// Replace / append a string referenced by fmt[off]; returns 0 if field absent.
static int set_string(STRUC *s, u32 off, const char *val) {
    if (off >= (u32)s->fmt[1]) return 0;
    u8 idx = s->fmt[off];
    if (idx != 0 && idx <= s->nstr) {
        s_copy(s->strs[idx - 1], STR_MAX + 1, val);
        return 1;
    }
    if (s->nstr >= MAX_STRS) return 0;
    s_copy(s->strs[s->nstr], STR_MAX + 1, val);
    s->nstr++;
    s->fmt[off] = s->nstr;
    return 1;
}

static int set_string_logged(STRUC *s, u32 off, const char *val, const char *label, u32 *applied) {
    r_s("patch type="); r_dec(s->fmt[0]);
    r_s(" handle=0x"); r_hex(s->handle, 4);
    r_s(" "); r_s(label); r_s(": ");
    if (off >= (u32)s->fmt[1]) {
        r_s("(field absent at len="); r_dec(s->fmt[1]); r_s(") skipped\r\n");
        return 0;
    }
    u8 idx = s->fmt[off];
    if (idx != 0 && idx <= s->nstr) {
        r_ch('"'); r_s(s->strs[idx - 1]); r_s("\" -> ");
    } else {
        r_s("(none) -> ");
    }
    if (!set_string(s, off, val)) { r_s("(no room) FAILED\r\n"); return 0; }
    r_ch('"'); r_s(val); r_s("\" (idx "); r_dec(s->fmt[off]); r_s(")\r\n");
    *applied += 1;
    return 1;
}

// ---------------------------------------------------------------------------
// Chainload Windows Boot Manager from our own device
// ---------------------------------------------------------------------------
static const u16 kBootMgrPath[] = L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";

static void write_chain_fail(u32 stage, u64 rc, const char *what) {
    r_reset();
    r_s("chainload failed: "); r_s(what);
    r_s(" stage="); r_dec(stage);
    r_s(" rc=0x"); r_hex(rc, 16);
    r_s("\r\n");
    r_s("target=\\EFI\\Microsoft\\Boot\\bootmgfw.efi\r\n");
    write_file(kChainFailPath, g_rep, g_rep_len);
}

static EFI_STATUS chainload_windows(EFI_HANDLE ImageHandle) {
    LOADED_IMAGE *li = 0;
    EFI_STATUS st = g_bs->HandleProtocol(ImageHandle, &gLoadedImage, (void **)&li);
    if (st != EFI_SUCCESS || !li) { write_chain_fail(1, (u64)st, "LoadedImage"); return 1; }
    u8 *devdp = 0;
    st = g_bs->HandleProtocol(li->DeviceHandle, &gDevicePathGuid, (void **)&devdp);
    if (st != EFI_SUCCESS || !devdp) { write_chain_fail(2, (u64)st, "DevicePath"); return 2; }
    u32 dl = 0;
    for (;;) {
        if (dl > 4096) { write_chain_fail(3, 0, "DevicePathTooLong"); return 3; }
        u8 nt = devdp[dl];
        u8 ns = devdp[dl + 1];
        u16 nl = rd16(devdp + dl + 2);
        if (nl < 4) { write_chain_fail(4, 0, "BadDevicePathNode"); return 4; }
        if (nt == 0x7F && ns == 0xFF) break;
        dl += (u32)nl;
    }
    u32 chars = 0;
    while (kBootMgrPath[chars]) ++chars;
    u32 fn_len = 4 + (chars + 1) * 2;
    u32 total = dl + fn_len + 4;
    u8 *buf = 0;
    st = g_bs->AllocatePool(2, (UINTN)total, (void **)&buf);
    if (st != EFI_SUCCESS || !buf) { write_chain_fail(5, (u64)st, "AllocatePool"); return 5; }
    mem_zero(buf, total);
    mem_copy(buf, devdp, dl);
    u8 *n = buf + dl;
    n[0] = 4; n[1] = 4;
    wr16(n + 2, (u16)fn_len);
    mem_copy(n + 4, kBootMgrPath, (chars + 1) * 2);
    u8 *e = n + fn_len;
    e[0] = 0x7F; e[1] = 0xFF; wr16(e + 2, 4);
    EFI_HANDLE child = 0;
    st = g_bs->LoadImage(0, ImageHandle, buf, 0, 0, &child);
    if (st != EFI_SUCCESS || !child) { write_chain_fail(6, (u64)st, "LoadImage"); return 6; }
    UINTN exsize = 0;
    u16 *exdata = 0;
    st = g_bs->StartImage(child, &exsize, &exdata);
    // Reaching here means bootmgfw returned instead of taking over the boot.
    write_chain_fail(7, (u64)st, "StartImageReturned");
    return 7;
}

// ---------------------------------------------------------------------------
// Config file: "mode=probe|patch", "seed=<text>", "fields=<bitmask>",
// "chain=skip" (one per line)
// ---------------------------------------------------------------------------
static u8 g_cfg_found;
static u32 g_fields = 0x1F; // patch selector: 1=T1 strings, 2=T1 UUID, 4=T3 serial, 8=T17, 16=T2
static u8 g_chain = 1;     // 0 when "chain=skip" (do not chainload Windows)

static u32 parse_uint(const char *s, u32 len) {
    u32 v = 0;
    int any = 0;
    for (u32 i = 0; i < len; ++i) {
        char c = s[i];
        if (c == ' ' || c == '\t' || c == '\r') continue;
        if (c >= '0' && c <= '9') { v = v * 10 + (u32)(c - '0'); any = 1; }
        else break;
    }
    return any ? v : 0;
}

static void load_config(char *mode, u32 modecap, char *seed, u32 seedcap) {
    s_copy(mode, modecap, "probe");
    s_copy(seed, seedcap, "default");
    g_cfg_found = 0;
    g_fields = 0x1F;
    g_chain = 1;
    u32 n = read_file(kCfgPath, g_cfg, sizeof(g_cfg));
    if (n == 0xFFFFFFFFu || n == 0) return;
    g_cfg_found = 1;
    u32 i = 0;
    while (i < n) {
        u32 s = i;
        while (i < n && g_cfg[i] != '\n') ++i;
        u32 e = i;
        if (i < n) ++i;
        while (e > s && (g_cfg[e - 1] == '\r' || g_cfg[e - 1] == ' ' || g_cfg[e - 1] == '\t')) --e;
        while (s < e && (g_cfg[s] == ' ' || g_cfg[s] == '\t')) ++s;
        if (s >= e || g_cfg[s] == '#') continue;
        u32 len = e - s;
        if (len > 5 && mem_cmp(g_cfg + s, "mode=", 5) == 0) copy_span(mode, modecap, (const char *)(g_cfg + s + 5), len - 5);
        else if (len > 5 && mem_cmp(g_cfg + s, "seed=", 5) == 0) copy_span(seed, seedcap, (const char *)(g_cfg + s + 5), len - 5);
        else if (len > 7 && mem_cmp(g_cfg + s, "fields=", 7) == 0) g_fields = parse_uint((const char *)(g_cfg + s + 7), len - 7);
        else if (len > 6 && mem_cmp(g_cfg + s, "chain=", 6) == 0 && len - 6 == 4 && mem_cmp(g_cfg + s + 6, "skip", 4) == 0) g_chain = 0;
    }
}

// ---------------------------------------------------------------------------
// Patch application
// ---------------------------------------------------------------------------
static u32 apply_patches(const char *seed, u32 *applied, u32 *skipped) {
    u32 mem_idx = 0;
    char val[64];
    char dom[64];
    for (u32 i = 0; i < g_nstruc; ++i) {
        STRUC *s = &g_struc[i];
        u8 type = s->fmt[0];
        if (type == 1) {
            if (g_fields & 1) {
                derive_token(seed, "system-serial", val, 12);
                set_string_logged(s, 0x07, val, "system-serial", applied);
            }
            if (g_fields & 2) {
                if ((u32)s->fmt[1] >= 0x18) {
                    u8 raw16[16];
                    derive_uuid_le(seed, "system-uuid", raw16);
                    r_s("patch type=1 handle=0x"); r_hex(s->handle, 4);
                    r_s(" system-uuid: "); r_uuid_le(s->fmt + 0x08);
                    r_s(" -> "); r_uuid_le(raw16); r_s("\r\n");
                    mem_copy(s->fmt + 0x08, raw16, 16);
                    *applied += 1;
                } else {
                    r_s("patch type=1 handle=0x"); r_hex(s->handle, 4);
                    r_s(" system-uuid: (no UUID field at len="); r_dec(s->fmt[1]); r_s(") skipped\r\n");
                    *skipped += 1;
                }
            }
            if (g_fields & 1) {
                derive_prefixed(seed, "system-sku", "HLAB-", 8, val);
                set_string_logged(s, 0x19, val, "system-sku", applied);
                derive_prefixed(seed, "system-family", "HLAB-", 8, val);
                set_string_logged(s, 0x1A, val, "system-family", applied);
            }
        } else if (type == 2) {
            if (g_fields & 16) {
                derive_token(seed, "baseboard-serial", val, 12);
                set_string_logged(s, 0x07, val, "baseboard-serial", applied);
            }
        } else if (type == 3) {
            if (g_fields & 4) {
                derive_token(seed, "chassis-serial", val, 12);
                set_string_logged(s, 0x07, val, "chassis-serial", applied);
            }
        } else if (type == 17) {
            // Only populated memory devices (Size at 0x0C != 0) are patched and
            // indexed; OEM tables often list empty slots as Type 17 with Size 0.
            u16 msize = ((u32)s->fmt[1] >= 0x0E) ? (u16)((u16)s->fmt[0x0C] | ((u16)s->fmt[0x0D] << 8)) : 0;
            if (g_fields & 8) {
                if (msize == 0) {
                    r_s("patch type=17 handle=0x"); r_hex(s->handle, 4);
                    r_s(" memory-device: empty slot (size=0) skipped\r\n");
                    *skipped += 1;
                } else {
                    make_domain(dom, "memory-serial", mem_idx);
                    derive_token(seed, dom, val, 12);
                    set_string_logged(s, 0x18, val, "memory-serial", applied);
                    make_domain(dom, "memory-part", mem_idx);
                    derive_prefixed(seed, dom, "HLAB-", 8, val);
                    set_string_logged(s, 0x1A, val, "memory-part", applied);
                    mem_idx++;
                }
            } else if (msize != 0) {
                mem_idx++;
            }
        }
    }
    if (g_counts[2] == 0) {
        r_s("patch type=2 (baseboard): no structure in this firmware table, skipped\r\n");
        *skipped += 1;
    }
    if (g_counts[17] == 0) {
        r_s("patch type=17 (memory device): no structure in this firmware table, skipped\r\n");
        *skipped += 1;
    }
    return mem_idx;
}

static EPS g_eps3;
static EPS g_eps2;

// Build a new SMBIOS3 entry point from the original bytes.
static void build_eps3(const EPS *orig, u64 table_addr, u32 table_size, u8 *out) {
    mem_copy(out, orig->raw, orig->raw_len);
    wr32(out + 0x0C, table_size);
    wr64(out + 0x10, table_addr);
    u32 len = (out[6] >= 0x18 && out[6] <= orig->raw_len) ? out[6] : 0x18;
    out[5] = 0;
    u8 sum = 0;
    for (u32 i = 0; i < len; ++i) sum = (u8)(sum + out[i]);
    out[5] = (u8)(0x100 - sum);
}

// Build a new SMBIOS 2.x entry point from the original bytes.
static void build_eps2(const EPS *orig, u32 table_addr, u32 table_size, u16 nstruct, u8 *out) {
    mem_copy(out, orig->raw, orig->raw_len);
    wr16(out + 0x16, (u16)table_size);
    wr32(out + 0x18, table_addr);
    wr16(out + 0x1C, nstruct);
    out[4] = 0;
    u8 s1 = 0;
    for (u32 i = 0; i < 16; ++i) s1 = (u8)(s1 + out[i]);
    out[4] = (u8)(0x100 - s1);
    out[0x15] = 0;
    u8 s2 = 0;
    for (u32 i = 0x10; i <= 0x1E; ++i) s2 = (u8)(s2 + out[i]);
    out[0x15] = (u8)(0x100 - s2);
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
EFI_STATUS UefiMain(EFI_HANDLE ImageHandle, SYSTEM_TABLE *ST) {
    r_reset();
    r_s("hwidlab smbios uefi app v1\r\n");

    EFI_STATUS st = open_root(ST, ImageHandle);
    r_s("open_root rc="); r_dec((u64)st); r_s("\r\n");
    if (st != 0) return st;

    char mode[16];
    char seed[112];
    load_config(mode, sizeof(mode), seed, sizeof(seed));
    int is_patch = s_eq(mode, "patch") ? 1 : 0;
    int is_copy = s_eq(mode, "copy") ? 1 : 0;
    r_s("mode="); r_s(mode); r_s(is_patch ? " (patch)" : (is_copy ? " (copy)" : " (probe)")); r_s("\r\n");
    r_s("seed="); r_s(seed); r_s("\r\n");
    r_s("fields=0x"); r_hex((u64)g_fields, 2); r_s("\r\n");
    r_s("chain="); r_s(g_chain ? "windows" : "skip"); r_s("\r\n");
    r_s("config_file="); r_s(g_cfg_found ? "found" : "missing (defaults used)"); r_s("\r\n");
    r_s("sha256_selftest="); r_s(sha256_selftest() ? "ok" : "FAILED"); r_s("\r\n");

    // Locate SMBIOS configuration tables.
    mem_zero(&g_eps3, sizeof(g_eps3));
    mem_zero(&g_eps2, sizeof(g_eps2));
    void *vt3 = 0;
    void *vt2 = 0;
    r_s("config_tables="); r_dec((u64)ST->NumberOfTableEntries); r_s("\r\n");
    for (u64 i = 0; i < ST->NumberOfTableEntries; ++i) {
        CONFIG_TABLE *e = &ST->ConfigurationTable[i];
        if (mem_cmp(&e->VendorGuid, &gSmbios3Guid, 16) == 0 && e->VendorTable) {
            vt3 = e->VendorTable;
            eps3_parse((const u8 *)e->VendorTable, &g_eps3);
        } else if (mem_cmp(&e->VendorGuid, &gSmbios2Guid, 16) == 0 && e->VendorTable) {
            vt2 = e->VendorTable;
            eps2_parse((const u8 *)e->VendorTable, &g_eps2);
        }
    }
    r_s("GUID SMBIOS3_TABLE "); r_guid(&gSmbios3Guid); r_s(" -> 0x"); r_hex((u64)vt3, 16); r_s("\r\n");
    r_s("GUID SMBIOS_TABLE  "); r_guid(&gSmbios2Guid); r_s(" -> 0x"); r_hex((u64)vt2, 16); r_s("\r\n");
    report_eps("eps SMBIOS3_TABLE_GUID", &g_eps3);
    report_eps("eps SMBIOS_TABLE_GUID ", &g_eps2);

    // Choose the source table: SMBIOS3 if usable, else 2.x.
    int have3 = (g_eps3.present && g_eps3.anchor_ok && g_eps3.checksum_ok && g_eps3.table_addr != 0) ? 1 : 0;
    int have2 = (g_eps2.present && g_eps2.anchor_ok && g_eps2.checksum_ok && g_eps2.table_addr != 0) ? 1 : 0;
    EPS src;
    mem_zero(&src, sizeof(src));
    const char *src_name = "none";
    u32 in_size = 0;
    if (have3) {
        src = g_eps3;
        src_name = "smbios3";
        in_size = src.max_size;
    } else if (have2) {
        src = g_eps2;
        src_name = "smbios2";
        in_size = src.max_size;
    }
    int fail = 0;
    if (!have3 && !have2) {
        r_s("error: no usable SMBIOS configuration table\r\n");
        fail = 1;
    }
    if (!fail && in_size > RAW_CAP) in_size = RAW_CAP;
    if (!fail && in_size < 4) {
        r_s("error: table size too small\r\n");
        fail = 1;
    }
    if (!fail && src.table_addr == 0) {
        r_s("error: null table address\r\n");
        fail = 1;
    }
    if (!fail) {
        r_s("selected_source="); r_s(src_name); r_s("\r\n");
        mem_copy(g_raw, (const void *)(UINTN)src.table_addr, in_size);
        int pr = parse_table(g_raw, in_size);
        r_s("parse rc="); r_dec((u64)(long long)pr); r_s("\r\n");
        if (pr != 0) {
            r_s("error: SMBIOS structure table parse failed\r\n");
            fail = 1;
        }
    }
    if (!fail) {
        report_counts("table_before");
        if (is_patch || is_copy) {
            u32 applied = 0, skipped = 0, dimms = 0;
            if (is_patch) {
                dimms = apply_patches(seed, &applied, &skipped);
            } else {
                r_s("copy: table content left unchanged (relocation self-test)\r\n");
            }
            r_s("patch_summary: dimms="); r_dec(dimms);
            r_s(" applied="); r_dec(applied); r_s(" skipped="); r_dec(skipped); r_s("\r\n");

            // New table + entry points, allocated below 4 GiB so a SMBIOS 2.x
            // entry point can address the table with its 32-bit field.  Use
            // runtime-services data so the OS keeps the pages around.
            const u32 memtype = 6; // EfiRuntimeServicesData
            u32 pages = (in_size + 8192 + 4095) / 4096;
            u64 mem = 0xFFFFFF00ULL & ~0xFFFULL;
            st = g_bs->AllocatePages(1, memtype, (UINTN)pages, &mem); // AllocateMaxAddress
            int low_ok = (st == EFI_SUCCESS) ? 1 : 0;
            if (!low_ok) {
                mem = 0;
                st = g_bs->AllocatePages(0, memtype, (UINTN)pages, &mem);
            }
            if (st != EFI_SUCCESS || mem == 0) {
                r_s("error: AllocatePages failed rc=0x"); r_hex((u64)st, 16); r_s("\r\n");
                fail = 1;
            } else {
                u8 *blk = (u8 *)(UINTN)mem;
                mem_zero(blk, pages * 4096);
                u32 new_len = serialize_table(blk, pages * 4096 - 128);
                if (new_len == 0) {
                    r_s("error: serialize_table overflow\r\n");
                    fail = 1;
                } else {
                    u64 new_addr = mem;
                    r_s("rebuilt: size=0x"); r_hex(new_len, 4);
                    r_s(" old_size=0x"); r_hex(g_used, 4);
                    r_s(" addr=0x"); r_hex(new_addr, 16);
                    r_s(low_ok ? " low4g=1" : " low4g=0");
                    r_s(memtype == 6 ? " memtype=runtime" : " memtype=loader");
                    r_s("\r\n");
                    EFI_STATUS lr = write_file(kRawAfterPath, blk, new_len);
                    r_s("write smbios-raw-after.bin rc="); r_dec((u64)lr); r_s("\r\n");

                    u8 *eps_blk = blk + pages * 4096 - 128;
                    if (g_eps3.present && g_eps3.anchor_ok) {
                        build_eps3(&g_eps3, new_addr, new_len, eps_blk);
                        EFI_STATUS ir = g_bs->InstallConfigurationTable(&gSmbios3Guid, eps_blk);
                        r_s("install SMBIOS3_TABLE_GUID rc=0x"); r_hex((u64)ir, 16);
                        r_s(" eps=0x"); r_hex((u64)(UINTN)eps_blk, 16);
                        r_s(" table=0x"); r_hex((u64)rd64(eps_blk + 0x10), 16);
                        r_s(" max_size=0x"); r_hex((u64)rd32(eps_blk + 0x0C), 8);
                        r_s(" cs=0x"); r_hex(eps_blk[5], 2);
                        u8 s = 0;
                        u8 el = (eps_blk[6] >= 0x18 && eps_blk[6] <= 64) ? eps_blk[6] : 24;
                        for (u32 i = 0; i < el; ++i) s = (u8)(s + eps_blk[i]);
                        r_s(" sum="); r_dec(s);
                        r_s("\r\n");
                        if (ir != EFI_SUCCESS) fail = 1;
                    } else {
                        r_s("install SMBIOS3_TABLE_GUID skipped (no SMBIOS3 entry point)\r\n");
                    }
                    if (g_eps2.present && g_eps2.anchor_ok) {
                        if (!low_ok || new_len > 0xFFFF || new_addr > 0xFFFFFFFFULL) {
                            r_s("install SMBIOS_TABLE_GUID skipped (not addressable in 32 bits)\r\n");
                        } else {
                            u8 *eps2_blk = eps_blk + 64;
                            build_eps2(&g_eps2, (u32)new_addr, new_len, (u16)g_nstruc, eps2_blk);
                            EFI_STATUS ir = g_bs->InstallConfigurationTable(&gSmbios2Guid, eps2_blk);
                            r_s("install SMBIOS_TABLE_GUID rc=0x"); r_hex((u64)ir, 16);
                            r_s(" eps=0x"); r_hex((u64)(UINTN)eps2_blk, 16);
                            r_s(" table=0x"); r_hex((u64)rd32(eps2_blk + 0x18), 8);
                            r_s(" len=0x"); r_hex((u64)rd16(eps2_blk + 0x16), 4);
                            r_s(" nstruct="); r_dec(rd16(eps2_blk + 0x1C));
                            r_s("\r\n");
                            if (ir != EFI_SUCCESS) fail = 1;
                        }
                    } else {
                        r_s("install SMBIOS_TABLE_GUID skipped (no SMBIOS 2.x entry point)\r\n");
                    }
                }
            }
            if (!fail) {
                // Confirm what the configuration table now holds.
                void *cur3 = 0, *cur2 = 0;
                for (u64 i = 0; i < ST->NumberOfTableEntries; ++i) {
                    CONFIG_TABLE *e = &ST->ConfigurationTable[i];
                    if (mem_cmp(&e->VendorGuid, &gSmbios3Guid, 16) == 0) cur3 = e->VendorTable;
                    if (mem_cmp(&e->VendorGuid, &gSmbios2Guid, 16) == 0) cur2 = e->VendorTable;
                }
                r_s("verify config tables: SMBIOS3=0x"); r_hex((u64)cur3, 16);
                r_s(" SMBIOS_TABLE=0x"); r_hex((u64)cur2, 16); r_s("\r\n");
            }
        }
        if (!fail) {
            EFI_STATUS wrb = write_file(kRawBeforePath, g_raw, g_used);
            r_s("write smbios-raw-before.bin rc="); r_dec((u64)wrb); r_s("\r\n");
        }
    }

    if (fail) r_s("result=FAILED (firmware tables left unchanged)\r\n");
    else if (is_patch) r_s("result=OK (patched table installed)\r\n");
    else if (is_copy) r_s("result=OK (copied table installed)\r\n");
    else r_s("result=OK (probe only)\r\n");
    if (g_chain) r_s("chainload: calling LoadImage/StartImage bootmgfw.efi\r\n");
    else r_s("chainload: skipped by config (returning to firmware)\r\n");
    EFI_STATUS wr = write_file(kReportPath, g_rep, g_rep_len);
    if (wr != 0) return 0x10 + wr;
    if (!g_chain) return EFI_SUCCESS;

    EFI_STATUS cr = chainload_windows(ImageHandle);
    return (cr == 0) ? 0 : (0x20 + cr);
}
