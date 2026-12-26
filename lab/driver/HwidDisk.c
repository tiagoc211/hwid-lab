// HwidDisk.c - hwid-lab Phase 4: DiskDrive class upper filter that spoofs the
// disk serial number returned in STORAGE_DEVICE_DESCRIPTOR
// (IOCTL_STORAGE_QUERY_PROPERTY / StorageDeviceProperty).
//
// Install as a class upper filter of DiskDrive (HKLM\...\Class\{4D36E967-...}\
// UpperFilters += HwidDisk) with the service HwidDisk (start= boot); a reboot
// attaches the filter to every disk (see install-hwiddisk.ps1).
//
// Each disk gets a stable derived serial (same disk -> same token every boot):
//   hash  = SHA-256("hwidlab/disk/v1/" + seed + ":" + original_serial_trimmed)
//   token = first 12 symbols of hash bytes & 31 over Crockford base32
//           "0123456789ABCDEFGHJKMNPQRSTVWXYZ"
// seed = HKLM\SYSTEM\CurrentControlSet\Services\HwidDisk\Parameters\Seed
// (REG_SZ; default "hwidlab-default"). The token overwrites the original serial
// string in the response buffer, never past the original NUL terminator.

#include <ntddk.h>
#include <ntddstor.h>

#define HWIDDISK_SEED_MAX   96
#define HWIDDISK_TOKEN_LEN  12
#define HWIDDISK_HASH_MAX   512

typedef struct _DEVICE_EXTENSION {
    PDEVICE_OBJECT LowerDeviceObject;
} DEVICE_EXTENSION, *PDEVICE_EXTENSION;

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
    RtlCopyMemory(tail, data + (u64)n * 64, rem);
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
// Seed + serial derivation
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

static void HwidDiskDeriveSerial(const char *orig, char *out)
{
    static const char kAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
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
        out[i] = kAlphabet[digest[i] & 31];
    }
    out[HWIDDISK_TOKEN_LEN] = 0;
}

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
    if (desc->SerialNumberOffset == 0 || desc->SerialNumberOffset >= Length) {
        return;
    }
    maxLen = Length - desc->SerialNumberOffset;
    s = (char *)Buffer + desc->SerialNumberOffset;
    len = 0;
    while (len < maxLen && s[len] != 0) {
        len++;
    }
    if (len == 0 || len >= maxLen) {
        return; // empty or not NUL-terminated inside the buffer
    }
    start = 0;
    while (start < len && s[start] == ' ') start++;
    end = len;
    while (end > start && s[end - 1] == ' ') end--;
    if (end == start) {
        return;
    }
    {
        ULONG tlen = end - start;
        if (tlen > sizeof(orig) - 1) tlen = sizeof(orig) - 1;
        for (i = 0; i < tlen; ++i) orig[i] = s[start + i];
        orig[tlen] = 0;
    }
    HwidDiskDeriveSerial(orig, token);
    w = HWIDDISK_TOKEN_LEN;
    if (w > len) w = len;
    for (i = 0; i < w; ++i) s[i] = token[i];
    s[w] = 0;
}

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------
static NTSTATUS HwidDiskQueryComplete(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Context);

    if (NT_SUCCESS(Irp->IoStatus.Status) && Irp->MdlAddress == NULL &&
        Irp->AssociatedIrp.SystemBuffer != NULL && Irp->IoStatus.Information >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        ULONG len = (ULONG)Irp->IoStatus.Information;
        if (len > 0x100000) len = 0x100000;
        HwidDiskPatchDescriptor(Irp->AssociatedIrp.SystemBuffer, len);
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
    BOOLEAN patchable = FALSE;

    if (irpSp->Parameters.DeviceIoControl.IoControlCode == IOCTL_STORAGE_QUERY_PROPERTY &&
        irpSp->Parameters.DeviceIoControl.InputBufferLength >= sizeof(STORAGE_PROPERTY_QUERY) &&
        Irp->AssociatedIrp.SystemBuffer != NULL) {
        PSTORAGE_PROPERTY_QUERY q = (PSTORAGE_PROPERTY_QUERY)Irp->AssociatedIrp.SystemBuffer;
        if (q->PropertyId == StorageDeviceProperty && q->QueryType == PropertyStandardQuery) {
            patchable = TRUE;
        }
    }

    if (patchable) {
        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, HwidDiskQueryComplete, devExt, TRUE, TRUE, TRUE);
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
