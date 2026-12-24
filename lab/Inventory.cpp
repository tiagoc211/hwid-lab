// C++17. Reports SMBIOS structure counts only. No raw bytes or field values in output.
#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

using Bytes = std::vector<std::uint8_t>;
struct Report {
    std::array<std::size_t, 256> counts{};
    bool endMarker = false;
    std::size_t trailing = 0;
};

// Only structural framing is checked, not the contents of type-specific fields.
Report scan(const std::uint8_t* b, std::size_t n) {
    Report r;
    if (n == 0) throw std::runtime_error("empty table");
    std::size_t p = 0;
    while (p < n) {
        if (n - p < 4) throw std::runtime_error("truncated structure header");
        const auto type = b[p];
        const std::size_t len = b[p+1];
        if (len < 4 || len > n-p) throw std::runtime_error("invalid formatted length");
        p += len;
        while (n-p >= 2 && (b[p] != 0 || b[p+1] != 0)) ++p;
        if (n-p < 2) throw std::runtime_error("unterminated string set");
        p += 2;
        ++r.counts[type];
        if (type == 127) {
            r.endMarker = true;
            r.trailing = n-p;
            break;
        }
    }
    return r;
}

Report readEnvelope(const Bytes& data) {
    // Windows RawSMBIOSData contains four version/method bytes and a LE DWORD.
    if (data.size() < 8) throw std::runtime_error("short Windows header");
    std::uint32_t length = 0;
    for (unsigned i=0; i<4; ++i) length |= std::uint32_t(data[4+i]) << (8*i);
    if (length != data.size()-8) throw std::runtime_error("inconsistent Windows length");
    return scan(data.data()+8, length);
}

void printReport(const Report& r, const char* source) {
    std::cout << "{\"source\":\"" << source << "\",\"counts\":{\"system\":" << r.counts[1]
              << ",\"board\":" << r.counts[2] << ",\"chassis\":" << r.counts[3]
              << ",\"memoryDevice\":" << r.counts[17]
              << "},\"endMarker\":" << (r.endMarker ? "true" : "false")
              << ",\"trailingBytes\":" << r.trailing << "}\n";
}

Bytes fixture() {
    // Deliberately minimal framing stubs, not real device records.
    Bytes b{1,4,0,0,'a',0,'b',0,0, 2,4,1,0,0,0, 3,4,2,0,0,0,
            17,4,3,0,0,0, 17,4,4,0,0,0, 222,4,5,0,0,0, 127,4,6,0,0,0};
    return b;
}

void check(bool good) {
    if (!good) throw std::runtime_error("fixture assertion failed");
}
void selfTest() {
    auto b = fixture();
    const auto r = scan(b.data(), b.size());
    check(r.counts[1]==1 && r.counts[2]==1 && r.counts[3]==1 &&
          r.counts[17]==2 && r.counts[222]==1 && r.endMarker && !r.trailing);
    for (std::size_t n=0; n<b.size(); ++n) {
        // Only complete structure boundaries may be accepted without an end marker.
        const bool boundary = n>=9 && (n-9)%6==0;
        bool accepted = false;
        try { accepted = !scan(b.data(),n).endMarker; }
        catch (const std::runtime_error&) {}
        check(accepted==boundary);
    }
    for (const Bytes& bad : std::vector<Bytes>{{1,3,0,0,0,0},{1,90,0,0,0,0},
                                               {1,4,0,0,1,0},{1,4,0,0,0}}) {
        bool rejected=false;
        try { (void)scan(bad.data(),bad.size()); } catch (const std::runtime_error&) { rejected=true; }
        check(rejected);
    }
    b.push_back(0);
    check(scan(b.data(),b.size()).trailing==1);
    Bytes e{0,3,2,0,static_cast<std::uint8_t>(b.size()),0,0,0};
    e.insert(e.end(),b.begin(),b.end());
    check(readEnvelope(e).counts==r.counts);
    e[7]=0x80;
    bool rejected=false;
    try { (void)readEnvelope(e); } catch (const std::runtime_error&) { rejected=true; }
    check(rejected);
    std::cout << "PASS: framing, all fixture prefixes, invalid lengths, strings, unknown type, end marker, Windows envelope\n";
}
#ifdef _WIN32
Report windowsInventory() {
    constexpr DWORD provider=0x52534D42u; // documented 'RSMB' provider
    const UINT size=GetSystemFirmwareTable(provider,0,nullptr,0);
    if (!size) throw std::runtime_error("size query failed: "+std::to_string(GetLastError()));
    if (size>16u*1024u*1024u) throw std::runtime_error("table exceeds 16 MiB lab limit");
    Bytes raw(size);
    const UINT got=GetSystemFirmwareTable(provider,0,raw.data(),size);
    const DWORD err=got ? ERROR_SUCCESS : GetLastError();
    try {
        if (!got) throw std::runtime_error("firmware read failed: "+std::to_string(err));
        if (got!=size) throw std::runtime_error("table size changed, retry");
        const Report r=readEnvelope(raw);
        SecureZeroMemory(raw.data(),raw.size());
        return r;
    } catch (...) {
        SecureZeroMemory(raw.data(),raw.size());
        throw;
    }
}
#endif
int main(int argc, char** argv) {
    try {
        const std::string mode=argc==2 ? argv[1] : "";
        if (mode=="--self-test") { selfTest(); return 0; }
        if (mode=="--fixture") {
            const auto b=fixture();
            printReport(scan(b.data(),b.size()),"fixture");
            return 0;
        }
#ifdef _WIN32
        if (mode=="--counts") {
            const auto r=windowsInventory();
            printReport(r,"windows");
            return r.endMarker && !r.trailing ? 0 : 3;
        }
#endif
        std::cerr << "Use --self-test, --fixture or --counts (Windows only)\n";
        return 2;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
