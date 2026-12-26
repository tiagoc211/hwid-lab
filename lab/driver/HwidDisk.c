// HwidDisk.c - hwid-lab Phase 4: DiskDrive class upper filter that spoofs the
// disk identity surfaces returned to user mode:
//
//   * IOCTL_STORAGE_QUERY_PROPERTY(StorageDeviceProperty):
//       SerialNumber -> 12-char Crockford token of
//         SHA-256("hwidlab/disk/v1/" + seed + ":" + original_serial_trimmed)
//       VendorId / ProductId / ProductRevision strings -> same-length derived
//         tokens (SHA-256 "hwidlab/disk-field/v1/<field>:<seed>:<orig>")
//   * IOCTL_STORAGE_QUERY_PROPERTY(StorageDeviceUniqueIdProperty /
//     StorageDeviceIdProperty): printable ASCII identifier runs -> same-length
//     derived tokens (changes Get-PhysicalDisk / Get-Disk UniqueId)
//   * IOCTL_STORAGE_QUERY_PROPERTY(StorageDeviceProtocolSpecificProperty /
//     StorageAdapterProtocolSpecificProperty) NVMe Identify Controller:
//       SN (bytes 4..23), MN (24..63), FR (64..71) -> derived tokens
//   * IOCTL_SCSI_PASS_THROUGH(_DIRECT) INQUIRY:
//       standard inquiry vendor/product/revision -> derived tokens
//       VPD page 0x80 (unit serial) -> 12-char serial token, space padded
//       VPD page 0x83 (device identification) -> ASCII runs derived
//   * IOCTL_ATA_PASS_THROUGH(_DIRECT) IDENTIFY DEVICE (0xEC):
//       serial (words 10..19), firmware (23..26), model (27..46) -> derived
//       (ATA byte order preserved)
//
// Install as a class upper filter of DiskDrive (HKLM\...\Class\{4D36E967-...}\
// UpperFilters += HwidDisk) with the service HwidDisk (start= boot); a reboot
// attaches the filter to every disk (see install-hwiddisk.ps1).
// seed = HKLM\SYSTEM\CurrentControlSet\Services\HwidDisk\Parameters\Seed
// (REG_SZ; default "hwidlab-default").

#include <ntddk.h>
#include <ntddstor.h>
#include <ntddscsi.h>

#define HWIDDISK_SEED_MAX   96
#define HWIDDISK_TOKEN_LEN  12
#define HWIDDISK_HASH_MAX   512
#define HWIDDISK_PATCH_MAX  0x10000

typedef struct _DEVICE_EXTENSION {
    PDEVICE_OBJECT LowerDeviceObject;
} DEVICE_EXTENSION, *PDEVICE_EXTENSION;

/* Query-property patch kinds (small integers passed directly as completion context). */
#define HWIDDISK_PATCH_DEVICE_PROP   1u
#define HWIDDISK_PATCH_UNIQUE_ID     2u
#define HWIDDISK_PATCH_PROTOCOL_SPEC 3u
#define HWIDDISK_PATCH_DEVICE_ID     4u

typedef enum _HWIDDISK_PATCH_KIND {
    PatchScsiBuffered = 1,
    PatchScsiDirect,
    PatchAtaBuffered,
    PatchAtaDirect
} HWIDDISK_PATCH_KIND;

typedef struct _HWIDDISK_PATCH_CTX {
    HWIDDISK_PATCH_KIND Kind;
    PMDL Mdl;                     /* direct variants: MDL over the user data buffer */
    PVOID SystemAddress;          /* data to patch */
    PVOID *FieldPtr;              /* direct variants: DataBuffer field in SystemBuffer */
    PVOID OriginalFieldValue;
    ULONG Length;
    UCHAR Cdb[16];
    UCHAR CdbLength;
} HWIDDISK_PATCH_CTX, *PHWIDDISK_PATCH_CTX;

DRIVER_INITIALIZE DriverEntry;
DRIVER_ADD_DEVICE HwidDiskAddDevice;

static char g_Seed[HWIDDISK_SEED_MAX] = "hwidlab-default";

// ---------------------------------------------------------------------------
// SHA-256 (compact, byte-oriented)
// ---------------------------------------------------------------------------
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;

static const u32 kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static u32 rotr32(u32 x, u32 n) { return (x >> n) | (x << (32 - n)); }

static void Sha256Block(u32 h[8], const u8 *p)
{
    u32 w[64];
    int i;

    for (i = 0; i < 16; ++i) {
        w[i] = ((u32)p[i * 4] << 24) | ((u32)p[i * 4 + 1] << 16) | ((u32)p[i * 4 + 2] << 8) | (u32)p[i * 4 + 3];
    }
    for (i = 16; i < 64; ++i) {
        u32 s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    {
        u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (i = 0; i < 64; ++i) {
            u32 S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            u32 ch = (e & f) ^ (~e & g);
            u32 t1 = hh + S1 + ch + kSha256K[i] + w[i];
            u32 S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            u32 maj = (a & b) ^ (a & c) ^ (b & c);
            u32 t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
}

static void Sha256(const u8 *data, u32 len, u8 out[32])
{
    u32 h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    u8 tail[128];
    u32 n = len / 64, rem = len % 64, padlen, i;
    u64 bits = (u64)len * 8;

    for (i = 0; i < n; ++i) {
        Sha256Block(h, data + (u64)i * 64);
    }
    RtlZeroMemory(tail, sizeof(tail));
    for (i = 0; i < rem; ++i) tail[i] = data[(u64)n * 64 + i];
    tail[rem] = 0x80;
    padlen = (rem < 56) ? 64 : 128;
    for (i = 0; i < 8; ++i) {
        tail[padlen - 1 - i] = (u8)(bits >> (8 * i));
    }
    Sha256Block(h, tail);
    if (padlen == 128) {
        Sha256Block(h, tail + 64);
    }
    for (i = 0; i < 8; ++i) {
        out[i * 4] = (u8)(h[i] >> 24);
        out[i * 4 + 1] = (u8)(h[i] >> 16);
        out[i * 4 + 2] = (u8)(h[i] >> 8);
        out[i * 4 + 3] = (u8)h[i];
    }
}

// ---------------------------------------------------------------------------
// Seed + derivation helpers
// ---------------------------------------------------------------------------
static void HwidDiskReadSeed(VOID)
{
    UNICODE_STRING keyName;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    NTSTATUS status;
    ULONG l = 0;

    RtlInitUnicodeString(&keyName, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\HwidDisk\\Parameters");
    InitializeObjectAttributes(&oa, &keyName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    status = ZwOpenKey(&hKey, KEY_READ, &oa);
    if (NT_SUCCESS(status)) {
        UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 128];
        ULONG len = 0;
        UNICODE_STRING valName;
        RtlInitUnicodeString(&valName, L"Seed");
        status = ZwQueryValueKey(hKey, &valName, KeyValuePartialInformation, buf, sizeof(buf), &len);
        if (NT_SUCCESS(status)) {
            KEY_VALUE_PARTIAL_INFORMATION *info = (KEY_VALUE_PARTIAL_INFORMATION *)buf;
            if (info->Type == REG_SZ && info->DataLength >= sizeof(WCHAR)) {
                WCHAR *ws = (WCHAR *)info->Data;
                ULONG n = info->DataLength / sizeof(WCHAR);
                ULONG i;
                for (i = 0; i < n && i < 63 && ws[i] != 0; ++i) {
                    g_Seed[i] = (char)(ws[i] & 0x7F);
                }
                g_Seed[i] = 0;
            }
        }
        ZwClose(hKey);
    }
    while (g_Seed[l] != 0) ++l;
    DbgPrint("[HwidDisk] seed loaded (len=%u)\n", l);
}

static const char kCrockford[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

static void HwidDiskDeriveSerial(const char *orig, char *out)
{
    static const char kPrefix[] = "hwidlab/disk/v1/";
    u8 buf[HWIDDISK_HASH_MAX];
    u8 digest[32];
    u32 n = 0, i;
    const char *p;

    for (p = kPrefix; *p && n < sizeof(buf) - 1; ++p) buf[n++] = (u8)*p;
    for (p = g_Seed; *p && n < sizeof(buf) - 1; ++p) buf[n++] = (u8)*p;
    if (n < sizeof(buf) - 1) buf[n++] = ':';
    for (p = orig; *p && n < sizeof(buf) - 1; ++p) buf[n++] = (u8)*p;

    Sha256(buf, n, digest);
    for (i = 0; i < HWIDDISK_TOKEN_LEN; ++i) {
        out[i] = kCrockford[digest[i] & 31];
    }
    out[HWIDDISK_TOKEN_LEN] = 0;
}

/* Fill out[0..n-1] with a deterministic Crockford token derived from salt+orig. */
static void HwidDiskFillDerived(const char *salt, const char *orig, ULONG origLen, char *out, ULONG n)
{
    static const char kPrefix[] = "hwidlab/disk-field/v1/";
    u8 buf[HWIDDISK_HASH_MAX];
    u8 digest[32];
    u8 tmp[32];
    u32 m = 0, i;
    const char *p;

    for (p = kPrefix; *p && m < sizeof(buf) - 1; ++p) buf[m++] = (u8)*p;
    for (p = salt; *p && m < sizeof(buf) - 1; ++p) buf[m++] = (u8)*p;
    if (m < sizeof(buf) - 1) buf[m++] = ':';
    for (p = g_Seed; *p && m < sizeof(buf) - 1; ++p) buf[m++] = (u8)*p;
    if (m < sizeof(buf) - 1) buf[m++] = ':';
    for (i = 0; i < origLen && m < sizeof(buf) - 1; ++i) buf[m++] = (u8)orig[i];

    Sha256(buf, m, digest);
    for (i = 0; i < n; ++i) {
        if (i > 0 && (i % 32) == 0) {
            RtlCopyMemory(tmp, digest, sizeof(tmp));
            Sha256(tmp, sizeof(tmp), digest);
        }
        out[i] = kCrockford[digest[i % 32] & 31];
    }
}

/* Fill out[0..n-1] with derived raw bytes from salt+orig (chained SHA-256). */
static void HwidDiskFillBytes(const char *salt, const char *orig, ULONG origLen, u8 *out, ULONG n)
{
    static const char kPrefix[] = "hwidlab/disk-bytes/v1/";
    u8 buf[HWIDDISK_HASH_MAX];
    u8 digest[32];
    u32 m = 0, i, done = 0;
    const char *p;

    for (p = kPrefix; *p && m < sizeof(buf) - 1; ++p) buf[m++] = (u8)*p;
    for (p = salt; *p && m < sizeof(buf) - 1; ++p) buf[m++] = (u8)*p;
    if (m < sizeof(buf) - 1) buf[m++] = ':';
    for (p = g_Seed; *p && m < sizeof(buf) - 1; ++p) buf[m++] = (u8)*p;
    if (m < sizeof(buf) - 1) buf[m++] = ':';
    for (i = 0; i < origLen && m < sizeof(buf) - 1; ++i) buf[m++] = (u8)orig[i];
    Sha256(buf, m, digest);
    while (done < n) {
        for (i = 0; i < 32 && done < n; ++i, ++done) out[done] = digest[i];
        if (done < n) {
            u8 prev[32];
            RtlCopyMemory(prev, digest, 32);
            Sha256(prev, 32, digest);
        }
    }
}

static ULONG HwidDiskStrLen(const char *s, ULONG maxLen)
{
    ULONG n = 0;
    while (n < maxLen && s[n] != 0) n++;
    return n;
}

/* Replace a NUL-terminated text field in place with same-length derived token. */
static void HwidDiskPatchTextInPlace(char *s, ULONG maxLen, const char *salt)
{
    ULONG len = HwidDiskStrLen(s, maxLen);
    char out[128];
    ULONG off;

    if (len == 0) return;
    for (off = 0; off < len; off += 64) {
        ULONG chunk = len - off;
        if (chunk > 64) chunk = 64;
        HwidDiskFillDerived(salt, s + off, chunk, out, chunk);
        RtlCopyMemory(s + off, out, chunk);
    }
}

/* Replace a fixed-width field (not necessarily NUL terminated) in place. */
static void HwidDiskPatchFixedField(char *s, ULONG len, const char *salt)
{
    char out[64];
    ULONG off;

    if (len == 0) return;
    for (off = 0; off < len; off += 64) {
        ULONG chunk = len - off;
        if (chunk > 64) chunk = 64;
        HwidDiskFillDerived(salt, s + off, chunk, out, chunk);
        RtlCopyMemory(s + off, out, chunk);
    }
}

/* Trimmed original serial -> canonical 12-char token, written into a fixed-width
 * space-padded ASCII field. */
static void HwidDiskWriteSerialField(char *dst, ULONG fieldLen, const char *orig, ULONG origLen)
{
    char trimmed[128];
    char token[HWIDDISK_TOKEN_LEN + 1];
    ULONG tlen, i;

    while (origLen > 0 && (orig[origLen - 1] == ' ' || orig[origLen - 1] == 0)) origLen--;
    tlen = origLen;
    if (tlen > sizeof(trimmed) - 1) tlen = sizeof(trimmed) - 1;
    for (i = 0; i < tlen; ++i) trimmed[i] = orig[i];
    trimmed[tlen] = 0;
    HwidDiskDeriveSerial(trimmed, token);
    for (i = 0; i < fieldLen; ++i) {
        dst[i] = (i < HWIDDISK_TOKEN_LEN) ? token[i] : ' ';
    }
}

/* ------------------------------------------------------------------------- */

static void HwidDiskPatchDescriptor(PVOID Buffer, ULONG Length)
{
    PSTORAGE_DEVICE_DESCRIPTOR desc;
    char *s;
    ULONG maxLen, len, start, end, w, i;
    char orig[128];
    char token[HWIDDISK_TOKEN_LEN + 1];

    if (Buffer == NULL || Length < sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        return;
    }
    desc = (PSTORAGE_DEVICE_DESCRIPTOR)Buffer;

    /* Serial number -> canonical 12-char token (existing behaviour). */
    if (desc->SerialNumberOffset != 0 && desc->SerialNumberOffset < Length) {
        maxLen = Length - desc->SerialNumberOffset;
        s = (char *)Buffer + desc->SerialNumberOffset;
        len = 0;
        while (len < maxLen && s[len] != 0) {
            len++;
        }
        if (len > 0 && len < maxLen) {
            start = 0;
            while (start < len && s[start] == ' ') start++;
            end = len;
            while (end > start && s[end - 1] == ' ') end--;
            if (end > start) {
                ULONG tlen = end - start;
                if (tlen > sizeof(orig) - 1) tlen = sizeof(orig) - 1;
                for (i = 0; i < tlen; ++i) orig[i] = s[start + i];
                orig[tlen] = 0;
                HwidDiskDeriveSerial(orig, token);
                w = HWIDDISK_TOKEN_LEN;
                if (w > len) w = len;
                for (i = 0; i < w; ++i) s[i] = token[i];
                s[w] = 0;
            }
        }
    }
    /* Vendor / product / revision strings -> same-length derived tokens. */
    if (desc->VendorIdOffset != 0 && desc->VendorIdOffset < Length) {
        HwidDiskPatchTextInPlace((char *)Buffer + desc->VendorIdOffset, Length - desc->VendorIdOffset, "vendor");
    }
    if (desc->ProductIdOffset != 0 && desc->ProductIdOffset < Length) {
        HwidDiskPatchTextInPlace((char *)Buffer + desc->ProductIdOffset, Length - desc->ProductIdOffset, "product");
    }
    if (desc->ProductRevisionOffset != 0 && desc->ProductRevisionOffset < Length) {
        HwidDiskPatchTextInPlace((char *)Buffer + desc->ProductRevisionOffset, Length - desc->ProductRevisionOffset, "revision");
    }
}

/* Parse a STORAGE_DEVICE_ID_DESCRIPTOR list (Version, Size, NumberOfIdentifiers,
 * then STORAGE_IDENTIFIER entries: CodeSet ULONG, Type ULONG, IdentifierSize
 * USHORT, NextOffset USHORT, Association ULONG, Identifier[idSize]) and derive
 * binary (NAA/EUI) identifier payloads in place. */
static void HwidDiskPatchIdentifierList(u8 *b, ULONG Length, ULONG off)
{
    ULONG count, cur, k;

    if (off + 12 > Length) return;
    count = *(ULONG *)(b + off + 8);
    if (count > 64) return;
    cur = off + 12;
    for (k = 0; k < count; ++k) {
        ULONG codeSet, type;
        USHORT idSize, nextOff;
        u8 *payload;
        u8 derived[64];

        if (cur + 16 > Length) return;
        codeSet = *(ULONG *)(b + cur);
        type = *(ULONG *)(b + cur + 4);
        idSize = *(USHORT *)(b + cur + 8);
        nextOff = *(USHORT *)(b + cur + 10);
        payload = b + cur + 16;
        if (idSize == 0 || cur + 16 + idSize > Length) return;
        if (codeSet == 1 && idSize >= 4) {
            /* binary designator (NAA type 3, EUI-64 type 2, ...): keep the top
             * nibble of byte 0 (NAA format), derive the rest. */
            ULONG n = idSize > sizeof(derived) ? sizeof(derived) : idSize;
            HwidDiskFillBytes("uid-id", (const char *)payload, idSize, derived, n);
            derived[0] = (u8)((payload[0] & 0xF0) | (derived[0] & 0x0F));
            RtlCopyMemory(payload, derived, n);
        }
        UNREFERENCED_PARAMETER(type);
        if (nextOff < 16) return;
        cur += nextOff;
    }
}

/* UniqueId / DeviceId descriptors: replace printable ASCII runs (>= 4 chars)
 * with same-length derived tokens; also derive binary NAA/EUI identifiers. */
static void HwidDiskPatchUniqueId(PVOID Buffer, ULONG Length)
{
    u8 *b = (u8 *)Buffer;
    ULONG i = 0;

    if (b == NULL) return;
    if (Length >= 28 && *(ULONG *)(b + 0) == 1) {
        /* STORAGE_DEVICE_UNIQUE_IDENTIFIER: Version, Size, IdOffset, DeviceOffset */
        HwidDiskPatchIdentifierList(b, Length, *(ULONG *)(b + 8));
    }
    while (i < Length) {
        ULONG start = i;
        while (i < Length && b[i] >= 0x20 && b[i] <= 0x7E) i++;
        if (i - start >= 4) {
            char out[64];
            ULONG off, run = i - start;
            for (off = 0; off < run; off += 64) {
                ULONG chunk = run - off;
                if (chunk > 64) chunk = 64;
                HwidDiskFillDerived("uid", (const char *)b + start + off, chunk, out, chunk);
                RtlCopyMemory(b + start + off, out, chunk);
            }
        }
        if (i == start) i++;
    }
}

/* NVMe Identify Controller data (4096 bytes): SN 4..23, MN 24..63, FR 64..71. */
static void HwidDiskPatchNvmeIdentify(PVOID Data, ULONG Length)
{
    u8 *d = (u8 *)Data;
    char orig[48];
    char out[64];
    ULONG i;

    if (d == NULL || Length < 72) return;

    /* Serial number (20 bytes, ASCII, space padded) -> canonical token. */
    for (i = 0; i < 20 && i < sizeof(orig) - 1; ++i) orig[i] = (char)d[4 + i];
    orig[20] = 0;
    HwidDiskWriteSerialField((char *)d + 4, 20, orig, 20);

    /* Model number (40 bytes). */
    for (i = 0; i < 40 && i < sizeof(orig) - 1; ++i) orig[i] = (char)d[24 + i];
    orig[40] = 0;
    HwidDiskFillDerived("nvme-mn", orig, 40, out, 40);
    RtlCopyMemory(d + 24, out, 40);

    /* Firmware revision (8 bytes). */
    for (i = 0; i < 8; ++i) orig[i] = (char)d[64 + i];
    orig[8] = 0;
    HwidDiskFillDerived("nvme-fr", orig, 8, out, 8);
    RtlCopyMemory(d + 64, out, 8);
}

/* STORAGE_PROTOCOL_DATA_DESCRIPTOR reply to StorageDeviceProtocolSpecificProperty /
 * StorageAdapterProtocolSpecificProperty. */
static void HwidDiskPatchProtocolSpecific(PVOID Buffer, ULONG Length)
{
    u8 *b = (u8 *)Buffer;
    ULONG proto, dataType, reqValue, dataOff, dataLen, start;

    if (b == NULL || Length < 8 + 40) return;
    proto = *(ULONG *)(b + 8 + 0);
    dataType = *(ULONG *)(b + 8 + 4);
    reqValue = *(ULONG *)(b + 8 + 8);
    dataOff = *(ULONG *)(b + 8 + 16);
    dataLen = *(ULONG *)(b + 8 + 20);
    /* ProtocolTypeNvme = 2, NVMeDataTypeIdentify = 1, NVME_IDENTIFY_CNS_CONTROLLER = 1 */
    if (proto != 2 || dataType != 1 || reqValue != 1) return;
    if (dataOff < 40 || dataOff > Length - 8) return;
    start = 8 + dataOff;
    if (start >= Length) return;
    if (dataLen > Length - start) dataLen = Length - start;
    HwidDiskPatchNvmeIdentify(b + start, dataLen);
}

static BOOLEAN HwidDiskIsScsiInquiry(PUCHAR cdb, UCHAR cdbLen)
{
    return (cdbLen >= 6 && cdb[0] == 0x12);
}

static void HwidDiskPatchScsiInquiry(PVOID Data, ULONG Length, PUCHAR Cdb, UCHAR CdbLen)
{
    u8 *d = (u8 *)Data;

    if (d == NULL || Length < 36 || CdbLen < 6) return;
    if (Cdb[0] != 0x12) return;

    if ((Cdb[1] & 1) == 0) {
        /* Standard INQUIRY: vendor 8, product 16, revision 4 (space padded). */
        HwidDiskPatchFixedField((char *)d + 8, 8, "scsi-vendor");
        HwidDiskPatchFixedField((char *)d + 16, 16, "scsi-product");
        HwidDiskPatchFixedField((char *)d + 32, 4, "scsi-revision");
        return;
    }
    if (Length < 4) return;
    {
        ULONG pageLen = ((ULONG)d[2] << 8) | d[3];
        UCHAR page = Cdb[2];
        if (pageLen == 0 || pageLen > Length - 4) return;
        if (page == 0x80) {
            /* Unit serial number: canonical token, space padded to page length. */
            HwidDiskWriteSerialField((char *)d + 4, pageLen, (const char *)d + 4, pageLen);
        } else if (page == 0x83) {
            /* Device identification page: descriptors of
             * { codeSet, (assoc<<4)|type, reserved, len, payload... }.
             * Derive binary NAA/EUI payloads structurally, then printable runs. */
            ULONG off = 0;
            while (off + 4 <= pageLen) {
                UCHAR codeSet = d[4 + off];
                UCHAR len = d[4 + off + 3];
                if (len == 0 || off + 4 + len > pageLen) break;
                if (codeSet == 1 && len >= 4) {
                    u8 derived[64];
                    ULONG n = len > sizeof(derived) ? sizeof(derived) : len;
                    HwidDiskFillBytes("vpd83-id", (const char *)(d + 4 + off + 4), len, derived, n);
                    derived[0] = (u8)((d[4 + off + 4] & 0xF0) | (derived[0] & 0x0F));
                    RtlCopyMemory(d + 4 + off + 4, derived, n);
                }
                off += 4 + len;
            }
            HwidDiskPatchUniqueId(d + 4, pageLen);
        }
    }
}

/* Read an ATA-string field (16-bit words, chars byte-swapped per word) into ASCII. */
static void HwidDiskAtaReadField(const u8 *src, ULONG fieldBytes, char *out)
{
    ULONG k;
    for (k = 0; k + 1 < fieldBytes; k += 2) {
        out[k] = (char)src[k + 1];
        out[k + 1] = (char)src[k];
    }
    out[fieldBytes] = 0;
}

/* Write an ASCII string into an ATA-string field (pads with spaces). */
static void HwidDiskAtaWriteField(u8 *dst, ULONG fieldBytes, const char *asciiSrc, ULONG srcLen)
{
    ULONG k;
    for (k = 0; k + 1 < fieldBytes; k += 2) {
        u8 hi = (k < srcLen) ? (u8)asciiSrc[k] : (u8)' ';
        u8 lo = (k + 1 < srcLen) ? (u8)asciiSrc[k + 1] : (u8)' ';
        dst[k] = lo;
        dst[k + 1] = hi;
    }
}

static void HwidDiskPatchAtaIdentify(PVOID Data, ULONG Length)
{
    u8 *d = (u8 *)Data;
    char orig[64];
    char derived[64];
    char field[64];

    if (d == NULL || Length < 512) return;

    /* Serial words 10..19 -> bytes 20..39 (20 bytes). */
    HwidDiskAtaReadField(d + 20, 20, orig);
    HwidDiskWriteSerialField(derived, 20, orig, 20);
    HwidDiskAtaWriteField(d + 20, 20, derived, 20);

    /* Firmware words 23..26 -> bytes 46..53 (8 bytes). */
    HwidDiskAtaReadField(d + 46, 8, orig);
    HwidDiskFillDerived("ata-fw", orig, 8, field, 8);
    HwidDiskAtaWriteField(d + 46, 8, field, 8);

    /* Model words 27..46 -> bytes 54..93 (40 bytes). */
    HwidDiskAtaReadField(d + 54, 40, orig);
    HwidDiskFillDerived("ata-model", orig, 40, field, 40);
    HwidDiskAtaWriteField(d + 54, 40, field, 40);
}

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------
static PHWIDDISK_PATCH_CTX HwidDiskPrepareBuffered(HWIDDISK_PATCH_KIND kind, PVOID data, ULONG len,
                                                   PUCHAR cdb, UCHAR cdbLen)
{
    PHWIDDISK_PATCH_CTX ctx;

    if (data == NULL || len == 0 || len > HWIDDISK_PATCH_MAX) return NULL;
    ctx = (PHWIDDISK_PATCH_CTX)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*ctx), 'kdiH');
    if (ctx == NULL) return NULL;
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Kind = kind;
    ctx->SystemAddress = data;
    ctx->Length = len;
    if (cdb != NULL && cdbLen > 0) {
        ctx->CdbLength = (cdbLen > 16) ? 16 : cdbLen;
        RtlCopyMemory(ctx->Cdb, cdb, ctx->CdbLength);
    }
    return ctx;
}

static PHWIDDISK_PATCH_CTX HwidDiskPrepareDirect(HWIDDISK_PATCH_KIND kind, PVOID *fieldPtr, PVOID userBuf,
                                                 ULONG len, PUCHAR cdb, UCHAR cdbLen)
{
    PMDL mdl;
    PVOID sysAddr;
    PHWIDDISK_PATCH_CTX ctx;

    if (userBuf == NULL || len == 0 || len > HWIDDISK_PATCH_MAX) return NULL;
    if ((ULONG_PTR)userBuf >= (ULONG_PTR)MmUserProbeAddress) return NULL;
    mdl = IoAllocateMdl(userBuf, len, FALSE, FALSE, NULL);
    if (mdl == NULL) return NULL;
    __try {
        MmProbeAndLockPages(mdl, UserMode, IoWriteAccess);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        IoFreeMdl(mdl);
        return NULL;
    }
    sysAddr = MmGetSystemAddressForMdlSafe(mdl, LowPagePriority | MdlMappingNoExecute);
    if (sysAddr == NULL) {
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return NULL;
    }
    ctx = (PHWIDDISK_PATCH_CTX)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*ctx), 'kdiH');
    if (ctx == NULL) {
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return NULL;
    }
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Kind = kind;
    ctx->Mdl = mdl;
    ctx->SystemAddress = sysAddr;
    ctx->Length = len;
    UNREFERENCED_PARAMETER(fieldPtr);
    if (cdb != NULL && cdbLen > 0) {
        ctx->CdbLength = (cdbLen > 16) ? 16 : cdbLen;
        RtlCopyMemory(ctx->Cdb, cdb, ctx->CdbLength);
    }
    return ctx;
}

static NTSTATUS HwidDiskPatchComplete(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    if (Context != NULL) {
        ULONG_PTR c = (ULONG_PTR)Context;
        if (c <= HWIDDISK_PATCH_DEVICE_ID) {
            PVOID sys = Irp->AssociatedIrp.SystemBuffer;
            ULONG len = (ULONG)Irp->IoStatus.Information;
            if (len > 0x100000) len = 0x100000;
            if (sys != NULL && NT_SUCCESS(Irp->IoStatus.Status)) {
                if (c == HWIDDISK_PATCH_DEVICE_PROP) {
                    HwidDiskPatchDescriptor(sys, len);
                } else if (c == HWIDDISK_PATCH_UNIQUE_ID) {
                    HwidDiskPatchUniqueId(sys, len);
                } else if (c == HWIDDISK_PATCH_PROTOCOL_SPEC) {
                    HwidDiskPatchProtocolSpecific(sys, len);
                } else if (c == HWIDDISK_PATCH_DEVICE_ID) {
                    /* STORAGE_DEVICE_ID_DESCRIPTOR: identifiers start at +12 */
                    HwidDiskPatchIdentifierList((u8 *)sys, len, 0);
                    HwidDiskPatchUniqueId(sys, len);
                }
            }
        } else {
            PHWIDDISK_PATCH_CTX ctx = (PHWIDDISK_PATCH_CTX)Context;
            if (NT_SUCCESS(Irp->IoStatus.Status)) {
                if (ctx->Kind == PatchScsiBuffered || ctx->Kind == PatchScsiDirect) {
                    HwidDiskPatchScsiInquiry(ctx->SystemAddress, ctx->Length, ctx->Cdb, ctx->CdbLength);
                } else if (ctx->Kind == PatchAtaBuffered || ctx->Kind == PatchAtaDirect) {
                    HwidDiskPatchAtaIdentify(ctx->SystemAddress, ctx->Length);
                }
            }
            if (ctx->Mdl != NULL) {
                MmUnlockPages(ctx->Mdl);
                IoFreeMdl(ctx->Mdl);
            }
            ExFreePoolWithTag(ctx, 'kdiH');
        }
    }
    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS HwidDiskDispatchControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PDEVICE_EXTENSION devExt = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = irpSp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = irpSp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = irpSp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID sys = Irp->AssociatedIrp.SystemBuffer;
    PVOID completionContext = NULL;

    if (Irp->MdlAddress == NULL && sys != NULL) {
        if (code == IOCTL_STORAGE_QUERY_PROPERTY && inLen >= sizeof(STORAGE_PROPERTY_QUERY)) {
            PSTORAGE_PROPERTY_QUERY q = (PSTORAGE_PROPERTY_QUERY)sys;
            if (q->QueryType == PropertyStandardQuery) {
                if (q->PropertyId == StorageDeviceProperty) {
                    completionContext = (PVOID)(ULONG_PTR)HWIDDISK_PATCH_DEVICE_PROP;
                } else if (q->PropertyId == StorageDeviceUniqueIdProperty) {
                    completionContext = (PVOID)(ULONG_PTR)HWIDDISK_PATCH_UNIQUE_ID;
                } else if (q->PropertyId == StorageDeviceIdProperty) {
                    completionContext = (PVOID)(ULONG_PTR)HWIDDISK_PATCH_DEVICE_ID;
                } else if (q->PropertyId == StorageDeviceProtocolSpecificProperty ||
                           q->PropertyId == StorageAdapterProtocolSpecificProperty) {
                    completionContext = (PVOID)(ULONG_PTR)HWIDDISK_PATCH_PROTOCOL_SPEC;
                }
            }
        } else if (code == IOCTL_SCSI_PASS_THROUGH && inLen >= sizeof(SCSI_PASS_THROUGH)) {
            PSCSI_PASS_THROUGH s = (PSCSI_PASS_THROUGH)sys;
            if (HwidDiskIsScsiInquiry(s->Cdb, s->CdbLength) && s->DataTransferLength > 0 &&
                s->DataBufferOffset + s->DataTransferLength <= outLen) {
                completionContext = HwidDiskPrepareBuffered(PatchScsiBuffered,
                    (PUCHAR)sys + s->DataBufferOffset, s->DataTransferLength, s->Cdb, s->CdbLength);
            }
        } else if (code == IOCTL_SCSI_PASS_THROUGH_DIRECT && inLen >= sizeof(SCSI_PASS_THROUGH_DIRECT)) {
            PSCSI_PASS_THROUGH_DIRECT s = (PSCSI_PASS_THROUGH_DIRECT)sys;
            if (HwidDiskIsScsiInquiry(s->Cdb, s->CdbLength) && s->DataIn != 0) {
                completionContext = HwidDiskPrepareDirect(PatchScsiDirect, &s->DataBuffer, s->DataBuffer,
                    s->DataTransferLength, s->Cdb, s->CdbLength);
            }
        } else if (code == IOCTL_ATA_PASS_THROUGH && inLen >= sizeof(ATA_PASS_THROUGH_EX)) {
            PATA_PASS_THROUGH_EX a = (PATA_PASS_THROUGH_EX)sys;
            if ((a->AtaFlags & ATA_FLAGS_DATA_IN) && a->CurrentTaskFile[6] == 0xEC &&
                a->DataTransferLength >= 512 && a->DataBufferOffset + 512 <= outLen) {
                completionContext = HwidDiskPrepareBuffered(PatchAtaBuffered,
                    (PUCHAR)sys + a->DataBufferOffset, 512, NULL, 0);
            }
        } else if (code == IOCTL_ATA_PASS_THROUGH_DIRECT && inLen >= sizeof(ATA_PASS_THROUGH_DIRECT)) {
            PATA_PASS_THROUGH_DIRECT a = (PATA_PASS_THROUGH_DIRECT)sys;
            if ((a->AtaFlags & ATA_FLAGS_DATA_IN) && a->CurrentTaskFile[6] == 0xEC &&
                a->DataTransferLength >= 512) {
                completionContext = HwidDiskPrepareDirect(PatchAtaDirect, &a->DataBuffer, a->DataBuffer,
                    512, NULL, 0);
            }
        }
    }

    if (completionContext != NULL) {
        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, HwidDiskPatchComplete, completionContext, TRUE, TRUE, TRUE);
        return IoCallDriver(devExt->LowerDeviceObject, Irp);
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(devExt->LowerDeviceObject, Irp);
}

static NTSTATUS HwidDiskDispatchPower(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PDEVICE_EXTENSION devExt = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(devExt->LowerDeviceObject, Irp);
}

static NTSTATUS HwidDiskPnpRemoveComplete(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    PDEVICE_EXTENSION devExt = (PDEVICE_EXTENSION)Context;
    IoDetachDevice(devExt->LowerDeviceObject);
    IoDeleteDevice(DeviceObject);
    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS HwidDiskDispatchPnp(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PDEVICE_EXTENSION devExt = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);

    if (irpSp->MinorFunction == IRP_MN_REMOVE_DEVICE) {
        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, HwidDiskPnpRemoveComplete, devExt, TRUE, TRUE, TRUE);
        return IoCallDriver(devExt->LowerDeviceObject, Irp);
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(devExt->LowerDeviceObject, Irp);
}

static NTSTATUS HwidDiskPassThrough(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PDEVICE_EXTENSION devExt = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(devExt->LowerDeviceObject, Irp);
}

NTSTATUS HwidDiskAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject)
{
    PDEVICE_OBJECT filterDevice = NULL;
    PDEVICE_EXTENSION devExt;
    NTSTATUS status;

    status = IoCreateDevice(DriverObject, sizeof(DEVICE_EXTENSION), NULL, FILE_DEVICE_DISK,
                            FILE_DEVICE_SECURE_OPEN, FALSE, &filterDevice);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    devExt = (PDEVICE_EXTENSION)filterDevice->DeviceExtension;
    RtlZeroMemory(devExt, sizeof(*devExt));

    devExt->LowerDeviceObject = IoAttachDeviceToDeviceStack(filterDevice, PhysicalDeviceObject);
    if (devExt->LowerDeviceObject == NULL) {
        IoDeleteDevice(filterDevice);
        return STATUS_NO_SUCH_DEVICE;
    }

    if (devExt->LowerDeviceObject->Flags & DO_BUFFERED_IO) filterDevice->Flags |= DO_BUFFERED_IO;
    if (devExt->LowerDeviceObject->Flags & DO_DIRECT_IO) filterDevice->Flags |= DO_DIRECT_IO;
    if (devExt->LowerDeviceObject->Flags & DO_POWER_PAGABLE) filterDevice->Flags |= DO_POWER_PAGABLE;
    if (devExt->LowerDeviceObject->Characteristics & FILE_REMOVABLE_MEDIA) filterDevice->Characteristics |= FILE_REMOVABLE_MEDIA;

    filterDevice->Flags &= ~DO_DEVICE_INITIALIZING;
    DbgPrint("[HwidDisk] filter attached\n");
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    ULONG i;

    UNREFERENCED_PARAMETER(RegistryPath);
    DbgPrint("[HwidDisk] DriverEntry\n");

    HwidDiskReadSeed();

    DriverObject->DriverExtension->AddDevice = HwidDiskAddDevice;
    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; ++i) {
        DriverObject->MajorFunction[i] = HwidDiskPassThrough;
    }
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = HwidDiskDispatchControl;
    DriverObject->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = HwidDiskDispatchControl;
    DriverObject->MajorFunction[IRP_MJ_PNP] = HwidDiskDispatchPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = HwidDiskDispatchPower;
    return STATUS_SUCCESS;
}
