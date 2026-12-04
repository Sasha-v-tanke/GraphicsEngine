#include "source_fingerprint.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <span>

namespace NAssets::NDetail {
namespace {

// Round constants and initial state from FIPS 180-4, sections 4.2.2 and 5.3.3.
constexpr std::array<std::uint32_t, 64> ROUND_CONSTANTS{
        0x428A2F98, 0x71374491, 0xB5C0FBCF, 0xE9B5DBA5, 0x3956C25B, 0x59F111F1, 0x923F82A4, 0xAB1C5ED5,
        0xD807AA98, 0x12835B01, 0x243185BE, 0x550C7DC3, 0x72BE5D74, 0x80DEB1FE, 0x9BDC06A7, 0xC19BF174,
        0xE49B69C1, 0xEFBE4786, 0x0FC19DC6, 0x240CA1CC, 0x2DE92C6F, 0x4A7484AA, 0x5CB0A9DC, 0x76F988DA,
        0x983E5152, 0xA831C66D, 0xB00327C8, 0xBF597FC7, 0xC6E00BF3, 0xD5A79147, 0x06CA6351, 0x14292967,
        0x27B70A85, 0x2E1B2138, 0x4D2C6DFC, 0x53380D13, 0x650A7354, 0x766A0ABB, 0x81C2C92E, 0x92722C85,
        0xA2BFE8A1, 0xA81A664B, 0xC24B8B70, 0xC76C51A3, 0xD192E819, 0xD6990624, 0xF40E3585, 0x106AA070,
        0x19A4C116, 0x1E376C08, 0x2748774C, 0x34B0BCB5, 0x391C0CB3, 0x4ED8AA4A, 0x5B9CCA4F, 0x682E6FF3,
        0x748F82EE, 0x78A5636F, 0x84C87814, 0x8CC70208, 0x90BEFFFA, 0xA4506CEB, 0xBEF9A3F7, 0xC67178F2,
};

constexpr std::size_t BLOCK_BYTES = 64;
constexpr std::size_t LENGTH_OFFSET = 56;
constexpr std::size_t READ_BUFFER_BYTES = 64 * 1024;
static_assert(READ_BUFFER_BYTES % BLOCK_BYTES == 0);
using Block = std::span<const std::byte, BLOCK_BYTES>;

void Compress(SourceFingerprint& state, Block block) {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t index = 0; index < 16; ++index) {
        const std::size_t offset = index * 4;
        words[index] = (std::to_integer<std::uint32_t>(block[offset]) << 24) |
                       (std::to_integer<std::uint32_t>(block[offset + 1]) << 16) |
                       (std::to_integer<std::uint32_t>(block[offset + 2]) << 8) |
                       std::to_integer<std::uint32_t>(block[offset + 3]);
    }
    for (std::size_t index = 16; index < words.size(); ++index) {
        const std::uint32_t older = words[index - 15];
        const std::uint32_t newer = words[index - 2];
        const std::uint32_t sigma0 = std::rotr(older, 7) ^ std::rotr(older, 18) ^ (older >> 3);
        const std::uint32_t sigma1 = std::rotr(newer, 17) ^ std::rotr(newer, 19) ^ (newer >> 10);
        words[index] = words[index - 16] + sigma0 + words[index - 7] + sigma1;
    }

    auto [a, b, c, d, e, f, g, h] = state;
    for (std::size_t index = 0; index < words.size(); ++index) {
        const std::uint32_t sigma1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
        const std::uint32_t choose = (e & f) ^ (~e & g);
        const std::uint32_t first = h + sigma1 + choose + ROUND_CONSTANTS[index] + words[index];
        const std::uint32_t sigma0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
        const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t second = sigma0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + first;
        d = c;
        c = b;
        b = a;
        a = first + second;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

void CompressEnd(SourceFingerprint& state, std::span<const std::byte> remaining, std::uint64_t size) {
    std::array<std::byte, BLOCK_BYTES> tail{};
    std::ranges::copy(remaining, tail.begin());
    tail[remaining.size()] = std::byte{0x80};
    if (remaining.size() >= LENGTH_OFFSET) {
        Compress(state, tail);
        tail.fill(std::byte{});
    }
    const std::uint64_t bits = size * 8;
    for (std::size_t index = 0; index < BLOCK_BYTES - LENGTH_OFFSET; ++index) {
        tail[BLOCK_BYTES - index - 1] = static_cast<std::byte>((bits >> (index * 8)) & 0xFF);
    }
    Compress(state, tail);
}

} // namespace

std::expected<SourceFingerprint, std::string> FingerprintSource(const std::filesystem::path& path, std::uint64_t size) {
    if (size > MAX_FINGERPRINT_BYTES) {
        return std::unexpected("source exceeds SHA-256 length limit");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return std::unexpected("cannot open source for fingerprinting");
    }

    SourceFingerprint
            state{0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A, 0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19};
    std::array<char, READ_BUFFER_BYTES> buffer{};
    std::span<const std::byte> remaining;
    std::uint64_t unread = size;
    while (unread != 0) {
        const std::size_t count = static_cast<std::size_t>(std::min<std::uint64_t>(unread, buffer.size()));
        if (!input.read(buffer.data(), static_cast<std::streamsize>(count))) {
            return std::unexpected("source is unreadable or became shorter during fingerprinting");
        }
        remaining = std::as_bytes(std::span(buffer.data(), count));
        while (remaining.size() >= BLOCK_BYTES) {
            Compress(state, remaining.first<BLOCK_BYTES>());
            remaining = remaining.subspan(BLOCK_BYTES);
        }
        unread -= count;
    }
    if (input.peek() != std::char_traits<char>::eof() || !input.eof() || input.bad()) {
        return std::unexpected("source is unreadable or grew during fingerprinting");
    }
    // Full reads end on a block boundary; only the final read can leave a partial block.
    CompressEnd(state, remaining, size);
    return state;
}

} // namespace NAssets::NDetail
