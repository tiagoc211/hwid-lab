// HwidNet.c - hwid-lab Phase 4: NDIS 6 lightweight filter (LWF) that reports a
// derived MAC address to upper layers.
//
// Installed as an NDIS modifying filter service "HwidNet" (see HwidNet.inf /
// install-hwidnet.ps1). Attaches to every Ethernet/Wi-Fi miniport. At attach it
// derives a locally administered MAC from the adapter's original MAC and the
// seed:
//   hash  = SHA-256("hwidlab/net/v1/" + seed + ":" + orig_mac_12hex)
//   spoof = 02 : hash[0] : hash[1] : hash[2] : hash[3] : hash[4]
// It answers OID_802_3_CURRENT_ADDRESS / OID_802_3_PERMANENT_ADDRESS queries
// with that MAC and passes everything else (data path, other OIDs) through.
// seed = HKLM\SYSTEM\CurrentControlSet\Services\HwidNet\Parameters\Seed (REG_SZ).

#pragma warning(push)
#pragma warning(disable : 4324) /* NDIS headers pad unnamed structs with alignment specifiers */
#include <ndis.h>
#pragma warning(pop)

#define HWIDNET_SEED_MAX 96

typedef struct _HWIDNET_CTX {
    NDIS_HANDLE FilterHandle;
    BOOLEAN SpoofValid;
    UCHAR SpoofMac[6];
} HWIDNET_CTX, *PHWIDNET_CTX;

static NDIS_HANDLE g_FilterDriverHandle = NULL;
static char g_Seed[HWIDNET_SEED_MAX] = "hwidnet-default";

/* Temporary diagnostics (written to Parameters\Diag* on attach/detach). */
static volatile LONG g_DiagAttach = 0;
static volatile LONG g_DiagDetach = 0;
static volatile LONG g_DiagOidCount = 0;
static volatile LONG g_DiagHit = 0;
static volatile LONG g_DiagClone = 0;
static volatile ULONG g_DiagLastOid = 0;
static volatile ULONG g_DiagLastType = 0;

static void HwidNetDiagDword(PCWSTR name, ULONG value)
{
    RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"HwidNet\\Parameters", name, REG_DWORD, &value, sizeof(value));
}
static void HwidNetDiagBin(PCWSTR name, PVOID data, ULONG len)
{
    RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"HwidNet\\Parameters", name, REG_BINARY, data, len);
}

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
    NdisZeroMemory(tail, sizeof(tail));
    NdisMoveMemory(tail, data + (u64)n * 64, rem);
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
// Seed (\\Registry\\Machine\\System\\CurrentControlSet\\Services\\HwidNet\\Parameters\\Seed)
// ---------------------------------------------------------------------------
static void HwidNetReadSeed(VOID)
{
    UNICODE_STRING keyName;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    NTSTATUS status;
    ULONG l = 0;

    RtlInitUnicodeString(&keyName, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\HwidNet\\Parameters");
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
    DbgPrint("[HwidNet] seed loaded (len=%u)\n", l);
}

static void HwidNetInitLog(ULONG step, NTSTATUS status)
{
    ULONG v[2];
    v[0] = step;
    v[1] = (ULONG)status;
    RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"HwidNet\\Parameters", L"InitLog", REG_BINARY, v, sizeof(v));
}

// ---------------------------------------------------------------------------
// Derivation
// ---------------------------------------------------------------------------
static void HwidNetDeriveMac(const UCHAR orig[6], UCHAR out[6])
{
    static const char kPrefix[] = "hwidlab/net/v1/";
    static const char kHex[] = "0123456789abcdef";
    u8 buf[256];
    u8 digest[32];
    u32 n = 0;
    const char *p;
    int i;

    for (p = kPrefix; *p && n < sizeof(buf) - 1; ++p) buf[n++] = (u8)*p;
    for (p = g_Seed; *p && n < sizeof(buf) - 1; ++p) buf[n++] = (u8)*p;
    if (n < sizeof(buf) - 1) buf[n++] = ':';
    for (i = 0; i < 6; ++i) {
        buf[n++] = (u8)kHex[orig[i] >> 4];
        buf[n++] = (u8)kHex[orig[i] & 0x0F];
    }
    Sha256(buf, n, digest);
    out[0] = 0x02;
    out[1] = digest[0];
    out[2] = digest[1];
    out[3] = digest[2];
    out[4] = digest[3];
    out[5] = digest[4];
}

// ---------------------------------------------------------------------------
// NDIS filter handlers
// ---------------------------------------------------------------------------
static NDIS_STATUS HwidNetSetOptions(NDIS_HANDLE NdisDriverHandle, NDIS_HANDLE DriverContext)
{
    UNREFERENCED_PARAMETER(NdisDriverHandle);
    UNREFERENCED_PARAMETER(DriverContext);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS HwidNetAttach(NDIS_HANDLE NdisFilterHandle, NDIS_HANDLE FilterDriverContext,
                                 PNDIS_FILTER_ATTACH_PARAMETERS AttachParameters)
{
    PHWIDNET_CTX ctx = NULL;
    NDIS_FILTER_ATTRIBUTES attrs;
    NDIS_STATUS status;

    UNREFERENCED_PARAMETER(FilterDriverContext);

    status = NdisAllocateMemoryWithTag((PVOID *)&ctx, sizeof(HWIDNET_CTX), 'tnwH');
    if (status != NDIS_STATUS_SUCCESS) {
        return status;
    }
    NdisZeroMemory(ctx, sizeof(*ctx));
    ctx->FilterHandle = NdisFilterHandle;
    ctx->SpoofValid = FALSE;
    if (AttachParameters->MacAddressLength == 6 && AttachParameters->CurrentMacAddress != NULL) {
        HwidNetDeriveMac(AttachParameters->CurrentMacAddress, ctx->SpoofMac);
        ctx->SpoofValid = TRUE;
        HwidNetDiagBin(L"DiagOrigMac", AttachParameters->CurrentMacAddress, 6);
        HwidNetDiagBin(L"DiagSpoofMac", ctx->SpoofMac, 6);
    }
    HwidNetDiagDword(L"DiagAttachCount", (ULONG)(++g_DiagAttach));
    HwidNetDiagDword(L"DiagAttachLen", AttachParameters->MacAddressLength);
    HwidNetDiagDword(L"DiagSpoofValid", ctx->SpoofValid ? 1u : 0u);
    HwidNetDiagDword(L"DiagAttachIfIndex", AttachParameters->IfIndex);
    NdisZeroMemory(&attrs, sizeof(attrs));
    attrs.Header.Type = NDIS_OBJECT_TYPE_FILTER_ATTRIBUTES;
    attrs.Header.Revision = NDIS_FILTER_ATTRIBUTES_REVISION_1;
    attrs.Header.Size = NDIS_SIZEOF_FILTER_ATTRIBUTES_REVISION_1;
    attrs.Flags = 0;
    NdisFSetAttributes(NdisFilterHandle, ctx, &attrs);
    DbgPrint("[HwidNet] attach (spoof=%u)\n", (ULONG)ctx->SpoofValid);
    return NDIS_STATUS_SUCCESS;
}

static VOID HwidNetDetach(NDIS_HANDLE FilterModuleContext)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    HwidNetDiagDword(L"DiagDetachCount", (ULONG)(++g_DiagDetach));
    HwidNetDiagDword(L"DiagOidCount", (ULONG)g_DiagOidCount);
    HwidNetDiagDword(L"DiagHit", (ULONG)g_DiagHit);
    HwidNetDiagDword(L"DiagClone", (ULONG)g_DiagClone);
    HwidNetDiagDword(L"DiagLastOid", (ULONG)g_DiagLastOid);
    HwidNetDiagDword(L"DiagLastType", (ULONG)g_DiagLastType);
    if (ctx != NULL) {
        NdisFreeMemory(ctx, sizeof(HWIDNET_CTX), 0);
    }
}

static NDIS_STATUS HwidNetRestart(NDIS_HANDLE FilterModuleContext, PNDIS_FILTER_RESTART_PARAMETERS RestartParameters)
{
    UNREFERENCED_PARAMETER(FilterModuleContext);
    UNREFERENCED_PARAMETER(RestartParameters);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS HwidNetPause(NDIS_HANDLE FilterModuleContext, PNDIS_FILTER_PAUSE_PARAMETERS PauseParameters)
{
    UNREFERENCED_PARAMETER(FilterModuleContext);
    UNREFERENCED_PARAMETER(PauseParameters);
    return NDIS_STATUS_SUCCESS;
}

static VOID HwidNetSendNbl(NDIS_HANDLE FilterModuleContext, PNET_BUFFER_LIST NetBufferLists,
                           NDIS_PORT_NUMBER PortNumber, ULONG SendFlags)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    NdisFSendNetBufferLists(ctx->FilterHandle, NetBufferLists, PortNumber, SendFlags);
}

static VOID HwidNetSendNblComplete(NDIS_HANDLE FilterModuleContext, PNET_BUFFER_LIST NetBufferLists, ULONG SendCompleteFlags)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    NdisFSendNetBufferListsComplete(ctx->FilterHandle, NetBufferLists, SendCompleteFlags);
}

static VOID HwidNetReceiveNbl(NDIS_HANDLE FilterModuleContext, PNET_BUFFER_LIST NetBufferLists,
                              NDIS_PORT_NUMBER PortNumber, ULONG NumberOfNetBufferLists, ULONG ReceiveFlags)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    NdisFIndicateReceiveNetBufferLists(ctx->FilterHandle, NetBufferLists, PortNumber, NumberOfNetBufferLists, ReceiveFlags);
}

static VOID HwidNetReturnNbl(NDIS_HANDLE FilterModuleContext, PNET_BUFFER_LIST NetBufferLists, ULONG ReturnFlags)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    NdisFReturnNetBufferLists(ctx->FilterHandle, NetBufferLists, ReturnFlags);
}

static VOID HwidNetOidRequestComplete(NDIS_HANDLE FilterModuleContext, PNDIS_OID_REQUEST OidRequest, NDIS_STATUS Status);

/* Clone-and-forward (same pattern as the Microsoft netlwf sample): non-intercepted
 * requests are cloned, the clone is forwarded with NdisFOidRequest, and when the
 * clone completes we copy the result fields back to the original request, free the
 * clone and complete the original. */
static NDIS_STATUS HwidNetOidRequest(NDIS_HANDLE FilterModuleContext, PNDIS_OID_REQUEST OidRequest)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    PNDIS_OID_REQUEST clone = NULL;
    NDIS_STATUS status;

    g_DiagOidCount++;
    g_DiagLastOid = OidRequest->DATA.QUERY_INFORMATION.Oid;
    g_DiagLastType = (ULONG)OidRequest->RequestType;
    if (g_DiagOidCount > 4000) { g_DiagOidCount = 0; } /* keep counter small */

    if (ctx->SpoofValid && OidRequest->RequestType == NdisRequestQueryInformation &&
        (OidRequest->DATA.QUERY_INFORMATION.Oid == OID_802_3_CURRENT_ADDRESS ||
         OidRequest->DATA.QUERY_INFORMATION.Oid == OID_802_3_PERMANENT_ADDRESS)) {
        if (OidRequest->DATA.QUERY_INFORMATION.InformationBufferLength >= 6) {
            NdisMoveMemory(OidRequest->DATA.QUERY_INFORMATION.InformationBuffer, ctx->SpoofMac, 6);
            OidRequest->DATA.QUERY_INFORMATION.BytesWritten = 6;
            OidRequest->DATA.QUERY_INFORMATION.BytesNeeded = 6;
            g_DiagHit++;
            /* Answer synchronously: NDIS completes the request upward when we return a
             * non-PENDING status. Do NOT call NdisFOidRequestComplete here (that would
             * double-complete the request and trip an NDIS refcount imbalance). */
            return NDIS_STATUS_SUCCESS;
        }
    }

    status = NdisAllocateCloneOidRequest(ctx->FilterHandle, OidRequest, 'tnwH', &clone);
    if (status != NDIS_STATUS_SUCCESS) {
        switch (OidRequest->RequestType) {
        case NdisRequestSetInformation:
            OidRequest->DATA.SET_INFORMATION.BytesRead = 0;
            OidRequest->DATA.SET_INFORMATION.BytesNeeded = 0;
            break;
        default:
            OidRequest->DATA.QUERY_INFORMATION.BytesWritten = 0;
            OidRequest->DATA.QUERY_INFORMATION.BytesNeeded = 0;
            break;
        }
        return status;
    }
    g_DiagClone++;
    *(PNDIS_OID_REQUEST *)&clone->SourceReserved[0] = OidRequest;
    clone->RequestId = OidRequest->RequestId;
    status = NdisFOidRequest(ctx->FilterHandle, clone);
    if (status != NDIS_STATUS_PENDING) {
        HwidNetOidRequestComplete(ctx, clone, status);
    }
    return NDIS_STATUS_PENDING;
}

static VOID HwidNetOidRequestComplete(NDIS_HANDLE FilterModuleContext, PNDIS_OID_REQUEST OidRequest, NDIS_STATUS Status)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    PNDIS_OID_REQUEST original = *(PNDIS_OID_REQUEST *)&OidRequest->SourceReserved[0];

    if (original == NULL) {
        /* Not one of our clones (e.g. a request our filter originated). */
        NdisFOidRequestComplete(ctx->FilterHandle, OidRequest, Status);
        return;
    }
    switch (OidRequest->RequestType) {
    case NdisRequestMethod:
        original->DATA.METHOD_INFORMATION.OutputBufferLength = OidRequest->DATA.METHOD_INFORMATION.OutputBufferLength;
        original->DATA.METHOD_INFORMATION.BytesRead = OidRequest->DATA.METHOD_INFORMATION.BytesRead;
        original->DATA.METHOD_INFORMATION.BytesNeeded = OidRequest->DATA.METHOD_INFORMATION.BytesNeeded;
        original->DATA.METHOD_INFORMATION.BytesWritten = OidRequest->DATA.METHOD_INFORMATION.BytesWritten;
        break;
    case NdisRequestSetInformation:
        original->DATA.SET_INFORMATION.BytesRead = OidRequest->DATA.SET_INFORMATION.BytesRead;
        original->DATA.SET_INFORMATION.BytesNeeded = OidRequest->DATA.SET_INFORMATION.BytesNeeded;
        break;
    case NdisRequestQueryInformation:
    case NdisRequestQueryStatistics:
    default:
        original->DATA.QUERY_INFORMATION.BytesWritten = OidRequest->DATA.QUERY_INFORMATION.BytesWritten;
        original->DATA.QUERY_INFORMATION.BytesNeeded = OidRequest->DATA.QUERY_INFORMATION.BytesNeeded;
        break;
    }
    *(PNDIS_OID_REQUEST *)&OidRequest->SourceReserved[0] = NULL;
    NdisFreeCloneOidRequest(ctx->FilterHandle, OidRequest);
    NdisFOidRequestComplete(ctx->FilterHandle, original, Status);
}

static VOID HwidNetCancelOidRequest(NDIS_HANDLE FilterModuleContext, PVOID RequestId)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    NdisFCancelOidRequest(ctx->FilterHandle, RequestId);
}

static NDIS_STATUS HwidNetSetModuleOptions(NDIS_HANDLE FilterModuleContext)
{
    UNREFERENCED_PARAMETER(FilterModuleContext);
    return NDIS_STATUS_SUCCESS;
}

static VOID HwidNetDevicePnPEventNotify(NDIS_HANDLE FilterModuleContext, PNET_DEVICE_PNP_EVENT NetDevicePnPEvent)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    NdisFDevicePnPEventNotify(ctx->FilterHandle, NetDevicePnPEvent);
}

static NDIS_STATUS HwidNetNetPnPEvent(NDIS_HANDLE FilterModuleContext, PNET_PNP_EVENT_NOTIFICATION NetPnPEventNotification)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    return NdisFNetPnPEvent(ctx->FilterHandle, NetPnPEventNotification);
}

static VOID HwidNetStatus(NDIS_HANDLE FilterModuleContext, PNDIS_STATUS_INDICATION StatusIndication)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    NdisFIndicateStatus(ctx->FilterHandle, StatusIndication);
}

static VOID HwidNetCancelSend(NDIS_HANDLE FilterModuleContext, PVOID CancelId)
{
    PHWIDNET_CTX ctx = (PHWIDNET_CTX)FilterModuleContext;
    NdisFCancelSendNetBufferLists(ctx->FilterHandle, CancelId);
}

static VOID HwidNetUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    if (g_FilterDriverHandle != NULL) {
        NdisFDeregisterFilterDriver(g_FilterDriverHandle);
        g_FilterDriverHandle = NULL;
    }
}

// ---------------------------------------------------------------------------
// DriverEntry
// ---------------------------------------------------------------------------
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    NDIS_FILTER_DRIVER_CHARACTERISTICS ch;
    NDIS_STRING friendly = NDIS_STRING_CONST("HWID Lab Net Filter");
    NDIS_STRING unique = NDIS_STRING_CONST("{A4D1E7C2-3B58-4F6A-9E0D-1C2B3A4D5E6F}"); /* must equal INF NetCfgInstanceId */
    NDIS_STRING service = NDIS_STRING_CONST("HwidNet");
    NDIS_STATUS status;

    UNREFERENCED_PARAMETER(RegistryPath);
    HwidNetReadSeed();
    HwidNetInitLog(1, 0);

    NdisZeroMemory(&ch, sizeof(ch));
    ch.Header.Type = NDIS_OBJECT_TYPE_FILTER_DRIVER_CHARACTERISTICS;
    ch.Header.Revision = (UCHAR)2; /* NDIS_FILTER_CHARACTERISTICS_REVISION_2 */
    ch.Header.Size = NDIS_SIZEOF_FILTER_DRIVER_CHARACTERISTICS_REVISION_2; /* NDIS 6.30 rev2 contract */
    ch.MajorNdisVersion = 6;
    ch.MinorNdisVersion = 30; /* NDIS 6.30 - pairs with REVISION_2 + REVISION_2 size */
    ch.MajorDriverVersion = 1;
    ch.MinorDriverVersion = 0;
    ch.Flags = 0;
    ch.FriendlyName = friendly;
    ch.UniqueName = unique;
    ch.ServiceName = service;
    ch.SetOptionsHandler = HwidNetSetOptions;
    ch.AttachHandler = HwidNetAttach;
    ch.DetachHandler = HwidNetDetach;
    ch.RestartHandler = HwidNetRestart;
    ch.PauseHandler = HwidNetPause;
    ch.SendNetBufferListsHandler = HwidNetSendNbl;
    ch.SendNetBufferListsCompleteHandler = HwidNetSendNblComplete;
    ch.ReceiveNetBufferListsHandler = HwidNetReceiveNbl;
    ch.ReturnNetBufferListsHandler = HwidNetReturnNbl;
    ch.OidRequestHandler = HwidNetOidRequest;
    ch.OidRequestCompleteHandler = HwidNetOidRequestComplete;
    ch.CancelOidRequestHandler = HwidNetCancelOidRequest;
    ch.SetFilterModuleOptionsHandler = HwidNetSetModuleOptions;
    ch.DevicePnPEventNotifyHandler = HwidNetDevicePnPEventNotify;
    ch.NetPnPEventHandler = HwidNetNetPnPEvent;
    ch.StatusHandler = HwidNetStatus;
    ch.CancelSendNetBufferListsHandler = HwidNetCancelSend;
    DriverObject->DriverUnload = HwidNetUnload;

    status = NdisFRegisterFilterDriver(DriverObject, NULL, &ch, &g_FilterDriverHandle);
    HwidNetInitLog(2, (NTSTATUS)status);
    if (status != NDIS_STATUS_SUCCESS) {
        return STATUS_UNSUCCESSFUL;
    }
    HwidNetInitLog(3, 0);
    return STATUS_SUCCESS;
}
