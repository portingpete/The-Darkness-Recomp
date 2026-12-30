#include "xex_image.h"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace DarkRecomp::Native {
namespace {
constexpr std::array<uint8_t, 16> retailKey = {
    0x20, 0xb1, 0x85, 0xa5, 0x9d, 0x28, 0xfd, 0xc3,
    0x40, 0x58, 0x3f, 0xbb, 0x08, 0x96, 0xbf, 0x91};
constexpr size_t maxImage = 64 * 1024 * 1024;
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
uint32_t be32(std::span<const uint8_t> b, size_t p) {
    require(p <= b.size() && b.size() - p >= 4, "Truncated XEX field");
    return uint32_t(b[p]) << 24 | uint32_t(b[p+1]) << 16 | uint32_t(b[p+2]) << 8 | b[p+3];
}
// XEX2 execution info is descriptive only. On a rejected input, read just
// the bounded optional header. Never infer compatibility from these IDs.
std::string executionDescription(std::span<const uint8_t> bytes) {
    if (bytes.size() < 24 || be32(bytes, 0) != 0x58455832) return {};
    const size_t size = be32(bytes, 8), count = be32(bytes, 20);
    if (size < 24 || size > bytes.size() || size > 0x100000 || count > (size - 24) / 8) return {};
    const size_t end = 24 + count * 8;
    size_t info = 0;
    for (size_t p = 24; p < end; p += 8) {
        if (be32(bytes, p) != 0x40006) continue;
        if (info) return {};
        info = be32(bytes, p + 4);
        if (info < end || info > size - 24) return {};
    }
    if (!info) return {};
    char line[128]{};
    std::snprintf(line, sizeof(line),
        "XEX header: title ID %08X, media ID %08X, version %08X, base version %08X\n",
        unsigned(be32(bytes, info + 12)), unsigned(be32(bytes, info)),
        unsigned(be32(bytes, info + 4)), unsigned(be32(bytes, info + 8)));
    return line;
}
std::string digest(std::span<const uint8_t> bytes) {
    BCRYPT_ALG_HANDLE provider = nullptr;
    require(BCryptOpenAlgorithmProvider(&provider, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0,
            "SHA256 provider unavailable");
    std::array<uint8_t, 32> hash{};
    const auto status = BCryptHash(provider, nullptr, 0, const_cast<PUCHAR>(bytes.data()),
                                  ULONG(bytes.size()), hash.data(), ULONG(hash.size()));
    BCryptCloseAlgorithmProvider(provider, 0);
    require(status >= 0, "Cannot verify game image hash");
    constexpr char hex[] = "0123456789abcdef";
    std::string result(64, '0');
    for (size_t i = 0; i < hash.size(); ++i) {
        result[i * 2] = hex[hash[i] >> 4];
        result[i * 2 + 1] = hex[hash[i] & 15];
    }
    return result;
}
void decrypt(std::vector<uint8_t>& bytes, std::span<const uint8_t, 16> key) {
    require(!bytes.empty() && bytes.size() % 16 == 0, "Invalid encrypted XEX length");
    struct Handles {
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_KEY_HANDLE key = nullptr;
        ~Handles() {
            if (key) BCryptDestroyKey(key);
            if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
        }
    } handles;
    require(BCryptOpenAlgorithmProvider(&handles.algorithm, BCRYPT_AES_ALGORITHM, nullptr, 0) >= 0,
            "AES provider unavailable");
    require(BCryptSetProperty(handles.algorithm, BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
            sizeof(BCRYPT_CHAIN_MODE_CBC), 0) >= 0, "Cannot configure XEX AES");
    require(BCryptGenerateSymmetricKey(handles.algorithm, &handles.key, nullptr, 0,
            const_cast<PUCHAR>(key.data()), ULONG(key.size()), 0) >= 0, "Cannot initialize XEX AES");
    std::array<uint8_t, 16> iv{};
    ULONG written = 0;
    require(BCryptDecrypt(handles.key, bytes.data(), ULONG(bytes.size()), nullptr,
            iv.data(), ULONG(iv.size()), bytes.data(), ULONG(bytes.size()), &written, 0) >= 0 &&
            written == bytes.size(), "Cannot decrypt XEX image");
}
}

XexImage decodeXex(std::span<const uint8_t> bytes) {
    require(bytes.size() >= 24 && bytes.size() <= maxImage && be32(bytes, 0) == 0x58455832,
            "Invalid XEX2 file");
    const size_t headerSize = be32(bytes, 8), security = be32(bytes, 16);
    require(headerSize >= 24 && headerSize <= bytes.size() && headerSize <= 0x100000,
            "Invalid XEX header size");
    auto header = bytes.first(headerSize);
    require(security >= 24 && security <= headerSize && headerSize - security >= 0x180,
            "Invalid XEX security header");
    const size_t imageSize = be32(header, security + 4);
    require(imageSize > 0 && imageSize <= maxImage && be32(header, security + 0x110) == 0x82000000,
            "Unsupported XEX image layout");
    const size_t count = be32(header, 20);
    require(count <= (headerSize - 24) / 8, "Invalid XEX optional header count");
    size_t format = 0;
    for (size_t i = 0; i < count; ++i) {
        if (be32(header, 24 + i * 8) == 0x3ff) {
            require(!format, "Duplicate XEX format header");
            format = be32(header, 28 + i * 8);
        }
    }
    require(format >= 24 && format <= headerSize && headerSize - format >= 8,
            "Missing XEX format header");
    const size_t formatSize = be32(header, format);
    require(formatSize >= 8 && formatSize <= headerSize - format, "Invalid XEX format size");
    const uint32_t types = be32(header, format + 4);
    const uint32_t encryption = types >> 16, compression = types & 0xffff;
    require(encryption <= 1 && compression <= 1, "Unsupported XEX encryption/compression for this port");
    std::vector<uint8_t> payload(bytes.begin() + headerSize, bytes.end());
    if (encryption) {
        std::vector<uint8_t> session(header.begin() + security + 0x150, header.begin() + security + 0x160);
        decrypt(session, retailKey);
        decrypt(payload, std::span<const uint8_t, 16>(session.data(), 16));
        SecureZeroMemory(session.data(), session.size());
    }
    XexImage result{{header.begin(), header.end()}, std::vector<uint8_t>(imageSize)};
    if (!compression) {
        require(payload.size() >= imageSize, "Truncated XEX image");
        std::copy_n(payload.begin(), imageSize, result.image.begin());
    } else {
        require(formatSize >= 16 && (formatSize - 8) % 8 == 0, "Invalid XEX block table");
        size_t input = 0, output = 0;
        for (size_t block = format + 8; block < format + formatSize; block += 8) {
            const size_t data = be32(header, block), zeros = be32(header, block + 4);
            require(data <= payload.size() - input && data <= imageSize - output &&
                    zeros <= imageSize - output - data, "Invalid XEX block range");
            std::copy_n(payload.begin() + input, data, result.image.begin() + output);
            input += data;
            output += data + zeros;
        }
        // The security image size includes a final zero-filled region that
        // need not have a block-table entry (0x8000 bytes in this revision).
        require(payload.size() - input < 16, "Unexpected trailing XEX payload");
    }
    require(result.image.size() >= 2 && result.image[0] == 'M' && result.image[1] == 'Z',
            "Decoded XEX image is invalid");
    return result;
}
XexImage decodeVerifiedXex(std::span<const uint8_t> bytes, std::span<const GameRevision> revisions) {
    require(bytes.size() >= 24 && bytes.size() <= maxImage, "Invalid default.xex size");
    const auto fileHash = digest(bytes);
    const auto revision = std::find_if(revisions.begin(), revisions.end(), [&](const GameRevision& item) {
        return fileHash == item.xexSha256;
    });
    if (revision == revisions.end()) {
        std::string message = "default.xex differs from the supported AOT revision\n"
            "Received SHA256: " + fileHash + " (" + std::to_string(bytes.size()) + " bytes)\n" +
            executionDescription(bytes) +
            "Supported default.xex revisions:\n";
        for (const auto& supported : revisions)
            message += std::string("  ") + supported.name + ": " + supported.xexSha256 + "\n";
        message += "A different revision does not by itself mean the dump is corrupt. "
            "Include this diagnostic and your disc or download edition in the report. Keep game files private.";
        throw UnsupportedGameRevision(message);
    }
    auto decoded = decodeXex(bytes);
    require(digest(decoded.image) == revision->imageSha256,
            "Game image differs from the verified AOT revision");
    decoded.revisionName = revision->name;
    return decoded;
}
}
