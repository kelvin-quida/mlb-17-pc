#include "fsr4_installer.h"

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shlobj.h>

#include "miniz_tinfl.h"

namespace fsr4 {
namespace {

// ---------------------------------------------------------------------------
// Constants & asset tables
// ---------------------------------------------------------------------------
constexpr const wchar_t* kUserAgent = L"mlb17-pc-launcher/1.1";

constexpr const wchar_t* kLiteHost = L"raw.githubusercontent.com";
constexpr const wchar_t* kLitePath =
    L"/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v2.4.0/Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll";
constexpr size_t kLiteDllSize = 36135696;
constexpr const char* kLiteDllSha256 =
    "4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7";

constexpr const wchar_t* kV07Host = L"raw.githubusercontent.com";
constexpr const wchar_t* kV07BasePath =
    L"/FireBurn/Q2RTX/ae8d628fae208813172446d1e49ed94150b04658/baseq2/fsr4_shaders/";

struct SlicePlace {
    uint32_t offset;
    uint32_t size;
};

constexpr SlicePlace kLiteWeightsDefault = {6782352u, 27392u};
constexpr SlicePlace kLiteWeightsUltra = {6891968u, 27392u};

constexpr std::array<SlicePlace, 10> kLiteShadersDefault1080 = {{
    {2509120u, 14522u}, {2507920u, 1190u}, {3617744u, 26867u}, {3551168u, 1202u},
    {2123040u, 1328u},  {5450432u, 31885u}, {3644976u, 1315u}, {6179856u, 9702u},
    {3765728u, 1210u},  {4140992u, 24529u},
}};
constexpr std::array<SlicePlace, 10> kLiteShadersDefault2160 = {{
    {4779040u, 14526u}, {1684320u, 1192u}, {6353312u, 26869u}, {4585088u, 1204u},
    {3450544u, 1329u},  {6712064u, 31883u}, {2438448u, 1314u}, {3154496u, 9706u},
    {2164912u, 1211u},  {3552592u, 24528u},
}};
constexpr std::array<SlicePlace, 10> kLiteShadersUltra1080 = {{
    {2509120u, 14522u}, {2507920u, 1190u}, {6152864u, 26877u}, {3551168u, 1202u},
    {2123040u, 1328u},  {2065936u, 31851u}, {3644976u, 1315u}, {6301824u, 9717u},
    {3765728u, 1210u},  {5725088u, 24642u},
}};
constexpr std::array<SlicePlace, 10> kLiteShadersUltra2160 = {{
    {4779040u, 14526u}, {1684320u, 1192u}, {2480912u, 26882u}, {4585088u, 1204u},
    {3450544u, 1329u},  {5365648u, 31849u}, {2438448u, 1314u}, {5862048u, 9723u},
    {2164912u, 1211u},  {5482512u, 24644u},
}};

constexpr SlicePlace kLiteRcasPlace = {6953696u, 5109u};
constexpr SlicePlace kLiteAutoExposurePlace = {6974464u, 8574u};

constexpr std::array<const char*, 6> kPresets = {
    "native", "quality", "balanced", "performance", "drs", "ultraperf",
};
constexpr std::array<const char*, 2> kTiers = {"1080", "2160"};

// ---------------------------------------------------------------------------
// File & string helpers
// ---------------------------------------------------------------------------
std::wstring ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::wstring JoinPath(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    wchar_t c = a.back();
    return (c == L'\\' || c == L'/') ? (a + b) : (a + L"\\" + b);
}

bool FileExistsNonEmpty(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    return fad.nFileSizeHigh != 0 || fad.nFileSizeLow != 0;
}

bool EnsureDir(const std::wstring& dir) {
    if (dir.empty()) return false;
    DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) return true;
    int rc = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return rc == ERROR_SUCCESS || rc == ERROR_ALREADY_EXISTS || rc == ERROR_FILE_EXISTS;
}

bool WriteFileAtomic(const std::wstring& dest, const void* data, size_t size, std::wstring& errOut) {
    std::wstring tmp = dest + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        errOut = L"Cannot create file: " + dest + L" (error " + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = size;
    while (remaining > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1024u * 1024u));
        DWORD written = 0;
        if (!WriteFile(h, ptr, chunk, &written, nullptr) || written != chunk) {
            DWORD e = GetLastError();
            CloseHandle(h);
            DeleteFileW(tmp.c_str());
            errOut = L"Write failed: " + dest + L" (error " + std::to_wstring(e) + L")";
            return false;
        }
        ptr += written;
        remaining -= written;
    }
    CloseHandle(h);
    if (!MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD e = GetLastError();
        DeleteFileW(tmp.c_str());
        errOut = L"Rename failed: " + dest + L" (error " + std::to_wstring(e) + L")";
        return false;
    }
    return true;
}

bool StoreSharedFiles(const std::vector<std::wstring>& paths,
                      const std::vector<uint8_t>& bytes,
                      std::wstring& errOut) {
    if (paths.empty()) return true;
    const std::wstring& first = paths[0];
    if (!WriteFileAtomic(first, bytes.data(), bytes.size(), errOut)) {
        return false;
    }
    for (size_t i = 1; i < paths.size(); ++i) {
        DeleteFileW(paths[i].c_str());
        if (!CreateHardLinkW(paths[i].c_str(), first.c_str(), nullptr)) {
            if (!CopyFileW(first.c_str(), paths[i].c_str(), FALSE)) {
                errOut = L"Failed to copy shared shader: " + paths[i] +
                         L" (error " + std::to_wstring(GetLastError()) + L")";
                return false;
            }
        }
    }
    return true;
}

bool IsCancelled(const std::atomic<bool>* cancelFlag) {
    return cancelFlag && cancelFlag->load(std::memory_order_relaxed);
}

void EmitProgress(const ProgressFn& fn, float p, const std::wstring& status) {
    if (fn) {
        fn(std::clamp(p, 0.0f, 1.0f), status);
    }
}

// ---------------------------------------------------------------------------
// SHA-256 via Windows CNG (bcrypt.lib)
// ---------------------------------------------------------------------------
bool Sha256Hex(const uint8_t* data, size_t size, std::string& outHex) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        return false;
    }
    DWORD objLen = 0, cbData = 0, hashLen = 0;
    if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen),
                          sizeof(objLen), &cbData, 0) != 0 ||
        BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen),
                          sizeof(hashLen), &cbData, 0) != 0 ||
        hashLen != 32) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }

    std::vector<uint8_t> hashObj(objLen);
    BCRYPT_HASH_HANDLE hHash = nullptr;
    bool ok = false;
    if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), objLen, nullptr, 0, 0) == 0) {
        ok = true;
        size_t pos = 0;
        while (pos < size) {
            ULONG chunk = static_cast<ULONG>(std::min<size_t>(size - pos, 4u * 1024u * 1024u));
            if (BCryptHashData(hHash, const_cast<PUCHAR>(data + pos), chunk, 0) != 0) {
                ok = false;
                break;
            }
            pos += chunk;
        }
        uint8_t digest[32] = {};
        if (ok && BCryptFinishHash(hHash, digest, 32, 0) == 0) {
            static const char kHex[] = "0123456789abcdef";
            outHex.resize(64);
            for (size_t i = 0; i < 32; ++i) {
                outHex[i * 2] = kHex[(digest[i] >> 4) & 0xFu];
                outHex[i * 2 + 1] = kHex[digest[i] & 0xFu];
            }
        } else {
            ok = false;
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

// ---------------------------------------------------------------------------
// WinHTTP RAII helpers
// ---------------------------------------------------------------------------
struct WinHttpHandle {
    HINTERNET h = nullptr;
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET handle) : h(handle) {}
    ~WinHttpHandle() {
        if (h) WinHttpCloseHandle(h);
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    operator HINTERNET() const { return h; }
    explicit operator bool() const { return h != nullptr; }
};

bool HttpGetOnce(HINTERNET hConnect,
                 const wchar_t* path,
                 std::vector<uint8_t>& outBytes,
                 const std::function<void(size_t got, size_t total)>& onBytes,
                 const std::atomic<bool>* cancelFlag,
                 std::wstring& errOut) {
    WinHttpHandle hReq(WinHttpOpenRequest(hConnect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                          WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!hReq) {
        errOut = L"WinHttpOpenRequest failed (error " + std::to_wstring(GetLastError()) + L")";
        return false;
    }

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(hReq, nullptr)) {
        errOut = L"Network request failed (error " + std::to_wstring(GetLastError()) + L")";
        return false;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (!WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
                             WINHTTP_NO_HEADER_INDEX)) {
        errOut = L"Failed to read HTTP status (error " + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    if (statusCode != 200) {
        errOut = L"HTTP " + std::to_wstring(statusCode) + L" downloading " + path;
        return false;
    }

    size_t contentLength = 0;
    wchar_t lenBuf[64] = {};
    DWORD lenBufBytes = sizeof(lenBuf);
    if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                            lenBuf, &lenBufBytes, WINHTTP_NO_HEADER_INDEX)) {
        contentLength = static_cast<size_t>(_wcstoui64(lenBuf, nullptr, 10));
    }

    outBytes.clear();
    if (contentLength > 0 && contentLength < 256u * 1024u * 1024u) {
        outBytes.reserve(contentLength);
    }

    std::vector<uint8_t> chunk(65536);
    for (;;) {
        if (IsCancelled(cancelFlag)) {
            errOut = L"Download cancelled.";
            return false;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail)) {
            errOut = L"Connection interrupted (error " + std::to_wstring(GetLastError()) + L")";
            return false;
        }
        if (avail == 0) break;

        size_t toRead = std::min<size_t>(avail, chunk.size());
        DWORD read = 0;
        if (!WinHttpReadData(hReq, chunk.data(), static_cast<DWORD>(toRead), &read)) {
            errOut = L"Read error during download (error " + std::to_wstring(GetLastError()) + L")";
            return false;
        }
        if (read == 0) break;

        outBytes.insert(outBytes.end(), chunk.data(), chunk.data() + read);
        if (onBytes) {
            onBytes(outBytes.size(), contentLength);
        }
    }

    return true;
}

bool HttpGetWithRetry(HINTERNET hConnect,
                      const wchar_t* path,
                      std::vector<uint8_t>& outBytes,
                      const std::function<void(size_t got, size_t total)>& onBytes,
                      const std::atomic<bool>* cancelFlag,
                      std::wstring& errOut) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (IsCancelled(cancelFlag)) {
            errOut = L"Download cancelled.";
            return false;
        }
        if (HttpGetOnce(hConnect, path, outBytes, onBytes, cancelFlag, errOut)) {
            return true;
        }
        if (IsCancelled(cancelFlag)) return false;
        if (attempt < 2) {
            Sleep(static_cast<DWORD>(400 * (attempt + 1)));
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Pure binary SPIR-V parser, transforms & AMD Windows scratch-spill fix
// ---------------------------------------------------------------------------
constexpr uint32_t kSpvMagic = 0x07230203u;

constexpr uint32_t kOpName = 5u;
constexpr uint32_t kOpEntryPoint = 15u;
constexpr uint32_t kOpTypeFloat = 22u;
constexpr uint32_t kOpTypeVector = 23u;
constexpr uint32_t kOpTypeImage = 25u;
constexpr uint32_t kOpTypeSampledImage = 27u;
constexpr uint32_t kOpTypePointer = 32u;
constexpr uint32_t kOpTypeFunction = 33u;
constexpr uint32_t kOpConstant = 43u;
constexpr uint32_t kOpFunction = 54u;
constexpr uint32_t kOpVariable = 59u;
constexpr uint32_t kOpStore = 62u;
constexpr uint32_t kOpAccessChain = 65u;
constexpr uint32_t kOpDecorate = 71u;
constexpr uint32_t kOpCompositeConstruct = 80u;
constexpr uint32_t kOpCompositeExtract = 81u;
constexpr uint32_t kOpImageSampleImplicitLod = 87u;
constexpr uint32_t kOpImageRead = 98u;
constexpr uint32_t kOpImageWrite = 99u;
constexpr uint32_t kOpFConvert = 115u;
constexpr uint32_t kOpLoopMerge = 246u;

constexpr uint32_t kDecBinding = 33u;
constexpr uint32_t kScPrivate = 6u;
constexpr uint32_t kScFunction = 7u;
constexpr uint32_t kExecModelGLCompute = 5u;

bool OpHasResult(uint32_t op) {
    switch (op) {
        case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9: case 10:
        case 14: case 15: case 16: case 17: case 19: case 20: case 21: case 22: case 23: case 24:
        case 25: case 26: case 27: case 28: case 29: case 30: case 31: case 32: case 33: case 34:
        case 35: case 36: case 37: case 38: case 39: case 48: case 55: case 56: case 60: case 62:
        case 63: case 71: case 72: case 73: case 74: case 75: case 99: case 224: case 225: case 245:
        case 246: case 247: case 248: case 249: case 250: case 252: case 253: case 254: case 255:
            return false;
        default:
            return true;
    }
}

using SpvIns = std::vector<uint32_t>;

SpvIns MakeIns(uint32_t opcode, std::initializer_list<uint32_t> operands) {
    SpvIns ins;
    ins.reserve(1 + operands.size());
    ins.push_back((static_cast<uint32_t>(1 + operands.size()) << 16) | opcode);
    ins.insert(ins.end(), operands.begin(), operands.end());
    return ins;
}

bool ParseSpirv(const uint8_t* data, size_t size,
                std::array<uint32_t, 5>& header,
                std::vector<SpvIns>& code) {
    if (size < 20 || (size % 4) != 0) return false;
    size_t wordCount = size / 4;
    std::vector<uint32_t> words(wordCount);
    std::memcpy(words.data(), data, size);
    if (words[0] != kSpvMagic) return false;

    for (size_t i = 0; i < 5; ++i) header[i] = words[i];
    code.clear();
    size_t idx = 5;
    while (idx < wordCount) {
        uint32_t len = words[idx] >> 16;
        if (len == 0 || idx + len > wordCount) return false;
        code.emplace_back(words.begin() + static_cast<ptrdiff_t>(idx),
                          words.begin() + static_cast<ptrdiff_t>(idx + len));
        idx += len;
    }
    return true;
}

std::vector<uint8_t> SerializeSpirv(const std::array<uint32_t, 5>& header,
                                    const std::vector<SpvIns>& code) {
    size_t totalWords = 5;
    for (const auto& ins : code) totalWords += ins.size();
    std::vector<uint32_t> words;
    words.reserve(totalWords);
    words.insert(words.end(), header.begin(), header.end());
    for (const auto& ins : code) {
        words.insert(words.end(), ins.begin(), ins.end());
    }
    std::vector<uint8_t> bytes(words.size() * 4);
    std::memcpy(bytes.data(), words.data(), bytes.size());
    return bytes;
}

void WidenHalfImages(std::array<uint32_t, 5>& header, std::vector<SpvIns>& code) {
    std::set<uint32_t> halves;
    uint32_t real = 0;
    for (const auto& ins : code) {
        if ((ins[0] & 0xFFFFu) == kOpTypeFloat && ins.size() == 3) {
            if (ins[2] == 16) halves.insert(ins[1]);
            else if (ins[2] == 32) real = ins[1];
        }
    }
    bool used = false;
    for (const auto& ins : code) {
        if ((ins[0] & 0xFFFFu) == kOpTypeImage && ins.size() >= 9 && halves.count(ins[2])) {
            used = true;
            break;
        }
    }
    if (!used || real == 0) return;

    uint32_t nxt = header[3];
    std::vector<SpvIns> added;
    std::map<uint32_t, uint32_t> wide;
    for (uint32_t h : halves) wide[h] = real;

    std::map<uint32_t, uint32_t> vectors;
    std::map<uint32_t, uint32_t> valueTypes;
    std::map<uint32_t, uint32_t> aliases;

    for (const auto& ins : code) {
        if ((ins[0] & 0xFFFFu) == kOpTypeVector && ins.size() == 4 && ins[2] == real) {
            vectors.emplace(ins[3], ins[1]);
        }
    }
    for (const auto& ins : code) {
        if ((ins[0] & 0xFFFFu) == kOpTypeVector && ins.size() == 4 && halves.count(ins[2])) {
            auto it = vectors.find(ins[3]);
            if (it == vectors.end()) {
                uint32_t vid = nxt++;
                vectors.emplace(ins[3], vid);
                added.push_back(MakeIns(kOpTypeVector, {vid, real, ins[3]}));
            }
            wide[ins[1]] = vectors[ins[3]];
        }
    }
    for (const auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (OpHasResult(op) && ins.size() >= 3 && wide.count(ins[1])) {
            valueTypes[ins[2]] = ins[1];
        }
    }

    auto resolve = [&](uint32_t id) -> uint32_t {
        auto it = aliases.find(id);
        return (it != aliases.end()) ? it->second : id;
    };

    std::vector<SpvIns> kept;
    for (auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpTypeImage && ins.size() >= 9) {
            if (halves.count(ins[2])) ins[2] = real;
        } else if (op == kOpTypeSampledImage && ins.size() >= 3) {
            ins[2] = resolve(ins[2]);
        } else if (op == kOpTypePointer && ins.size() >= 4) {
            ins[3] = resolve(ins[3]);
        } else {
            continue;
        }
        uint32_t matchId = 0;
        for (const auto& other : kept) {
            if (other[0] == ins[0] && other.size() == ins.size() &&
                std::equal(other.begin() + 2, other.end(), ins.begin() + 2)) {
                matchId = other[1];
                break;
            }
        }
        if (matchId != 0) {
            aliases[ins[1]] = matchId;
        } else {
            kept.push_back(ins);
        }
    }

    for (auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (OpHasResult(op) && ins.size() >= 3) {
            ins[1] = resolve(ins[1]);
        }
        if ((op == kOpName || op == kOpDecorate) && ins.size() >= 3) {
            ins[1] = resolve(ins[1]);
        }
        if (op == kOpTypeFunction) {
            for (size_t k = 2; k < ins.size(); ++k) {
                ins[k] = resolve(ins[k]);
            }
        }
    }

    std::vector<SpvIns> out;
    out.reserve(code.size() + added.size() + 16);
    bool declared = false;
    for (auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if ((op == kOpTypeImage || op == kOpTypeSampledImage || op == kOpTypePointer) &&
            ins.size() >= 2 && aliases.count(ins[1])) {
            continue;
        }
        if (op == kOpFunction && !declared) {
            out.insert(out.end(), added.begin(), added.end());
            declared = true;
        }
        if (op >= kOpImageSampleImplicitLod && op <= kOpImageRead && ins.size() >= 4) {
            auto wit = wide.find(ins[1]);
            if (wit != wide.end()) {
                uint32_t origTy = ins[1];
                uint32_t origRes = ins[2];
                uint32_t valId = nxt++;
                ins[1] = wit->second;
                ins[2] = valId;
                out.push_back(std::move(ins));
                out.push_back(MakeIns(kOpFConvert, {origTy, origRes, valId}));
                continue;
            }
        }
        if (op == kOpImageWrite && ins.size() >= 4) {
            auto vit = valueTypes.find(ins[3]);
            if (vit != valueTypes.end()) {
                uint32_t valId = nxt++;
                out.push_back(MakeIns(kOpFConvert, {wide[vit->second], valId, ins[3]}));
                ins[3] = valId;
            }
        }
        out.push_back(std::move(ins));
    }

    header[3] = nxt;
    code.swap(out);
}

void WriteFourComponents(std::array<uint32_t, 5>& header, std::vector<SpvIns>& code) {
    bool hasWrite = false;
    for (const auto& ins : code) {
        if ((ins[0] & 0xFFFFu) == kOpImageWrite) {
            hasWrite = true;
            break;
        }
    }
    if (!hasWrite) return;

    uint32_t real = 0;
    for (const auto& ins : code) {
        if ((ins[0] & 0xFFFFu) == kOpTypeFloat && ins.size() == 3 && ins[2] == 32) {
            real = ins[1];
            break;
        }
    }
    if (real == 0) return;

    uint32_t three = 0, four = 0, one = 0;
    for (const auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpTypeVector && ins.size() == 4 && ins[2] == real) {
            if (ins[3] == 3 && three == 0) three = ins[1];
            if (ins[3] == 4 && four == 0) four = ins[1];
        } else if (op == kOpConstant && ins.size() == 4 && ins[1] == real && ins[3] == 0x3F800000u && one == 0) {
            one = ins[2];
        }
    }
    if (three == 0) return;

    uint32_t nxt = header[3];
    std::vector<SpvIns> added;
    if (four == 0) {
        four = nxt++;
        added.push_back(MakeIns(kOpTypeVector, {four, real, 4}));
    }
    if (one == 0) {
        one = nxt++;
        added.push_back(MakeIns(kOpConstant, {real, one, 0x3F800000u}));
    }

    std::map<uint32_t, uint32_t> types;
    for (const auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (OpHasResult(op) && ins.size() >= 3) {
            types[ins[2]] = ins[1];
        }
    }

    std::vector<SpvIns> out;
    out.reserve(code.size() + added.size() + 8);
    bool declared = false;
    for (auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpFunction && !declared) {
            out.insert(out.end(), added.begin(), added.end());
            declared = true;
        }
        if (op == kOpImageWrite && ins.size() >= 4) {
            auto tit = types.find(ins[3]);
            if (tit != types.end() && tit->second == three) {
                uint32_t c0 = nxt++;
                uint32_t c1 = nxt++;
                uint32_t c2 = nxt++;
                uint32_t c4 = nxt++;
                out.push_back(MakeIns(kOpCompositeExtract, {real, c0, ins[3], 0}));
                out.push_back(MakeIns(kOpCompositeExtract, {real, c1, ins[3], 1}));
                out.push_back(MakeIns(kOpCompositeExtract, {real, c2, ins[3], 2}));
                out.push_back(MakeIns(kOpCompositeConstruct, {four, c4, c0, c1, c2, one}));
                ins[3] = c4;
            }
        }
        out.push_back(std::move(ins));
    }

    header[3] = nxt;
    code.swap(out);
}

void RenameEntryPointToMain(std::vector<SpvIns>& code) {
    for (auto& ins : code) {
        if ((ins[0] & 0xFFFFu) != kOpEntryPoint || ins.size() < 4) continue;
        size_t end = 3;
        while (end < ins.size()) {
            uint32_t w = ins[end++];
            if (!(w & 0xFFu) || !(w & 0xFF00u) || !(w & 0xFF0000u) || !(w & 0xFF000000u)) {
                break;
            }
        }
        SpvIns renamed;
        renamed.reserve(5 + (ins.size() - end));
        renamed.push_back(0);
        renamed.push_back(ins[1]);
        renamed.push_back(ins[2]);
        renamed.push_back(0x6E69616Du); // "main"
        renamed.push_back(0u);           // "\0"
        renamed.insert(renamed.end(), ins.begin() + static_cast<ptrdiff_t>(end), ins.end());
        renamed[0] = (static_cast<uint32_t>(renamed.size()) << 16) | kOpEntryPoint;
        ins.swap(renamed);
    }
}

enum class ShaderKind { Pre, Post, Model, Exposure, Rcas };

uint32_t MovedBinding(uint32_t binding, ShaderKind kind) {
    bool isOutput = binding >= 128u && binding <= 140u;
    switch (kind) {
        case ShaderKind::Model:
            if (binding == 21u) return 1u;
            if (binding == 141u) return 2u;
            if (binding == 256u) return 4u;
            return binding;
        case ShaderKind::Pre:
        case ShaderKind::Post:
            if (binding == 17u) return 6u;
            if (binding == 21u) return 33u;
            if (binding == 141u) return 32u;
            if (isOutput) return binding - 128u + 21u;
            if (binding == 256u || binding == 257u) return 43u;
            if (binding == 320u) return 35u;
            return binding;
        case ShaderKind::Exposure:
            if (isOutput) return binding - 128u + 21u;
            if (binding == 256u) return 43u;
            return binding;
        case ShaderKind::Rcas:
            if (binding == 17u) return 6u;
            if (binding == 11u) return 32u;
            if (binding == 0u) return 43u;
            return binding;
    }
    return binding;
}

// Eliminates Function-scope read-only constant array scratch spills on AMD Windows Vulkan drivers.
void PromoteConstFuncArrays(std::array<uint32_t, 5>& header, std::vector<SpvIns>& code) {
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> ptrTypes; // id -> (sc, elemTy)
    std::map<uint32_t, uint32_t> funcVars;                      // varId -> ptrTy

    for (const auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpTypePointer && ins.size() == 4) {
            ptrTypes[ins[1]] = {ins[2], ins[3]};
        } else if (op == kOpVariable && ins.size() == 4 && ins[3] == kScFunction) {
            funcVars[ins[2]] = ins[1];
        }
    }

    std::map<uint32_t, std::set<uint32_t>> stores;
    std::map<uint32_t, uint32_t> acToVar;
    std::set<uint32_t> writtenAc;

    for (const auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpAccessChain && ins.size() >= 4 && funcVars.count(ins[3])) {
            acToVar[ins[2]] = ins[3];
        } else if (op == kOpStore && ins.size() >= 3) {
            uint32_t dst = ins[1];
            uint32_t val = ins[2];
            if (funcVars.count(dst)) {
                stores[dst].insert(val);
            } else {
                auto ait = acToVar.find(dst);
                if (ait != acToVar.end()) {
                    writtenAc.insert(ait->second);
                }
            }
        }
    }

    std::map<uint32_t, std::pair<uint32_t, uint32_t>> promote; // varId -> (ptrTy, initVal)
    for (const auto& [varId, ptrTy] : funcVars) {
        auto sit = stores.find(varId);
        if (sit != stores.end() && sit->second.size() == 1 && !writtenAc.count(varId)) {
            promote[varId] = {ptrTy, *sit->second.begin()};
        }
    }
    if (promote.empty()) return;

    uint32_t nxt = header[3];
    std::map<uint32_t, uint32_t> privPtrs; // elemTy -> ptrId
    for (const auto& [pid, info] : ptrTypes) {
        if (info.first == kScPrivate) {
            privPtrs[info.second] = pid;
        }
    }

    std::vector<SpvIns> addedPtrs;
    auto getPrivPtr = [&](uint32_t elemTy) -> uint32_t {
        auto it = privPtrs.find(elemTy);
        if (it != privPtrs.end()) return it->second;
        uint32_t pid = nxt++;
        privPtrs[elemTy] = pid;
        addedPtrs.push_back(MakeIns(kOpTypePointer, {pid, kScPrivate, elemTy}));
        return pid;
    };

    std::map<uint32_t, uint32_t> acNewPtr;
    for (const auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpAccessChain && ins.size() >= 4 && promote.count(ins[3])) {
            auto pit = ptrTypes.find(ins[1]);
            if (pit != ptrTypes.end()) {
                acNewPtr[ins[2]] = getPrivPtr(pit->second.second);
            }
        }
    }

    std::vector<SpvIns> addedVars;
    std::vector<uint32_t> promotedIds;
    promotedIds.reserve(promote.size());
    for (const auto& [varId, info] : promote) {
        auto pit = ptrTypes.find(info.first);
        if (pit == ptrTypes.end()) continue;
        uint32_t arrTy = pit->second.second;
        addedVars.push_back(MakeIns(kOpVariable, {getPrivPtr(arrTy), varId, kScPrivate, info.second}));
        promotedIds.push_back(varId);
    }

    std::vector<SpvIns> out;
    out.reserve(code.size() + addedPtrs.size() + addedVars.size());
    bool inserted = false;
    for (auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpEntryPoint && ins.size() >= 4 && ins[1] == kExecModelGLCompute) {
            ins.insert(ins.end(), promotedIds.begin(), promotedIds.end());
            ins[0] = (static_cast<uint32_t>(ins.size()) << 16) | kOpEntryPoint;
            out.push_back(std::move(ins));
            continue;
        }
        if (!inserted && op == kOpFunction) {
            out.insert(out.end(), addedPtrs.begin(), addedPtrs.end());
            out.insert(out.end(), addedVars.begin(), addedVars.end());
            inserted = true;
        }
        if (op == kOpVariable && ins.size() == 4 && ins[3] == kScFunction && promote.count(ins[2])) {
            continue;
        }
        if (op == kOpStore && ins.size() >= 3 && promote.count(ins[1])) {
            continue;
        }
        if (op == kOpAccessChain && ins.size() >= 4) {
            auto ait = acNewPtr.find(ins[2]);
            if (ait != acNewPtr.end()) {
                ins[1] = ait->second;
            }
        }
        if (op == kOpLoopMerge && ins.size() == 4 && ins[3] == 0u) {
            ins[3] = 1u; // LoopControl Unroll
        }
        out.push_back(std::move(ins));
    }

    header[3] = nxt;
    code.swap(out);
}

bool TransformLiteShader(const uint8_t* dllBytes, size_t dllSize,
                         uint32_t offset, uint32_t size, ShaderKind kind,
                         std::vector<uint8_t>& outSpv, std::wstring& errOut) {
    if (static_cast<size_t>(offset) + static_cast<size_t>(size) > dllSize || size < 8) {
        errOut = L"Shader slice out of bounds inside FidelityFX DLL.";
        return false;
    }
    const uint8_t* src = dllBytes + offset;
    size_t srcLen = size;
    std::vector<uint8_t> decompBuf;

    if (std::memcmp(src, "FXZF", 4) == 0) {
        uint32_t expectedLen = 0;
        std::memcpy(&expectedLen, src + 4, sizeof(expectedLen));
        if (expectedLen == 0 || expectedLen > 64u * 1024u * 1024u) {
            errOut = L"Invalid FXZF decompressed size header.";
            return false;
        }
        decompBuf.resize(expectedLen);
        size_t got = tinfl_decompress_mem_to_mem(
            decompBuf.data(), decompBuf.size(), src + 8, srcLen - 8, TINFL_FLAG_PARSE_ZLIB_HEADER);
        if (got == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || got != expectedLen) {
            errOut = L"Zlib decompression failed for FXZF shader blob.";
            return false;
        }
        src = decompBuf.data();
        srcLen = decompBuf.size();
    }

    std::array<uint32_t, 5> header = {};
    std::vector<SpvIns> code;
    if (!ParseSpirv(src, srcLen, header, code)) {
        errOut = L"Invalid SPIR-V binary extracted from FidelityFX DLL.";
        return false;
    }

    WidenHalfImages(header, code);
    WriteFourComponents(header, code);
    RenameEntryPointToMain(code);

    for (auto& ins : code) {
        uint32_t op = ins[0] & 0xFFFFu;
        if (op == kOpDecorate && ins.size() == 4 && ins[2] == kDecBinding) {
            ins[3] = MovedBinding(ins[3], kind);
        }
        // Recurrent state image: Rgba32f (1) -> Rgba8 (4) for pre/post
        if ((kind == ShaderKind::Pre || kind == ShaderKind::Post) &&
            op == kOpTypeImage && ins.size() >= 9 && ins[7] == 2u && ins[8] == 1u) {
            ins[8] = 4u;
        }
    }

    if (kind == ShaderKind::Post) {
        PromoteConstFuncArrays(header, code);
    }

    outSpv = SerializeSpirv(header, code);
    return true;
}

bool OptimizeV07Pass11(std::vector<uint8_t>& spvBytes) {
    std::array<uint32_t, 5> header = {};
    std::vector<SpvIns> code;
    if (!ParseSpirv(spvBytes.data(), spvBytes.size(), header, code)) {
        return false;
    }
    PromoteConstFuncArrays(header, code);
    spvBytes = SerializeSpirv(header, code);
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
bool IsFsr4Installed(const std::wstring& dir) {
    return FileExistsNonEmpty(JoinPath(dir, L"rcas.spv")) &&
           FileExistsNonEmpty(JoinPath(dir, L"spd_auto_exposure.spv")) &&
           FileExistsNonEmpty(JoinPath(dir, L"fsr4_model_v07_i8_quality_1080_pass11.spv")) &&
           FileExistsNonEmpty(JoinPath(dir, L"fsr4_model_v07_i8_quality_2160_post.spv"));
}

bool IsFsr4LiteInstalled(const std::wstring& dir) {
    return FileExistsNonEmpty(JoinPath(dir, L"rcas_412.spv")) &&
           FileExistsNonEmpty(JoinPath(dir, L"spd_auto_exposure_412.spv")) &&
           FileExistsNonEmpty(JoinPath(dir, L"fsr4_model_412_lite_i8_quality_initializers.bin")) &&
           FileExistsNonEmpty(JoinPath(dir, L"fsr4_model_412_lite_i8_quality_2160_post.spv"));
}

InstallResult InstallFsr4Lite(const std::wstring& outDir,
                              const ProgressFn& onProgress,
                              const std::atomic<bool>* cancelFlag) {
    InstallResult res;
    if (!EnsureDir(outDir)) {
        res.error = L"Cannot create output directory: " + outDir;
        return res;
    }

    EmitProgress(onProgress, 0.02f, L"Connecting to AMD FidelityFX SDK (v2.4.0)...");

    WinHttpHandle hSession(WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!hSession) {
        res.error = L"WinHttpOpen failed (error " + std::to_wstring(GetLastError()) + L")";
        return res;
    }
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    WinHttpSetTimeouts(hSession, 15000, 15000, 30000, 60000);

    WinHttpHandle hConnect(WinHttpConnect(hSession, kLiteHost, INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!hConnect) {
        res.error = L"WinHttpConnect failed (error " + std::to_wstring(GetLastError()) + L")";
        return res;
    }

    std::vector<uint8_t> dllBytes;
    int lastPct = -1;
    bool ok = HttpGetWithRetry(
        hConnect, kLitePath, dllBytes,
        [&](size_t got, size_t total) {
            size_t denom = (total > 0) ? total : kLiteDllSize;
            float frac = std::min(1.0f, static_cast<float>(got) / static_cast<float>(denom));
            int pct = static_cast<int>(frac * 100.0f);
            if (pct != lastPct) {
                lastPct = pct;
                wchar_t buf[128];
                swprintf_s(buf, L"Downloading FSR 4.1.2 Lite (%d%%, %.1f / %.1f MB)...",
                           pct, got / (1024.0 * 1024.0), denom / (1024.0 * 1024.0));
                EmitProgress(onProgress, 0.02f + frac * 0.72f, buf);
            }
        },
        cancelFlag, res.error);
    if (!ok) return res;

    if (dllBytes.size() != kLiteDllSize) {
        res.error = L"Downloaded FidelityFX DLL has unexpected size (" +
                    std::to_wstring(dllBytes.size()) + L" bytes).";
        return res;
    }

    EmitProgress(onProgress, 0.76f, L"Verifying SHA-256 checksum...");
    std::string digest;
    if (!Sha256Hex(dllBytes.data(), dllBytes.size(), digest) || digest != kLiteDllSha256) {
        res.error = L"SHA-256 verification failed for amd_fidelityfx_upscaler_vk.dll.";
        return res;
    }

    using WeightKey = std::pair<uint32_t, uint32_t>;
    using ShaderKey = std::tuple<uint32_t, uint32_t, ShaderKind>;
    std::map<WeightKey, std::vector<std::wstring>> weightJobs;
    std::map<ShaderKey, std::vector<std::wstring>> shaderJobs;

    for (const char* preset : kPresets) {
        bool isUltra = (std::strcmp(preset, "ultraperf") == 0);
        std::wstring prefix = L"fsr4_model_412_lite_i8_" + ToWide(preset) + L"_";
        SlicePlace wp = isUltra ? kLiteWeightsUltra : kLiteWeightsDefault;
        weightJobs[{wp.offset, wp.size}].push_back(JoinPath(outDir, prefix + L"initializers.bin"));

        for (const char* tier : kTiers) {
            bool is2160 = (std::strcmp(tier, "2160") == 0);
            const auto& places = isUltra ? (is2160 ? kLiteShadersUltra2160 : kLiteShadersUltra1080)
                                         : (is2160 ? kLiteShadersDefault2160 : kLiteShadersDefault1080);
            std::wstring wtier = ToWide(tier);
            for (size_t idx = 0; idx < places.size(); ++idx) {
                ShaderKind kind = ShaderKind::Model;
                std::wstring name;
                if (idx == 0) {
                    kind = ShaderKind::Pre;
                    name = L"pre";
                } else if (idx == places.size() - 1) {
                    kind = ShaderKind::Post;
                    name = L"post";
                } else {
                    kind = ShaderKind::Model;
                    name = L"pass" + std::to_wstring(idx);
                }
                shaderJobs[{places[idx].offset, places[idx].size, kind}].push_back(
                    JoinPath(outDir, prefix + wtier + L"_" + name + L".spv"));
            }
        }
    }
    shaderJobs[{kLiteRcasPlace.offset, kLiteRcasPlace.size, ShaderKind::Rcas}].push_back(
        JoinPath(outDir, L"rcas_412.spv"));
    shaderJobs[{kLiteAutoExposurePlace.offset, kLiteAutoExposurePlace.size, ShaderKind::Exposure}].push_back(
        JoinPath(outDir, L"spd_auto_exposure_412.spv"));

    size_t totalJobs = weightJobs.size() + shaderJobs.size();
    size_t doneJobs = 0;
    int written = 0;

    EmitProgress(onProgress, 0.80f, L"Extracting FSR 4.1.2 Lite weights & shaders...");
    for (const auto& [key, paths] : weightJobs) {
        if (IsCancelled(cancelFlag)) {
            res.error = L"Cancelled.";
            return res;
        }
        if (static_cast<size_t>(key.first) + static_cast<size_t>(key.second) > dllBytes.size()) {
            res.error = L"Weight slice out of bounds.";
            return res;
        }
        std::vector<uint8_t> wbuf(dllBytes.begin() + key.first,
                                  dllBytes.begin() + key.first + key.second);
        if (!StoreSharedFiles(paths, wbuf, res.error)) return res;
        written += static_cast<int>(paths.size());
        ++doneJobs;
    }

    for (const auto& [key, paths] : shaderJobs) {
        if (IsCancelled(cancelFlag)) {
            res.error = L"Cancelled.";
            return res;
        }
        std::vector<uint8_t> spv;
        if (!TransformLiteShader(dllBytes.data(), dllBytes.size(),
                                 std::get<0>(key), std::get<1>(key), std::get<2>(key),
                                 spv, res.error)) {
            return res;
        }
        if (!StoreSharedFiles(paths, spv, res.error)) return res;
        written += static_cast<int>(paths.size());
        ++doneJobs;
        float frac = static_cast<float>(doneJobs) / static_cast<float>(totalJobs);
        EmitProgress(onProgress, 0.80f + frac * 0.19f,
                     L"Extracting & patching FSR 4.1.2 Lite shaders (" +
                         std::to_wstring(doneJobs) + L"/" + std::to_wstring(totalJobs) + L")...");
    }

    EmitProgress(onProgress, 1.0f, L"FSR 4.1.2 Lite installed (" + std::to_wstring(written) + L" files).");
    res.ok = true;
    res.filesWritten = written;
    return res;
}

InstallResult InstallFsr4V07(const std::wstring& outDir,
                             const ProgressFn& onProgress,
                             const std::atomic<bool>* cancelFlag) {
    InstallResult res;
    if (!EnsureDir(outDir)) {
        res.error = L"Cannot create output directory: " + outDir;
        return res;
    }

    std::vector<std::wstring> files = {
        L"LICENSE-FSR4-v07.txt",
        L"rcas.spv",
        L"spd_auto_exposure.spv",
    };
    for (const char* model : kPresets) {
        std::wstring wm = ToWide(model);
        files.push_back(L"fsr4_model_v07_i8_" + wm + L"_initializers.bin");
        files.push_back(L"fsr4_model_v07_i8_" + wm + L"_pre_weights.bin");
        files.push_back(L"fsr4_model_v07_i8_" + wm + L"_shader_manifest.json");
        for (const char* tier : kTiers) {
            std::wstring wt = ToWide(tier);
            files.push_back(L"fsr4_model_v07_i8_" + wm + L"_" + wt + L"_pre.spv");
            files.push_back(L"fsr4_model_v07_i8_" + wm + L"_" + wt + L"_post.spv");
            for (int pass = 1; pass <= 12; ++pass) {
                files.push_back(L"fsr4_model_v07_i8_" + wm + L"_" + wt + L"_pass" +
                                std::to_wstring(pass) + L".spv");
            }
        }
    }

    EmitProgress(onProgress, 0.02f, L"Downloading FSR 4 (v07) shader pack...");

    WinHttpHandle hSession(WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!hSession) {
        res.error = L"WinHttpOpen failed (error " + std::to_wstring(GetLastError()) + L")";
        return res;
    }
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    WinHttpSetTimeouts(hSession, 15000, 15000, 30000, 60000);

    std::atomic<size_t> nextIdx{0};
    std::atomic<size_t> doneCount{0};
    std::atomic<int> writtenCount{0};
    std::atomic<bool> failed{false};
    std::mutex errMtx;
    std::mutex progMtx;
    std::wstring firstErr;

    const size_t total = files.size();
    const unsigned int numThreads = 8u;
    std::vector<std::thread> workers;
    workers.reserve(numThreads);

    for (unsigned int t = 0; t < numThreads; ++t) {
        workers.emplace_back([&]() {
            WinHttpHandle hConnect(WinHttpConnect(hSession, kV07Host, INTERNET_DEFAULT_HTTPS_PORT, 0));
            if (!hConnect) {
                std::lock_guard<std::mutex> lk(errMtx);
                if (!failed.exchange(true)) {
                    firstErr = L"WinHttpConnect failed (error " + std::to_wstring(GetLastError()) + L")";
                }
                return;
            }

            std::vector<uint8_t> data;
            for (;;) {
                if (failed.load(std::memory_order_relaxed) || IsCancelled(cancelFlag)) {
                    return;
                }
                size_t idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= total) break;

                const std::wstring& fname = files[idx];
                std::wstring dest = JoinPath(outDir, fname);

                if (!FileExistsNonEmpty(dest)) {
                    std::wstring urlPath = std::wstring(kV07BasePath) + fname;
                    std::wstring err;
                    if (!HttpGetWithRetry(hConnect, urlPath.c_str(), data, nullptr, cancelFlag, err)) {
                        std::lock_guard<std::mutex> lk(errMtx);
                        if (!failed.exchange(true)) {
                            firstErr = err;
                        }
                        return;
                    }
                    if (fname.size() >= 11 &&
                        fname.compare(fname.size() - 11, 11, L"_pass11.spv") == 0) {
                        OptimizeV07Pass11(data);
                    }
                    if (!WriteFileAtomic(dest, data.data(), data.size(), err)) {
                        std::lock_guard<std::mutex> lk(errMtx);
                        if (!failed.exchange(true)) {
                            firstErr = err;
                        }
                        return;
                    }
                    writtenCount.fetch_add(1, std::memory_order_relaxed);
                }

                size_t d = doneCount.fetch_add(1, std::memory_order_relaxed) + 1;
                if (d == total || (d % 4) == 0) {
                    std::lock_guard<std::mutex> lk(progMtx);
                    float frac = static_cast<float>(d) / static_cast<float>(total);
                    EmitProgress(onProgress, 0.02f + frac * 0.97f,
                                 L"Downloading FSR 4 (v07) shaders (" +
                                     std::to_wstring(d) + L"/" + std::to_wstring(total) + L")...");
                }
            }
        });
    }

    for (auto& w : workers) w.join();

    if (IsCancelled(cancelFlag)) {
        res.error = L"Cancelled.";
        return res;
    }
    if (failed.load()) {
        res.error = firstErr.empty() ? L"FSR 4 (v07) download failed." : firstErr;
        return res;
    }

    int written = writtenCount.load();
    EmitProgress(onProgress, 1.0f,
                 L"FSR 4 (v07) installed (" + std::to_wstring(total) + L" files ready).");
    res.ok = true;
    res.filesWritten = written;
    return res;
}

} // namespace fsr4
