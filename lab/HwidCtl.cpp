// HwidCtl.cpp - hwid-lab Phase 2 user-mode identifier layer.
//
// Own code, built from scratch for hwid-lab. Runs as SYSTEM in the disposable
// work VM and makes reversible, journaled changes to identifiers reachable
// without a kernel driver or firmware modification:
//
//   registry  HKLM\SOFTWARE\Microsoft\Cryptography\MachineGuid
//             HKLM\SYSTEM\CurrentControlSet\Control\IDConfigDB\Hardware Profiles\*\HwProfileGuid
//             HKLM\SOFTWARE\Microsoft\SQMClient\MachineId               (telemetry id)
//   gpu       display-class PnP device instances (Enum\PCI\* with ClassGUID
//             {4d36e968-...}): DeviceDesc and Mfg -> derived tokens (changes
//             Win32_VideoController Name / AdapterCompatibility).
//             DriverVersion/DriverDate/VideoProcessor/PNPDeviceID stay.
//   volume    NTFS boot-sector serial (8 bytes at offset 0x48) of every fixed
//             NTFS volume (all drive letters: C:, D:, E:, ...), patched through
//             \\.\X: (full 512-byte sector write, flushed); the mounted
//             filesystem shows it after the next reboot.
//   arp       flush the IPv4 neighbor cache and add a static spoofed neighbor
//             entry for the default gateway on the active virtual NIC.
//             Neighbor cache state is volatile: a reboot clears it.
//
// Every change is written to a tab-separated journal before anything is
// modified, so `restore` can put the original values back (and a failed apply
// rolls itself back).  `vmctl reset` discards the whole clone instead.
//
// Commands:
//   apply [--seed TEXT] [--skip-registry] [--skip-volume] [--skip-gpu] [--skip-arp]
//   restore
//   status [--json]
//   selftest
//   version | help
//
// Exit codes: 0 ok, 1 failure, 2 usage error, 3 state conflict.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")

namespace {

using Bytes = std::vector<uint8_t>;
using Uuid16 = std::array<uint8_t, 16>;
using Mac6 = std::array<uint8_t, 6>;
using Hash32 = std::array<uint8_t, 32>;

const wchar_t* const kVersion = L"1.0.0";
const wchar_t* const kProgramDir = L"C:\\ProgramData\\hwidlab";
const wchar_t* const kJournalPath = L"C:\\ProgramData\\hwidlab\\hwidctl-journal.tsv";
const char* const kJournalMagic = "# hwidctl journal v1";

const wchar_t* const kMachineGuidKey = L"SOFTWARE\\Microsoft\\Cryptography";
const wchar_t* const kMachineGuidName = L"MachineGuid";
const wchar_t* const kHwProfilesKey = L"SYSTEM\\CurrentControlSet\\Control\\IDConfigDB\\Hardware Profiles";
const wchar_t* const kHwProfileGuidName = L"HwProfileGuid";
const wchar_t* const kSqmKey = L"SOFTWARE\\Microsoft\\SQMClient";
const wchar_t* const kSqmMachineIdName = L"MachineId";

const size_t kSectorSize = 512;
const size_t kSerialOffset = 0x48;
const size_t kSerialLen = 8;

// Exit code carried by AppError (1 = failure, 2 = usage, 3 = state conflict).
struct AppError : std::runtime_error {
    int exitCode;
    explicit AppError(const std::string& message, int code = 1)
        : std::runtime_error(message), exitCode(code) {}
};

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) return std::string();
    int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                                   static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (need <= 0) throw AppError("WideCharToMultiByte failed", 1);
    std::string out(static_cast<size_t>(need), '\0');
    int got = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                                  static_cast<int>(text.size()), &out[0], need, nullptr, nullptr);
    if (got != need) throw AppError("WideCharToMultiByte size mismatch", 1);
    return out;
}

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) return std::wstring();
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                   static_cast<int>(text.size()), nullptr, 0);
    if (need <= 0) throw AppError("invalid UTF-8 text", 1);
    std::wstring out(static_cast<size_t>(need), L'\0');
    int got = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                  static_cast<int>(text.size()), &out[0], need);
    if (got != need) throw AppError("MultiByteToWideChar size mismatch", 1);
    return out;
}

void WriteAll(HANDLE handle, const std::string& text) {
    size_t off = 0;
    while (off < text.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(text.size() - off, 0x10000));
        DWORD wrote = 0;
        if (!WriteFile(handle, text.data() + off, chunk, &wrote, nullptr) || wrote == 0) break;
        off += wrote;
    }
}

void Print(const std::wstring& line) {
    WriteAll(GetStdHandle(STD_OUTPUT_HANDLE), WideToUtf8(line) + "\n");
}

void PrintErr(const std::wstring& line) {
    WriteAll(GetStdHandle(STD_ERROR_HANDLE), WideToUtf8(line) + "\n");
}

std::wstring Win32Message(DWORD code) {
    wchar_t* buffer = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                 FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wstring msg;
    if (n > 0 && buffer != nullptr) {
        msg.assign(buffer, n);
        while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
            msg.pop_back();
        }
    }
    if (buffer != nullptr) LocalFree(buffer);
    if (msg.empty()) msg = L"error";
    return msg + L" (" + std::to_wstring(code) + L")";
}

std::wstring Win32ErrorText(const std::wstring& what, DWORD code) {
    return what + L": " + Win32Message(code);
}

std::string HexEncode(const Bytes& data) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (uint8_t b : data) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0F]);
    }
    return out;
}

int HexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

Bytes HexDecode(const std::string& text) {
    if (text.size() % 2 != 0) throw AppError("invalid hex string (odd length)", 1);
    Bytes out;
    out.reserve(text.size() / 2);
    for (size_t i = 0; i < text.size(); i += 2) {
        int hi = HexNibble(text[i]);
        int lo = HexNibble(text[i + 1]);
        if (hi < 0 || lo < 0) throw AppError("invalid hex string", 1);
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

Bytes StringToBytes(const std::string& text) { return Bytes(text.begin(), text.end()); }

std::string BytesToString(const Bytes& data) { return std::string(data.begin(), data.end()); }

Bytes WStringToBytes(const std::wstring& text) {
    Bytes out(text.size() * sizeof(wchar_t));
    if (!out.empty()) std::memcpy(out.data(), text.data(), out.size());
    return out;
}

std::wstring BytesToWString(const Bytes& data) {
    if (data.size() % sizeof(wchar_t) != 0) throw AppError("invalid UTF-16 byte buffer", 1);
    std::wstring out(data.size() / sizeof(wchar_t), L'\0');
    if (!out.empty()) std::memcpy(&out[0], data.data(), out.size());
    return out;
}

Bytes RegStringBytes(const std::wstring& text) {
    Bytes out = WStringToBytes(text);
    out.push_back(0);
    out.push_back(0);
    return out;
}

std::wstring RegStringFromBytes(const Bytes& data) {
    size_t chars = data.size() / sizeof(wchar_t);
    std::wstring out(chars, L'\0');
    if (chars > 0) std::memcpy(&out[0], data.data(), chars * sizeof(wchar_t));
    size_t nul = out.find(L'\0');
    if (nul != std::wstring::npos) out.resize(nul);
    return out;
}

std::wstring FormatMac(const Mac6& mac, wchar_t sep = L'-') {
    static const wchar_t* digits = L"0123456789ABCDEF";
    std::wstring out;
    for (size_t i = 0; i < mac.size(); ++i) {
        if (i != 0) out.push_back(sep);
        out.push_back(digits[mac[i] >> 4]);
        out.push_back(digits[mac[i] & 0x0F]);
    }
    return out;
}

Mac6 ParseMac(const std::wstring& text) {
    Mac6 out{};
    if (text.size() != 17) throw AppError("invalid MAC address text", 1);
    for (size_t i = 0; i < 6; ++i) {
        size_t pos = i * 3;
        int hi = HexNibble(static_cast<char>(text[pos]));
        int lo = HexNibble(static_cast<char>(text[pos + 1]));
        if (hi < 0 || lo < 0) throw AppError("invalid MAC address text", 1);
        if (i < 5 && text[pos + 2] != L'-' && text[pos + 2] != L':') {
            throw AppError("invalid MAC address text", 1);
        }
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return out;
}

// Little-endian 64-bit serial bytes -> 16 uppercase hex digits.
std::wstring FormatSerial64(const Bytes& serial) {
    if (serial.size() != kSerialLen) throw AppError("serial must be 8 bytes", 1);
    uint64_t value = 0;
    for (size_t i = 0; i < kSerialLen; ++i) value |= static_cast<uint64_t>(serial[i]) << (8 * i);
    wchar_t buf[32] = {};
    std::swprintf(buf, 32, L"%016llX", static_cast<unsigned long long>(value));
    return std::wstring(buf);
}

uint64_t ParseUint64(const std::wstring& text) {
    if (text.empty()) throw AppError("empty integer field", 1);
    uint64_t value = 0;
    for (wchar_t c : text) {
        if (c < L'0' || c > L'9') throw AppError("non-decimal integer field", 1);
        uint64_t digit = static_cast<uint64_t>(c - L'0');
        if (value > (UINT64_MAX - digit) / 10) throw AppError("integer field overflow", 1);
        value = value * 10 + digit;
    }
    return value;
}

std::string FormatUuid(const Uuid16& input, bool braces, bool upper, bool setV4) {
    Uuid16 b = input;
    if (setV4) {
        b[6] = static_cast<uint8_t>((b[6] & 0x0F) | 0x40);
        b[8] = static_cast<uint8_t>((b[8] & 0x3F) | 0x80);
    }
    const char* digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    std::string out;
    if (braces) out.push_back('{');
    for (size_t i = 0; i < b.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out.push_back('-');
        out.push_back(digits[b[i] >> 4]);
        out.push_back(digits[b[i] & 0x0F]);
    }
    if (braces) out.push_back('}');
    return out;
}

Hash32 Sha256(const std::string& data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    if (st < 0) throw AppError("BCryptOpenAlgorithmProvider(SHA256) failed", 1);
    Hash32 out{};
    st = BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                    static_cast<ULONG>(data.size()), out.data(), static_cast<ULONG>(out.size()));
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st < 0) throw AppError("BCryptHash(SHA256) failed", 1);
    return out;
}

Bytes Derive(const std::string& seed, const std::string& domain, size_t len) {
    if (len > 32) throw AppError("Derive length too large", 1);
    Hash32 h = Sha256("hwidlab/hwidctl/v1/" + domain + ":" + seed);
    return Bytes(h.begin(), h.begin() + static_cast<std::ptrdiff_t>(len));
}

Uuid16 DeriveUuid(const std::string& seed, const std::string& domain) {
    Bytes raw = Derive(seed, domain, 16);
    Uuid16 out{};
    std::copy(raw.begin(), raw.end(), out.begin());
    return out;
}

Mac6 DeriveMac(const std::string& seed) {
    Bytes raw = Derive(seed, "arp-mac", 6);
    Mac6 mac{};
    std::copy(raw.begin(), raw.end(), mac.begin());
    // Locally administered unicast (bit 0 = 0, bit 1 = 1), never the NIC's 52:...
    mac[0] = static_cast<uint8_t>((mac[0] & 0xFC) | 0x02);
    return mac;
}

Bytes DeriveSerial(const std::string& seed, const std::string& drive) {
    Bytes serial = Derive(seed, "volume-serial:" + drive, kSerialLen);
    // Keep the low 32 bits (shown by Win32_LogicalDisk) non-zero.
    bool lowZero = true;
    for (size_t i = 0; i < 4; ++i) {
        if (serial[i] != 0) lowZero = false;
    }
    if (lowZero) serial[0] = 1;
    return serial;
}

std::wstring RandomSeed() {
    Bytes raw(16);
    NTSTATUS st = BCryptGenRandom(nullptr, raw.data(), static_cast<ULONG>(raw.size()),
                                  BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (st < 0) throw AppError("BCryptGenRandom failed", 1);
    return Utf8ToWide(HexEncode(raw));
}

// ---------------------------------------------------------------------------
// Registry helpers (HKLM 64-bit view)
// ---------------------------------------------------------------------------

struct RegValue {
    bool exists = false;
    DWORD type = 0;
    Bytes data;
};

LONG OpenHklm(HKEY* key, const std::wstring& subkey, REGSAM access, bool create = false) {
    if (create) {
        return RegCreateKeyExW(HKEY_LOCAL_MACHINE, subkey.c_str(), 0, nullptr, 0,
                               access | KEY_WOW64_64KEY, nullptr, key, nullptr);
    }
    return RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey.c_str(), 0, access | KEY_WOW64_64KEY, key);
}

RegValue RegQueryValue(const std::wstring& subkey, const std::wstring& name) {
    RegValue out;
    HKEY key = nullptr;
    LONG rc = OpenHklm(&key, subkey, KEY_QUERY_VALUE);
    if (rc == ERROR_FILE_NOT_FOUND) return out;
    if (rc != ERROR_SUCCESS) {
        throw AppError(WideToUtf8(Win32ErrorText(L"open HKLM\\" + subkey, static_cast<DWORD>(rc))));
    }
    DWORD type = 0;
    DWORD size = 0;
    rc = RegQueryValueExW(key, name.c_str(), nullptr, &type, nullptr, &size);
    if (rc == ERROR_FILE_NOT_FOUND) {
        RegCloseKey(key);
        return out;
    }
    if (rc != ERROR_SUCCESS) {
        RegCloseKey(key);
        throw AppError(WideToUtf8(Win32ErrorText(L"query HKLM\\" + subkey + L"\\" + name,
                                                 static_cast<DWORD>(rc))));
    }
    out.exists = true;
    out.type = type;
    out.data.resize(size);
    if (size > 0) {
        rc = RegQueryValueExW(key, name.c_str(), nullptr, &type, out.data.data(), &size);
        if (rc != ERROR_SUCCESS) {
            RegCloseKey(key);
            throw AppError(WideToUtf8(Win32ErrorText(L"read HKLM\\" + subkey + L"\\" + name,
                                                     static_cast<DWORD>(rc))));
        }
        out.data.resize(size);
        out.type = type;
    }
    RegCloseKey(key);
    return out;
}

void RegSetValueData(const std::wstring& subkey, const std::wstring& name, DWORD type,
                     const Bytes& data) {
    HKEY key = nullptr;
    LONG rc = OpenHklm(&key, subkey, KEY_SET_VALUE);
    if (rc != ERROR_SUCCESS) {
        throw AppError(WideToUtf8(Win32ErrorText(L"open HKLM\\" + subkey, static_cast<DWORD>(rc))));
    }
    rc = RegSetValueExW(key, name.c_str(), 0, type, data.empty() ? nullptr : data.data(),
                        static_cast<DWORD>(data.size()));
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) {
        throw AppError(WideToUtf8(Win32ErrorText(L"set HKLM\\" + subkey + L"\\" + name,
                                                 static_cast<DWORD>(rc))));
    }
}

// Returns true when a value was deleted, false when it was already absent.
bool RegDeleteValueIfExists(const std::wstring& subkey, const std::wstring& name) {
    HKEY key = nullptr;
    LONG rc = OpenHklm(&key, subkey, KEY_SET_VALUE);
    if (rc == ERROR_FILE_NOT_FOUND) return false;
    if (rc != ERROR_SUCCESS) {
        throw AppError(WideToUtf8(Win32ErrorText(L"open HKLM\\" + subkey, static_cast<DWORD>(rc))));
    }
    rc = RegDeleteValueW(key, name.c_str());
    RegCloseKey(key);
    if (rc == ERROR_FILE_NOT_FOUND || rc == ERROR_SUCCESS) return rc == ERROR_SUCCESS;
    throw AppError(WideToUtf8(Win32ErrorText(L"delete HKLM\\" + subkey + L"\\" + name,
                                             static_cast<DWORD>(rc))));
}

std::vector<std::wstring> RegEnumSubkeys(const std::wstring& subkey) {
    std::vector<std::wstring> names;
    HKEY key = nullptr;
    LONG rc = OpenHklm(&key, subkey, KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE);
    if (rc == ERROR_FILE_NOT_FOUND) return names;
    if (rc != ERROR_SUCCESS) {
        throw AppError(WideToUtf8(Win32ErrorText(L"open HKLM\\" + subkey, static_cast<DWORD>(rc))));
    }
    for (DWORD index = 0;; ++index) {
        wchar_t buf[256];
        DWORD len = static_cast<DWORD>(std::size(buf));
        rc = RegEnumKeyExW(key, index, buf, &len, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc != ERROR_SUCCESS) {
            RegCloseKey(key);
            throw AppError(WideToUtf8(Win32ErrorText(L"enumerate HKLM\\" + subkey,
                                                     static_cast<DWORD>(rc))));
        }
        names.emplace_back(buf, len);
    }
    RegCloseKey(key);
    return names;
}

// ---------------------------------------------------------------------------
// Volume helpers: NTFS VBR serial at offset 0x48 through \\.\X:
// ---------------------------------------------------------------------------

std::wstring VolumeDevicePath(const std::wstring& drive) { return L"\\\\.\\" + drive; }

void CheckNtfsBootSector(const Bytes& sector, const std::wstring& drive) {
    if (sector.size() != kSectorSize) throw AppError("short volume sector read", 1);
    if (std::memcmp(sector.data() + 3, "NTFS    ", 8) != 0) {
        throw AppError(WideToUtf8(L"volume " + drive +
                                  L" does not present an NTFS boot sector at offset 0 (not patching)"));
    }
}

Bytes ReadVolumeSector(const std::wstring& drive) {
    const std::wstring path = VolumeDevicePath(drive);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        throw AppError(WideToUtf8(Win32ErrorText(L"open " + path, GetLastError())));
    }
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN)) {
        DWORD err = GetLastError();
        CloseHandle(h);
        throw AppError(WideToUtf8(Win32ErrorText(L"seek " + path, err)));
    }
    Bytes sector(kSectorSize, 0);
    DWORD got = 0;
    BOOL ok = ReadFile(h, sector.data(), static_cast<DWORD>(kSectorSize), &got, nullptr);
    DWORD err = GetLastError();
    CloseHandle(h);
    if (!ok || got != kSectorSize) {
        throw AppError(WideToUtf8(Win32ErrorText(L"read boot sector of " + drive, err)));
    }
    return sector;
}

void ApplySectorPatch(Bytes& sector, size_t offset, const Bytes& replacement) {
    if (offset > sector.size() || replacement.size() > sector.size() - offset) {
        throw AppError("volume patch out of range", 1);
    }
    std::copy(replacement.begin(), replacement.end(),
              sector.begin() + static_cast<std::ptrdiff_t>(offset));
}

// Read the first sector, replace [offset, offset+replacement.size()) and write
// the full 512-byte sector back, flush, then read and verify.  Returns the new
// sector.  Works through the unlocked BitLocker view of C: in this VM.
Bytes PatchVolumeBytes(const std::wstring& drive, size_t offset, const Bytes& replacement) {
    if (offset > kSectorSize || replacement.size() > kSectorSize - offset) {
        throw AppError("volume patch out of range", 1);
    }
    const std::wstring path = VolumeDevicePath(drive);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        throw AppError(WideToUtf8(Win32ErrorText(L"open " + path + L" for write", GetLastError())));
    }
    LARGE_INTEGER zero{};
    Bytes sector(kSectorSize, 0);
    DWORD got = 0;
    if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN) ||
        !ReadFile(h, sector.data(), static_cast<DWORD>(kSectorSize), &got, nullptr) ||
        got != kSectorSize) {
        DWORD err = GetLastError();
        CloseHandle(h);
        throw AppError(WideToUtf8(Win32ErrorText(L"read boot sector of " + drive, err)));
    }
    if (std::memcmp(sector.data() + 3, "NTFS    ", 8) != 0) {
        CloseHandle(h);
        CheckNtfsBootSector(sector, drive);
    }
    ApplySectorPatch(sector, offset, replacement);
    DWORD wrote = 0;
    if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN) ||
        !WriteFile(h, sector.data(), static_cast<DWORD>(kSectorSize), &wrote, nullptr) ||
        wrote != kSectorSize) {
        DWORD err = GetLastError();
        CloseHandle(h);
        throw AppError(WideToUtf8(Win32ErrorText(L"write boot sector of " + drive, err)));
    }
    if (!FlushFileBuffers(h)) {
        DWORD err = GetLastError();
        CloseHandle(h);
        throw AppError(WideToUtf8(Win32ErrorText(L"flush boot sector of " + drive, err)));
    }
    Bytes check(kSectorSize, 0);
    DWORD got2 = 0;
    if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN) ||
        !ReadFile(h, check.data(), static_cast<DWORD>(kSectorSize), &got2, nullptr) ||
        got2 != kSectorSize) {
        DWORD err = GetLastError();
        CloseHandle(h);
        throw AppError(WideToUtf8(Win32ErrorText(L"verify boot sector of " + drive, err)));
    }
    CloseHandle(h);
    if (check != sector) throw AppError("volume boot sector read-back did not match write", 1);
    return sector;
}

void PatchVolumeSerial(const std::wstring& drive, const Bytes& serial) {
    if (serial.size() != kSerialLen) throw AppError("serial must be 8 bytes", 1);
    Bytes sector = PatchVolumeBytes(drive, kSerialOffset, serial);
    CheckNtfsBootSector(sector, drive);
}

// ---------------------------------------------------------------------------
// Network helpers: default route + IPv4 neighbor table
// ---------------------------------------------------------------------------

uint32_t IpToNetwork(const std::wstring& ip) {
    in_addr addr{};
    if (InetPtonW(AF_INET, ip.c_str(), &addr) != 1) throw AppError("invalid IPv4 address", 1);
    return addr.S_un.S_addr;
}

std::wstring NetworkToIp(uint32_t networkOrder) {
    in_addr addr{};
    addr.S_un.S_addr = networkOrder;
    wchar_t buf[64] = {};
    if (InetNtopW(AF_INET, &addr, buf, std::size(buf)) == nullptr) {
        throw AppError("InetNtopW failed", 1);
    }
    return std::wstring(buf);
}

struct RouteInfo {
    bool found = false;
    uint32_t ifIndex = 0;
    std::wstring gateway;
    ULONG metric = 0;
};

RouteInfo FindDefaultRoute() {
    RouteInfo best;
    PMIB_IPFORWARD_TABLE2 table = nullptr;
    DWORD rc = GetIpForwardTable2(AF_INET, &table);
    if (rc != NO_ERROR) {
        throw AppError(WideToUtf8(Win32ErrorText(L"GetIpForwardTable2", rc)));
    }
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const MIB_IPFORWARD_ROW2& row = table->Table[i];
        if (row.DestinationPrefix.Prefix.si_family != AF_INET) continue;
        if (row.NextHop.si_family != AF_INET) continue;
        if (row.DestinationPrefix.PrefixLength != 0) continue;
        if (row.InterfaceIndex == 0) continue;
        if (row.NextHop.Ipv4.sin_addr.S_un.S_addr == 0) continue;
        if (!best.found || row.Metric < best.metric) {
            best.found = true;
            best.ifIndex = static_cast<uint32_t>(row.InterfaceIndex);
            best.gateway = NetworkToIp(row.NextHop.Ipv4.sin_addr.S_un.S_addr);
            best.metric = row.Metric;
        }
    }
    if (table != nullptr) FreeMibTable(table);
    return best;
}

struct NeighborInfo {
    bool found = false;
    NL_NEIGHBOR_STATE state = NlnsUnreachable;
    Mac6 mac{};
};

NeighborInfo QueryNeighbor(uint32_t ifIndex, const std::wstring& ip) {
    NeighborInfo out;
    const uint32_t target = IpToNetwork(ip);
    PMIB_IPNET_TABLE2 table = nullptr;
    DWORD rc = GetIpNetTable2(AF_INET, &table);
    if (rc != NO_ERROR) throw AppError(WideToUtf8(Win32ErrorText(L"GetIpNetTable2", rc)));
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const MIB_IPNET_ROW2& row = table->Table[i];
        if (row.Address.si_family != AF_INET) continue;
        if (static_cast<uint32_t>(row.InterfaceIndex) != ifIndex) continue;
        if (row.Address.Ipv4.sin_addr.S_un.S_addr != target) continue;
        if (row.PhysicalAddressLength != 6) continue;
        out.found = true;
        out.state = row.State;
        std::memcpy(out.mac.data(), row.PhysicalAddress, 6);
        break;
    }
    if (table != nullptr) FreeMibTable(table);
    return out;
}

std::wstring NeighborStateName(NL_NEIGHBOR_STATE state) {
    switch (state) {
        case NlnsUnreachable: return L"Unreachable";
        case NlnsIncomplete: return L"Incomplete";
        case NlnsProbe: return L"Probe";
        case NlnsDelay: return L"Delay";
        case NlnsStale: return L"Stale";
        case NlnsReachable: return L"Reachable";
        case NlnsPermanent: return L"Permanent";
        default: return L"Unknown(" + std::to_wstring(static_cast<int>(state)) + L")";
    }
}

MIB_IPNET_ROW2 MakeNeighborRow(uint32_t ifIndex, const std::wstring& ip, const Mac6& mac) {
    MIB_IPNET_ROW2 row{};
    row.Address.si_family = AF_INET;
    row.Address.Ipv4.sin_family = AF_INET;
    row.Address.Ipv4.sin_addr.S_un.S_addr = IpToNetwork(ip);
    row.InterfaceIndex = static_cast<NET_IFINDEX>(ifIndex);
    row.PhysicalAddressLength = 6;
    std::memcpy(row.PhysicalAddress, mac.data(), 6);
    row.State = NlnsPermanent;
    return row;
}

void AddStaticGatewayNeighbor(uint32_t ifIndex, const std::wstring& gateway, const Mac6& mac) {
    DWORD rc = FlushIpNetTable2(AF_INET, static_cast<NET_IFINDEX>(ifIndex));
    if (rc != NO_ERROR) {
        throw AppError(WideToUtf8(Win32ErrorText(L"FlushIpNetTable2", rc)));
    }
    MIB_IPNET_ROW2 row = MakeNeighborRow(ifIndex, gateway, mac);
    rc = CreateIpNetEntry2(&row);
    if (rc != NO_ERROR) {
        throw AppError(WideToUtf8(Win32ErrorText(L"CreateIpNetEntry2", rc)));
    }
}

// Remove the static spoofed entry (if any), flush the interface cache, then
// trigger ARP resolution of the real gateway so a dynamic entry comes back.
void RemoveStaticGatewayNeighbor(uint32_t ifIndex, const std::wstring& gateway, const Mac6& mac,
                                 std::wstring* note) {
    MIB_IPNET_ROW2 row = MakeNeighborRow(ifIndex, gateway, mac);
    DWORD del = DeleteIpNetEntry2(&row);
    if (del != NO_ERROR && del != ERROR_NOT_FOUND && del != ERROR_FILE_NOT_FOUND) {
        if (note != nullptr) {
            *note += L" DeleteIpNetEntry2=" + Win32Message(del) + L";";
        }
    }
    DWORD rc = FlushIpNetTable2(AF_INET, static_cast<NET_IFINDEX>(ifIndex));
    if (rc != NO_ERROR) {
        throw AppError(WideToUtf8(Win32ErrorText(L"FlushIpNetTable2", rc)));
    }
    ULONG macBuf[2] = {0, 0};
    ULONG len = 6;
    DWORD arp = SendARP(static_cast<ULONG>(IpToNetwork(gateway)), 0, macBuf, &len);
    if (note != nullptr) {
        if (arp == NO_ERROR && len == 6) {
            const uint8_t* bytes = reinterpret_cast<const uint8_t*>(macBuf);
            Mac6 resolved{};
            std::memcpy(resolved.data(), bytes, 6);
            *note += L" gateway ARP re-resolved to " + FormatMac(resolved) + L";";
        } else {
            *note += L" SendARP=" + Win32Message(arp) + L" (entry will re-resolve on traffic);";
        }
    }
}

// ---------------------------------------------------------------------------
// Journal (tab-separated, hex-encoded original data)
// ---------------------------------------------------------------------------

enum class RecKind { Reg, Volume, Arp };

struct JournalRec {
    RecKind kind = RecKind::Reg;
    std::wstring a;  // reg: subkey       volume: drive   arp: ifIndex
    std::wstring b;  // reg: value name   volume: offset  arp: gateway IP
    std::wstring c;  // reg: type|ABSENT  volume: length  arp: spoof MAC
    Bytes data;      // reg: old bytes    volume: old bytes
};

struct JournalFile {
    std::wstring seed;
    std::vector<JournalRec> recs;
};

std::string CheckedField(const std::wstring& text) {
    if (text.find_first_of(L"\t\r\n") != std::wstring::npos) {
        throw AppError("journal field contains a tab or newline", 1);
    }
    return WideToUtf8(text);
}

std::string JournalEncode(const std::wstring& seed, const std::vector<JournalRec>& recs) {
    std::string out = std::string(kJournalMagic) + "\n";
    out += "# seed " + HexEncode(StringToBytes(WideToUtf8(seed))) + "\n";
    for (const JournalRec& rec : recs) {
        const char* kind = "reg";
        if (rec.kind == RecKind::Volume) kind = "volume";
        if (rec.kind == RecKind::Arp) kind = "arp";
        out += kind;
        out += "\t" + CheckedField(rec.a);
        out += "\t" + CheckedField(rec.b);
        out += "\t" + CheckedField(rec.c);
        out += "\t" + HexEncode(rec.data) + "\n";
    }
    return out;
}

std::vector<std::string> SplitTabs(const std::string& line) {
    std::vector<std::string> fields;
    size_t start = 0;
    for (;;) {
        size_t pos = line.find('\t', start);
        if (pos == std::string::npos) {
            fields.push_back(line.substr(start));
            break;
        }
        fields.push_back(line.substr(start, pos - start));
        start = pos + 1;
    }
    return fields;
}

JournalFile JournalDecode(const std::string& text) {
    JournalFile out;
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t pos = text.find('\n', start);
        std::string line = (pos == std::string::npos) ? text.substr(start) : text.substr(start, pos - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        if (pos == std::string::npos) break;
        start = pos + 1;
    }
    if (lines.empty() || lines[0] != kJournalMagic) throw AppError("journal magic header missing", 1);
    for (size_t i = 1; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        if (line.empty()) continue;
        if (line[0] == '#') {
            const std::string prefix = "# seed ";
            if (line.compare(0, prefix.size(), prefix) == 0) {
                try {
                    out.seed = Utf8ToWide(BytesToString(HexDecode(line.substr(prefix.size()))));
                } catch (const std::exception&) {
                    throw AppError("journal has an invalid seed header", 1);
                }
            }
            continue;
        }
        std::vector<std::string> f = SplitTabs(line);
        if (f.size() != 5) throw AppError("journal record does not have 5 fields", 1);
        JournalRec rec;
        if (f[0] == "reg") {
            rec.kind = RecKind::Reg;
        } else if (f[0] == "volume") {
            rec.kind = RecKind::Volume;
        } else if (f[0] == "arp") {
            rec.kind = RecKind::Arp;
        } else {
            throw AppError("journal record has an unknown kind", 1);
        }
        try {
            rec.a = Utf8ToWide(f[1]);
            rec.b = Utf8ToWide(f[2]);
            rec.c = Utf8ToWide(f[3]);
            rec.data = HexDecode(f[4]);
        } catch (const AppError&) {
            throw;
        } catch (const std::exception&) {
            throw AppError("journal record has invalid text", 1);
        }
        out.recs.push_back(std::move(rec));
    }
    return out;
}

bool FileExists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::string ReadTextFile(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        throw AppError(WideToUtf8(Win32ErrorText(L"open " + path, GetLastError())));
    }
    std::string out;
    char buf[4096];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &got, nullptr)) {
            DWORD err = GetLastError();
            CloseHandle(h);
            throw AppError(WideToUtf8(Win32ErrorText(L"read " + path, err)));
        }
        if (got == 0) break;
        out.append(buf, got);
    }
    CloseHandle(h);
    return out;
}

void WriteTextFileFlushed(const std::wstring& path, const std::string& text) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        throw AppError(WideToUtf8(Win32ErrorText(L"create " + path, GetLastError())));
    }
    DWORD wrote = 0;
    BOOL ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &wrote, nullptr);
    DWORD err = GetLastError();
    if (!ok || wrote != text.size()) {
        CloseHandle(h);
        throw AppError(WideToUtf8(Win32ErrorText(L"write " + path, err)));
    }
    if (!FlushFileBuffers(h)) {
        err = GetLastError();
        CloseHandle(h);
        throw AppError(WideToUtf8(Win32ErrorText(L"flush " + path, err)));
    }
    CloseHandle(h);
}

void WriteJournal(const std::wstring& seed, const std::vector<JournalRec>& recs) {
    if (!CreateDirectoryW(kProgramDir, nullptr)) {
        DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) {
            throw AppError(WideToUtf8(Win32ErrorText(L"create directory " + std::wstring(kProgramDir), err)));
        }
    }
    const std::wstring tmp = std::wstring(kJournalPath) + L".tmp";
    WriteTextFileFlushed(tmp, JournalEncode(seed, recs));
    if (!MoveFileExW(tmp.c_str(), kJournalPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        DeleteFileW(tmp.c_str());
        throw AppError(WideToUtf8(Win32ErrorText(L"install journal", err)));
    }
}

JournalFile ReadJournal() {
    JournalFile j = JournalDecode(ReadTextFile(kJournalPath));
    return j;
}

void RemoveJournal() {
    if (!DeleteFileW(kJournalPath)) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND) {
            throw AppError(WideToUtf8(Win32ErrorText(L"remove journal", err)));
        }
    }
}

// ---------------------------------------------------------------------------
// Plan: read current state, derive replacements, change nothing yet
// ---------------------------------------------------------------------------

struct RegChange {
    std::wstring subkey;
    std::wstring name;
    RegValue old;
    Bytes newData;
};

struct VolumeChange {
    bool enabled = false;
    std::wstring drive = L"C:";
    Bytes oldSector;
    Bytes oldSerial;
    Bytes newSerial;
};

// Fixed NTFS volumes by drive letter (C:, D:, E:, ...), sorted.
std::vector<std::wstring> EnumerateFixedNtfsDrives() {
    std::vector<std::wstring> out;
    wchar_t buf[512] = {};
    DWORD n = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(buf) - 1), buf);
    if (n == 0 || n >= std::size(buf)) return out;
    for (const wchar_t* p = buf; *p != 0; p += std::wcslen(p) + 1) {
        const std::wstring root(p);
        if (root.size() < 2) continue;
        if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED) continue;
        wchar_t fsName[32] = {};
        if (!GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fsName,
                                   static_cast<DWORD>(std::size(fsName)))) {
            continue;
        }
        if (_wcsicmp(fsName, L"NTFS") != 0) continue;
        out.push_back(root.substr(0, 2));
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

struct ArpChange {
    bool enabled = false;
    uint32_t ifIndex = 0;
    std::wstring gateway;
    bool oldFound = false;
    NL_NEIGHBOR_STATE oldState = NlnsUnreachable;
    Mac6 oldMac{};
    Mac6 newMac{};
};

const std::wstring kEnumPciKey = L"SYSTEM\\CurrentControlSet\\Enum\\PCI";
const std::wstring kDisplayClassGuid = L"{4d36e968-e325-11ce-bfc1-08002be10318}";

std::string CrockfordToken(const std::string& seed, const std::string& domain) {
    static const char kAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    Bytes raw = Derive(seed, domain, 12);
    std::string out;
    out.reserve(raw.size());
    for (uint8_t b : raw) out.push_back(kAlphabet[b & 31]);
    return out;
}

struct Plan {
    std::vector<RegChange> regs;
    std::vector<VolumeChange> volumes;
    ArpChange arp;
};

struct ApplyOptions {
    bool skipRegistry = false;
    bool skipVolume = false;
    bool skipGpu = false;
    bool skipArp = false;
    std::wstring seed;
    bool seedGiven = false;
};

void AddRegPlan(Plan& plan, const std::wstring& subkey, const std::wstring& name,
                const std::string& newText) {
    RegValue old = RegQueryValue(subkey, name);
    if (old.exists && old.type != REG_SZ) {
        throw AppError(WideToUtf8(L"unexpected value type " + std::to_wstring(old.type) +
                                  L" at HKLM\\" + subkey + L"\\" + name));
    }
    RegChange change;
    change.subkey = subkey;
    change.name = name;
    change.old = std::move(old);
    change.newData = RegStringBytes(Utf8ToWide(newText));
    plan.regs.push_back(std::move(change));
}

Plan BuildPlan(const ApplyOptions& options, const std::wstring& seed) {
    Plan plan;
    const std::string seedUtf8 = WideToUtf8(seed);

    if (!options.skipRegistry) {
        AddRegPlan(plan, kMachineGuidKey, kMachineGuidName,
                   FormatUuid(DeriveUuid(seedUtf8, "machine-guid"), false, false, true));
        bool anyProfile = false;
        for (const std::wstring& sub : RegEnumSubkeys(kHwProfilesKey)) {
            const std::wstring full = std::wstring(kHwProfilesKey) + L"\\" + sub;
            RegValue probe = RegQueryValue(full, kHwProfileGuidName);
            if (!probe.exists) continue;
            AddRegPlan(plan, full, kHwProfileGuidName,
                       FormatUuid(DeriveUuid(seedUtf8, "hwprofile:" + WideToUtf8(sub)), true, false, true));
            anyProfile = true;
        }
        if (!anyProfile) {
            throw AppError("no HwProfileGuid value found under HKLM\\" +
                           WideToUtf8(kHwProfilesKey) + " (registry layer cannot be planned)");
        }
        RegValue sqm = RegQueryValue(kSqmKey, kSqmMachineIdName);
        if (sqm.exists) {
            AddRegPlan(plan, kSqmKey, kSqmMachineIdName,
                       FormatUuid(DeriveUuid(seedUtf8, "telemetry-machine-id"), true, true, true));
        }
    }

    if (!options.skipGpu) {
        for (const std::wstring& dev : RegEnumSubkeys(kEnumPciKey)) {
            const std::wstring devKey = kEnumPciKey + L"\\" + dev;
            for (const std::wstring& inst : RegEnumSubkeys(devKey)) {
                const std::wstring instKey = devKey + L"\\" + inst;
                RegValue cls = RegQueryValue(instKey, L"ClassGUID");
                if (!cls.exists || cls.type != REG_SZ) continue;
                if (_wcsicmp(RegStringFromBytes(cls.data).c_str(), kDisplayClassGuid.c_str()) != 0) continue;
                RegValue desc = RegQueryValue(instKey, L"DeviceDesc");
                if (desc.exists && desc.type == REG_SZ) {
                    const std::string orig = WideToUtf8(RegStringFromBytes(desc.data));
                    AddRegPlan(plan, instKey, L"DeviceDesc", CrockfordToken(seedUtf8, "gpu-desc:" + orig));
                }
                RegValue mfg = RegQueryValue(instKey, L"Mfg");
                if (mfg.exists && mfg.type == REG_SZ) {
                    const std::string orig = WideToUtf8(RegStringFromBytes(mfg.data));
                    AddRegPlan(plan, instKey, L"Mfg", CrockfordToken(seedUtf8, "gpu-mfg:" + orig));
                }
            }
        }
    }

    if (!options.skipVolume) {
        for (const std::wstring& drive : EnumerateFixedNtfsDrives()) {
            VolumeChange vc;
            vc.enabled = true;
            vc.drive = drive;
            vc.oldSector = ReadVolumeSector(drive);
            CheckNtfsBootSector(vc.oldSector, drive);
            vc.oldSerial.assign(vc.oldSector.begin() + static_cast<std::ptrdiff_t>(kSerialOffset),
                                vc.oldSector.begin() +
                                    static_cast<std::ptrdiff_t>(kSerialOffset + kSerialLen));
            vc.newSerial = DeriveSerial(seedUtf8, WideToUtf8(drive));
            if (vc.newSerial == vc.oldSerial) {
                vc.newSerial[0] = static_cast<uint8_t>(vc.newSerial[0] ^ 0x5A);
                if (vc.newSerial[0] == 0) vc.newSerial[0] = 1;
            }
            plan.volumes.push_back(std::move(vc));
        }
        if (plan.volumes.empty()) {
            throw AppError("no fixed NTFS volumes found (volume layer cannot be planned)", 1);
        }
    }

    if (!options.skipArp) {
        RouteInfo route = FindDefaultRoute();
        if (!route.found) throw AppError("no IPv4 default route found (ARP layer cannot be planned)");
        plan.arp.enabled = true;
        plan.arp.ifIndex = route.ifIndex;
        plan.arp.gateway = route.gateway;
        NeighborInfo current = QueryNeighbor(route.ifIndex, route.gateway);
        plan.arp.oldFound = current.found;
        if (current.found) {
            plan.arp.oldState = current.state;
            plan.arp.oldMac = current.mac;
        }
        plan.arp.newMac = DeriveMac(seedUtf8);
    }
    return plan;
}

std::vector<JournalRec> PlanToRecords(const Plan& plan) {
    std::vector<JournalRec> recs;
    for (const RegChange& change : plan.regs) {
        JournalRec rec;
        rec.kind = RecKind::Reg;
        rec.a = change.subkey;
        rec.b = change.name;
        rec.c = change.old.exists ? std::to_wstring(change.old.type) : L"ABSENT";
        rec.data = change.old.data;
        recs.push_back(std::move(rec));
    }
    for (const VolumeChange& volume : plan.volumes) {
        if (!volume.enabled) continue;
        JournalRec rec;
        rec.kind = RecKind::Volume;
        rec.a = volume.drive;
        rec.b = std::to_wstring(kSerialOffset);
        rec.c = std::to_wstring(kSerialLen);
        rec.data = volume.oldSerial;
        recs.push_back(std::move(rec));
    }
    if (plan.arp.enabled) {
        JournalRec rec;
        rec.kind = RecKind::Arp;
        rec.a = std::to_wstring(plan.arp.ifIndex);
        rec.b = plan.arp.gateway;
        rec.c = FormatMac(plan.arp.newMac);
        recs.push_back(std::move(rec));
    }
    return recs;
}

// Undo journal records in reverse order.  Returns false (with details in
// errors) if any record could not be restored; the caller keeps the journal.
bool RestoreRecords(const std::vector<JournalRec>& recs, std::wstring& errors) {
    bool allOk = true;
    for (auto it = recs.rbegin(); it != recs.rend(); ++it) {
        const JournalRec& rec = *it;
        try {
            if (rec.kind == RecKind::Reg) {
                if (rec.c == L"ABSENT") {
                    bool deleted = RegDeleteValueIfExists(rec.a, rec.b);
                    Print(L"restore registry: HKLM\\" + rec.a + L"\\" + rec.b +
                          (deleted ? L" deleted (value was absent before apply)"
                                   : L" already absent (was absent before apply)"));
                } else {
                    uint64_t typeValue = ParseUint64(rec.c);
                    if (typeValue > 0xFFFFFFFFULL) throw AppError("registry type out of range", 1);
                    RegSetValueData(rec.a, rec.b, static_cast<DWORD>(typeValue), rec.data);
                    std::wstring shown = (static_cast<DWORD>(typeValue) == REG_SZ ||
                                          static_cast<DWORD>(typeValue) == REG_EXPAND_SZ)
                                             ? RegStringFromBytes(rec.data)
                                             : L"<" + std::to_wstring(rec.data.size()) + L" bytes>";
                    Print(L"restore registry: HKLM\\" + rec.a + L"\\" + rec.b + L" = " + shown);
                }
            } else if (rec.kind == RecKind::Volume) {
                uint64_t offset = ParseUint64(rec.b);
                uint64_t length = ParseUint64(rec.c);
                if (offset > kSectorSize || length != rec.data.size() || offset + length > kSectorSize) {
                    throw AppError("volume journal record is out of range", 1);
                }
                PatchVolumeBytes(rec.a, static_cast<size_t>(offset), rec.data);
                std::wstring detail;
                if (offset == kSerialOffset && rec.data.size() == kSerialLen) {
                    detail = L" VBR serial 0x" + FormatSerial64(rec.data) + L" (mounted view updates on reboot)";
                }
                Print(L"restore volume: " + rec.a + detail);
            } else {
                uint64_t ifIndex = ParseUint64(rec.a);
                if (ifIndex > 0xFFFFFFFFULL) throw AppError("interface index out of range", 1);
                Mac6 mac = ParseMac(rec.c);
                std::wstring note;
                RemoveStaticGatewayNeighbor(static_cast<uint32_t>(ifIndex), rec.b, mac, &note);
                Print(L"restore arp: " + rec.b + L" ifIndex " + rec.a +
                      L" static entry removed, cache flushed;" + note);
            }
        } catch (const std::exception& exc) {
            allOk = false;
            std::wstring message = Utf8ToWide(exc.what());
            errors += L"\n  " + message;
            PrintErr(L"restore step failed: " + message);
        }
    }
    return allOk;
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

std::wstring DisplayRegValue(const RegValue& value) {
    if (!value.exists) return L"<absent>";
    if (value.type == REG_SZ || value.type == REG_EXPAND_SZ) return RegStringFromBytes(value.data);
    return L"<" + std::to_wstring(value.type) + L", " + std::to_wstring(value.data.size()) + L" bytes>";
}

int CmdApply(const ApplyOptions& options) {
    if (FileExists(kJournalPath)) {
        throw AppError("journal already exists at " + WideToUtf8(kJournalPath) +
                           ": run `HwidCtl.exe restore` first, or rebuild the work VM with vmctl reset",
                       3);
    }
    if (options.skipRegistry && options.skipVolume && options.skipGpu && options.skipArp) {
        throw AppError("all layers skipped (--skip-registry --skip-volume --skip-gpu --skip-arp); nothing to do", 2);
    }
    const std::wstring seed = options.seedGiven ? options.seed : RandomSeed();
    Plan plan = BuildPlan(options, seed);
    std::vector<JournalRec> recs = PlanToRecords(plan);
    if (recs.empty()) throw AppError("nothing to change (no registry values, volume or ARP target)", 1);
    WriteJournal(seed, recs);

    // Optional failure injection for exercising the journal rollback path:
    // set HWIDCTL_FAIL_AFTER=N to throw after the Nth applied step.
    int failAfter = 0;
    {
        wchar_t envBuf[32] = {};
        DWORD n = GetEnvironmentVariableW(L"HWIDCTL_FAIL_AFTER", envBuf,
                                          static_cast<DWORD>(std::size(envBuf)));
        if (n > 0 && n < std::size(envBuf)) {
            try {
                failAfter = static_cast<int>(ParseUint64(envBuf));
            } catch (const std::exception&) {
                RemoveJournal();
                throw AppError("invalid HWIDCTL_FAIL_AFTER value", 2);
            }
        }
    }
    int appliedSteps = 0;
    auto tick = [&]() {
        ++appliedSteps;
        if (failAfter > 0 && appliedSteps == failAfter) {
            throw AppError("injected failure after step " + std::to_string(appliedSteps) +
                               " (HWIDCTL_FAIL_AFTER)",
                           1);
        }
    };

    bool failed = false;
    std::wstring failure;
    try {
        for (const RegChange& change : plan.regs) {
            RegSetValueData(change.subkey, change.name, REG_SZ, change.newData);
            Print(L"registry: HKLM\\" + change.subkey + L"\\" + change.name + L": " +
                  DisplayRegValue(change.old) + L" -> " + RegStringFromBytes(change.newData));
            tick();
        }
        for (const VolumeChange& volume : plan.volumes) {
            if (!volume.enabled) continue;
            PatchVolumeSerial(volume.drive, volume.newSerial);
            Print(L"volume: " + volume.drive + L" VBR serial 0x" + FormatSerial64(volume.oldSerial) +
                  L" -> 0x" + FormatSerial64(volume.newSerial) + L" (takes effect after reboot)");
            tick();
        }
        if (plan.arp.enabled) {
            AddStaticGatewayNeighbor(plan.arp.ifIndex, plan.arp.gateway, plan.arp.newMac);
            NeighborInfo check = QueryNeighbor(plan.arp.ifIndex, plan.arp.gateway);
            if (!check.found || check.state != NlnsPermanent || check.mac != plan.arp.newMac) {
                throw AppError("neighbor table verification failed after CreateIpNetEntry2", 1);
            }
            std::wstring oldText = plan.arp.oldFound
                                       ? FormatMac(plan.arp.oldMac) + L" " + NeighborStateName(plan.arp.oldState)
                                       : L"<no entry>";
            Print(L"arp: " + plan.arp.gateway + L" ifIndex " + std::to_wstring(plan.arp.ifIndex) + L": " +
                  oldText + L" -> " + FormatMac(plan.arp.newMac) + L" Permanent (per-boot; reboot clears it)");
            tick();
        }
    } catch (const std::exception& exc) {
        failed = true;
        failure = Utf8ToWide(exc.what());
    }
    if (failed) {
        PrintErr(L"apply failed: " + failure);
        PrintErr(L"rolling back from journal ...");
        std::wstring errors;
        bool rolledBack = RestoreRecords(recs, errors);
        if (rolledBack) {
            RemoveJournal();
            PrintErr(L"rollback complete; journal removed");
        } else {
            PrintErr(L"rollback incomplete; journal kept at " + std::wstring(kJournalPath) + L":" + errors);
        }
        throw AppError("apply failed", 1);
    }
    Print(L"journal: " + std::wstring(kJournalPath) + L" (" + std::to_wstring(recs.size()) + L" record(s))");
    Print(L"seed: " + seed);
    if (options.skipRegistry) Print(L"skipped: registry");
    if (options.skipVolume) Print(L"skipped: volume");
    if (options.skipGpu) Print(L"skipped: gpu");
    if (options.skipArp) Print(L"skipped: arp");
    Print(L"apply ok");
    return 0;
}

int CmdRestore() {
    if (!FileExists(kJournalPath)) {
        Print(L"restore: no journal at " + std::wstring(kJournalPath) + L"; nothing to undo");
        return 0;
    }
    JournalFile journal = ReadJournal();
    std::wstring errors;
    if (!RestoreRecords(journal.recs, errors)) {
        throw AppError("restore incomplete; journal kept at " + WideToUtf8(kJournalPath) + ":" +
                       WideToUtf8(errors));
    }
    RemoveJournal();
    Print(L"restore ok: " + std::to_wstring(journal.recs.size()) + L" record(s) undone; journal removed");
    return 0;
}

// ---------------------------------------------------------------------------
// status (read-only)
// ---------------------------------------------------------------------------

std::string JsonQuote(const std::wstring& text) {
    const std::string s = WideToUtf8(text);
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out += buf;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out += "\"";
    return out;
}

std::wstring Win32VolumeSerial(wchar_t letter) {
    const wchar_t root[4] = {letter, L':', L'\\', L'\0'};
    DWORD serial = 0;
    if (!GetVolumeInformationW(root, nullptr, 0, &serial, nullptr, nullptr, nullptr, 0)) {
        throw AppError(WideToUtf8(Win32ErrorText(L"GetVolumeInformationW", GetLastError())));
    }
    wchar_t buf[16] = {};
    std::swprintf(buf, 16, L"%08X", static_cast<unsigned>(serial));
    return std::wstring(buf);
}

struct StatusSnapshot {
    bool journalExists = false;
    bool journalParsed = false;
    size_t journalRecords = 0;
    std::wstring journalSeed;
    std::wstring journalError;

    std::wstring registryError;
    std::wstring machineGuid;
    std::vector<std::pair<std::wstring, std::wstring>> hwProfiles;
    std::wstring telemetryId;

    std::wstring volumeError;
    std::wstring vbrSerial;
    std::wstring vbrLow;
    std::wstring win32Serial;

    std::wstring netError;
    bool routeFound = false;
    uint32_t ifIndex = 0;
    std::wstring gateway;
    bool neighborFound = false;
    std::wstring neighborMac;
    std::wstring neighborState;

    std::wstring registryErrorDetail;
    std::wstring volumeErrorDetail;
    std::wstring netErrorDetail;
    std::wstring journalErrorDetail;
};

std::wstring RegValueTextOrAbsent(const RegValue& v) {
    if (!v.exists) return L"<absent>";
    if (v.type == REG_SZ || v.type == REG_EXPAND_SZ) return RegStringFromBytes(v.data);
    return L"<type " + std::to_wstring(v.type) + L", " + std::to_wstring(v.data.size()) + L" bytes>";
}

StatusSnapshot CollectStatus() {
    StatusSnapshot s;
    s.journalExists = FileExists(kJournalPath);
    if (s.journalExists) {
        try {
            JournalFile j = ReadJournal();
            s.journalParsed = true;
            s.journalRecords = j.recs.size();
            s.journalSeed = j.seed;
        } catch (const std::exception& exc) {
            s.journalErrorDetail = Utf8ToWide(exc.what());
        }
    }
    try {
        s.machineGuid = RegValueTextOrAbsent(RegQueryValue(kMachineGuidKey, kMachineGuidName));
        for (const std::wstring& sub : RegEnumSubkeys(kHwProfilesKey)) {
            RegValue v = RegQueryValue(std::wstring(kHwProfilesKey) + L"\\" + sub, kHwProfileGuidName);
            if (v.exists) s.hwProfiles.emplace_back(sub, RegValueTextOrAbsent(v));
        }
        s.telemetryId = RegValueTextOrAbsent(RegQueryValue(kSqmKey, kSqmMachineIdName));
    } catch (const std::exception& exc) {
        s.registryErrorDetail = Utf8ToWide(exc.what());
    }
    try {
        Bytes sector = ReadVolumeSector(L"C:");
        CheckNtfsBootSector(sector, L"C:");
        Bytes serial(sector.begin() + static_cast<std::ptrdiff_t>(kSerialOffset),
                     sector.begin() + static_cast<std::ptrdiff_t>(kSerialOffset + kSerialLen));
        s.vbrSerial = FormatSerial64(serial);
        s.vbrLow = s.vbrSerial.substr(8, 8);
        s.win32Serial = Win32VolumeSerial(L'C');
    } catch (const std::exception& exc) {
        s.volumeErrorDetail = Utf8ToWide(exc.what());
    }
    try {
        RouteInfo route = FindDefaultRoute();
        s.routeFound = route.found;
        if (route.found) {
            s.ifIndex = route.ifIndex;
            s.gateway = route.gateway;
            NeighborInfo n = QueryNeighbor(route.ifIndex, route.gateway);
            s.neighborFound = n.found;
            if (n.found) {
                s.neighborMac = FormatMac(n.mac);
                s.neighborState = NeighborStateName(n.state);
            }
        }
    } catch (const std::exception& exc) {
        s.netErrorDetail = Utf8ToWide(exc.what());
    }
    return s;
}

int CmdStatus(bool asJson) {
    StatusSnapshot s = CollectStatus();
    if (asJson) {
        std::string out = "{\n";
        out += "  \"journal\": {\"exists\": " + std::string(s.journalExists ? "true" : "false");
        if (s.journalExists) {
            out += ", \"parsed\": " + std::string(s.journalParsed ? "true" : "false");
            if (s.journalParsed) {
                out += ", \"records\": " + std::to_string(s.journalRecords);
                out += ", \"seed\": " + JsonQuote(s.journalSeed);
            } else {
                out += ", \"error\": " + JsonQuote(s.journalErrorDetail);
            }
        }
        out += "},\n";
        out += "  \"registry\": {";
        if (!s.registryErrorDetail.empty()) {
            out += "\"error\": " + JsonQuote(s.registryErrorDetail);
        } else {
            out += "\"machineGuid\": " + JsonQuote(s.machineGuid);
            out += ", \"hardwareProfileGuids\": {";
            for (size_t i = 0; i < s.hwProfiles.size(); ++i) {
                if (i != 0) out += ", ";
                out += JsonQuote(s.hwProfiles[i].first) + ": " + JsonQuote(s.hwProfiles[i].second);
            }
            out += "}, \"telemetryMachineId\": " + JsonQuote(s.telemetryId);
        }
        out += "},\n";
        out += "  \"volume\": {";
        if (!s.volumeErrorDetail.empty()) {
            out += "\"error\": " + JsonQuote(s.volumeErrorDetail);
        } else {
            out += "\"drive\": \"C:\", \"vbrSerial\": " + JsonQuote(s.vbrSerial);
            out += ", \"vbrSerialLow\": " + JsonQuote(s.vbrLow);
            out += ", \"win32Serial\": " + JsonQuote(s.win32Serial);
        }
        out += "},\n";
        out += "  \"arp\": {";
        if (!s.netErrorDetail.empty()) {
            out += "\"error\": " + JsonQuote(s.netErrorDetail);
        } else if (!s.routeFound) {
            out += "\"routeFound\": false";
        } else {
            out += "\"routeFound\": true, \"interfaceIndex\": " + std::to_string(s.ifIndex);
            out += ", \"gateway\": " + JsonQuote(s.gateway);
            out += ", \"neighborFound\": " + std::string(s.neighborFound ? "true" : "false");
            if (s.neighborFound) {
                out += ", \"neighborMac\": " + JsonQuote(s.neighborMac);
                out += ", \"neighborState\": " + JsonQuote(s.neighborState);
                out += ", \"static\": " + std::string(s.neighborState == L"Permanent" ? "true" : "false");
            }
        }
        out += "}\n}\n";
        WriteAll(GetStdHandle(STD_OUTPUT_HANDLE), out);
        return 0;
    }

    Print(L"journal: " + (s.journalExists
                             ? (s.journalParsed ? L"present (" + std::to_wstring(s.journalRecords) +
                                                      L" record(s), seed=" + s.journalSeed + L")"
                                                : L"present but unreadable: " + s.journalErrorDetail)
                             : L"absent"));
    if (!s.registryErrorDetail.empty()) {
        Print(L"registry: ERROR " + s.registryErrorDetail);
    } else {
        Print(L"registry: machineGuid=" + s.machineGuid);
        for (const auto& profile : s.hwProfiles) {
            Print(L"registry: hwProfileGuid[" + profile.first + L"]=" + profile.second);
        }
        Print(L"registry: telemetryMachineId=" + s.telemetryId);
    }
    if (!s.volumeErrorDetail.empty()) {
        Print(L"volume: ERROR " + s.volumeErrorDetail);
    } else {
        Print(L"volume: C: vbrSerial=0x" + s.vbrSerial + L" (low " + s.vbrLow + L"), win32Serial=" +
              s.win32Serial);
    }
    if (!s.netErrorDetail.empty()) {
        Print(L"arp: ERROR " + s.netErrorDetail);
    } else if (!s.routeFound) {
        Print(L"arp: no IPv4 default route");
    } else if (!s.neighborFound) {
        Print(L"arp: ifIndex=" + std::to_wstring(s.ifIndex) + L" gateway=" + s.gateway +
              L" neighbor=<none>");
    } else {
        Print(L"arp: ifIndex=" + std::to_wstring(s.ifIndex) + L" gateway=" + s.gateway + L" mac=" +
              s.neighborMac + L" state=" + s.neighborState);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// selftest and entry point
// ---------------------------------------------------------------------------

int CmdSelftest() {
    int passed = 0;
    auto check = [&](bool ok, const char* name) {
        if (!ok) throw AppError(std::string("selftest failed: ") + name, 1);
        ++passed;
    };
    auto expectThrow = [&](const std::function<void()>& fn, const char* name) {
        bool threw = false;
        try {
            fn();
        } catch (const std::exception&) {
            threw = true;
        }
        if (!threw) throw AppError(std::string("selftest failed (expected throw): ") + name, 1);
        ++passed;
    };

    // Hex encoding.
    check(HexEncode(Bytes{0x00, 0x0f, 0xa5, 0xff}) == "000fa5ff", "hex encode");
    check(HexDecode("000fa5ff") == (Bytes{0x00, 0x0f, 0xa5, 0xff}), "hex decode");
    check(HexDecode("") == Bytes{}, "hex decode empty");
    expectThrow([] { HexDecode("abc"); }, "hex odd length");
    expectThrow([] { HexDecode("zz"); }, "hex bad digit");

    // UTF-8 round trip (non-ASCII code points via universal character names).
    const std::wstring sample = L"h\u00e4wid-\u2713";
    check(Utf8ToWide(WideToUtf8(sample)) == sample, "utf8 roundtrip");
    check(WideToUtf8(sample).size() == 10, "utf8 multibyte length");
    check(WideToUtf8(L"ascii").size() == 5, "utf8 ascii length");

    // UUID formatting and version/variant bits.
    Uuid16 seq{};
    for (size_t i = 0; i < seq.size(); ++i) seq[i] = static_cast<uint8_t>(i);
    check(FormatUuid(seq, false, false, false) == "00010203-0405-0607-0809-0a0b0c0d0e0f",
          "uuid plain lower");
    check(FormatUuid(seq, true, true, true) == "{00010203-0405-4607-8809-0A0B0C0D0E0F}",
          "uuid v4 upper braces");
    const std::string derivedText = FormatUuid(DeriveUuid("seed-a", "machine-guid"), false, false, true);
    check(derivedText.size() == 36 && derivedText[14] == '4', "derived uuid version 4");
    check(derivedText[19] == '8' || derivedText[19] == '9' || derivedText[19] == 'a' ||
              derivedText[19] == 'b',
          "derived uuid variant");
    check(derivedText[8] == '-' && derivedText[13] == '-' && derivedText[18] == '-' &&
              derivedText[23] == '-',
          "derived uuid dashes");

    // Seed derivation: deterministic, length-bounded, domain/seed separated.
    const Bytes d1 = Derive("seed-a", "machine-guid", 16);
    const Bytes d2 = Derive("seed-a", "machine-guid", 16);
    const Bytes d3 = Derive("seed-b", "machine-guid", 16);
    const Bytes d4 = Derive("seed-a", "telemetry-machine-id", 16);
    check(d1 == d2 && d1 != d3 && d1 != d4 && d1.size() == 16, "derive deterministic and separated");
    expectThrow([] { Derive("seed", "x", 33); }, "derive max length");

    // Volume serial derivation and formatting.
    const Bytes s1 = DeriveSerial("seed-a", "C:");
    const Bytes s2 = DeriveSerial("seed-a", "D:");
    check(s1.size() == 8 && s1 == DeriveSerial("seed-a", "C:") && s1 != s2, "serial derive");
    bool lowNonZero = false;
    for (size_t i = 0; i < 4; ++i) {
        if (s1[i] != 0) lowNonZero = true;
    }
    check(lowNonZero, "serial low dword non-zero");
    check(FormatSerial64(Bytes{0x06, 0x41, 0xE6, 0xDA, 0x7A, 0xE6, 0xDA, 0xEC}) ==
              L"ECDAE67ADAE64106",
          "serial 64-bit little endian format");
    expectThrow([] { FormatSerial64(Bytes{1, 2, 3}); }, "serial length");

    // Locally administered unicast MAC and text parsing.
    const Mac6 m1 = DeriveMac("seed-a");
    check((m1[0] & 0x03) == 0x02, "mac locally administered unicast");
    check(m1 == DeriveMac("seed-a") && m1 != DeriveMac("seed-b"), "mac derive");
    check(FormatMac(ParseMac(L"fe-b2-14-35-bf-64")) == L"FE-B2-14-35-BF-64", "mac parse/format");
    check(ParseMac(L"02:00:00:00:00:99") == (Mac6{0x02, 0, 0, 0, 0, 0x99}), "mac colon separator");
    expectThrow([] { ParseMac(L"FE-B2-14-35-BF"); }, "mac short");
    expectThrow([] { ParseMac(L"FE-B2-14-35-BF-GG"); }, "mac bad digit");

    // Journal encode/decode round trip, including binary data with NULs.
    std::vector<JournalRec> recs;
    JournalRec reg;
    reg.kind = RecKind::Reg;
    reg.a = L"SOFTWARE\\Microsoft\\Cryptography";
    reg.b = L"MachineGuid";
    reg.c = L"1";
    reg.data = Bytes{0x00, 0x01, 0x02, 0x09, 0x0a, 0x0d, 0xff, 0x00};
    recs.push_back(reg);
    JournalRec vol;
    vol.kind = RecKind::Volume;
    vol.a = L"C:";
    vol.b = L"72";
    vol.c = L"8";
    vol.data = Bytes{1, 2, 3, 4, 5, 6, 7, 8};
    recs.push_back(vol);
    JournalRec arp;
    arp.kind = RecKind::Arp;
    arp.a = L"4";
    arp.b = L"192.168.64.1";
    arp.c = L"02-00-00-00-00-99";
    recs.push_back(arp);
    const std::wstring journalSeed = L"seed-\u00e4";
    const std::string encoded = JournalEncode(journalSeed, recs);
    check(encoded.rfind(std::string(kJournalMagic) + "\n", 0) == 0, "journal magic");
    const JournalFile decoded = JournalDecode(encoded);
    check(decoded.seed == journalSeed && decoded.recs.size() == recs.size(), "journal roundtrip header");
    bool recordsEqual = true;
    for (size_t i = 0; i < recs.size(); ++i) {
        const JournalRec& x = recs[i];
        const JournalRec& y = decoded.recs[i];
        if (x.kind != y.kind || x.a != y.a || x.b != y.b || x.c != y.c || x.data != y.data) {
            recordsEqual = false;
        }
    }
    check(recordsEqual, "journal roundtrip records");
    check(JournalEncode(decoded.seed, decoded.recs) == encoded, "journal re-encode stable");
    expectThrow([] { JournalDecode("not a journal\n"); }, "journal bad magic");
    expectThrow([] { JournalDecode(std::string(kJournalMagic) + "\nreg\ta\tb\tc\n"); },
                "journal field count");
    expectThrow([] { JournalDecode(std::string(kJournalMagic) + "\nreg\ta\tb\tc\tzz\n"); },
                "journal bad hex");
    expectThrow([] {
        JournalDecode(std::string(kJournalMagic) + "\nbogus\ta\tb\tc\t\n");
    }, "journal kind");
    expectThrow([] {
        JournalRec bad;
        bad.kind = RecKind::Reg;
        bad.a = L"bad\tkey";
        JournalEncode(L"s", {bad});
    }, "journal tab in field");

    // Registry string encoding (REG_SZ with NUL terminator).
    const Bytes regBytes = RegStringBytes(L"abc");
    check(regBytes.size() == 8 && regBytes[6] == 0 && regBytes[7] == 0, "reg string terminator");
    check(RegStringFromBytes(regBytes) == L"abc", "reg string roundtrip");
    check(RegStringFromBytes(WStringToBytes(L"no-nul")) == L"no-nul", "reg string unterminated");
    expectThrow([] { BytesToWString(Bytes{1, 2, 3}); }, "utf16 odd length");

    // Decimal parsing for journal numeric fields.
    check(ParseUint64(L"72") == 72, "parse decimal");
    check(ParseUint64(L"0") == 0, "parse zero");
    expectThrow([] { ParseUint64(L""); }, "parse empty");
    expectThrow([] { ParseUint64(L"7a"); }, "parse non-decimal");
    expectThrow([] { ParseUint64(L"99999999999999999999999"); }, "parse overflow");

    // Sector patch helper: replaces exactly the requested slice.
    Bytes sector(512, 0xAA);
    const Bytes replacement{1, 2, 3, 4, 5, 6, 7, 8};
    ApplySectorPatch(sector, 0x48, replacement);
    check(std::equal(replacement.begin(), replacement.end(),
                     sector.begin() + static_cast<std::ptrdiff_t>(0x48)),
          "sector patch bytes");
    check(sector[0] == 0xAA && sector[0x47] == 0xAA && sector[0x50] == 0xAA, "sector patch neighbors");
    expectThrow([&] { ApplySectorPatch(sector, 510, replacement); }, "sector patch bounds");

    Print(L"PASS: " + std::to_wstring(passed) +
          L" checks (hex, utf8, uuid, derive, serial, mac, journal, registry strings, decimal, sector patch)");
    return 0;
}

void PrintHelp() {
    Print(L"HwidCtl " + std::wstring(kVersion) + L" - hwid-lab Phase 2 user-mode identifier layer");
    Print(L"");
    Print(L"usage:");
    Print(L"  HwidCtl.exe apply [--seed TEXT] [--skip-registry] [--skip-volume] [--skip-gpu] [--skip-arp]");
    Print(L"      Journal original values, then set MachineGuid, hardware profile GUID(s),");
    Print(L"      SQMClient MachineId, display DeviceDesc/Mfg, every fixed NTFS volume's");
    Print(L"      boot-sector serial and the default");
    Print(L"      gateway's ARP neighbor to values derived from the seed. Without --seed");
    Print(L"      a random 16-byte hex seed is generated. Volume serial shows after reboot.");
    Print(L"  HwidCtl.exe restore");
    Print(L"      Undo values recorded in the journal (no-op when no journal exists).");
    Print(L"  HwidCtl.exe status [--json]");
    Print(L"      Read-only report of current identifiers, journal and gateway neighbor.");
    Print(L"  HwidCtl.exe selftest");
    Print(L"  HwidCtl.exe version | help");
    Print(L"");
    Print(L"journal: " + std::wstring(kJournalPath));
    Print(L"exit codes: 0 ok, 1 failure, 2 usage, 3 state conflict (journal already present)");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    WSADATA wsa{};
    const bool wsaOk = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    int exitCode = 0;
    try {
        std::vector<std::wstring> args;
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        if (args.empty() || args[0] == L"help" || args[0] == L"--help" || args[0] == L"-h") {
            PrintHelp();
        } else if (args[0] == L"version" || args[0] == L"--version") {
            Print(L"HwidCtl " + std::wstring(kVersion));
        } else if (args[0] == L"selftest") {
            if (args.size() != 1) throw AppError("selftest takes no arguments", 2);
            exitCode = CmdSelftest();
        } else if (args[0] == L"status") {
            bool asJson = false;
            for (size_t i = 1; i < args.size(); ++i) {
                if (args[i] == L"--json") asJson = true;
                else throw AppError("unknown status argument: " + WideToUtf8(args[i]), 2);
            }
            exitCode = CmdStatus(asJson);
        } else if (args[0] == L"apply") {
            ApplyOptions options;
            for (size_t i = 1; i < args.size(); ++i) {
                const std::wstring& arg = args[i];
                if (arg == L"--seed") {
                    if (i + 1 >= args.size()) throw AppError("--seed needs a value", 2);
                    options.seed = args[++i];
                    options.seedGiven = true;
                } else if (arg == L"--skip-registry") {
                    options.skipRegistry = true;
                } else if (arg == L"--skip-volume") {
                    options.skipVolume = true;
                } else if (arg == L"--skip-gpu") {
                    options.skipGpu = true;
                } else if (arg == L"--skip-arp") {
                    options.skipArp = true;
                } else {
                    throw AppError("unknown apply argument: " + WideToUtf8(arg), 2);
                }
            }
            exitCode = CmdApply(options);
        } else if (args[0] == L"restore") {
            if (args.size() != 1) throw AppError("restore takes no arguments", 2);
            exitCode = CmdRestore();
        } else {
            throw AppError("unknown command: " + WideToUtf8(args[0]) + " (run HwidCtl.exe help)", 2);
        }
    } catch (const AppError& exc) {
        PrintErr(L"error: " + Utf8ToWide(exc.what()));
        exitCode = exc.exitCode;
    } catch (const std::exception& exc) {
        PrintErr(L"error: " + Utf8ToWide(exc.what()));
        exitCode = 1;
    }
    if (wsaOk) WSACleanup();
    return exitCode;
}
