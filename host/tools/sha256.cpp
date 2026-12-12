// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

#include "sha256.hpp"

#include <algorithm>
#include <bit>
#include <fstream>
#include <string_view>

namespace campaign_tools
{

namespace
{

constexpr std::array<std::uint32_t, 64> round_constants{0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU,
                                                        0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU,
                                                        0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U,
                                                        0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
                                                        0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
                                                        0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

constexpr std::array<std::uint32_t, 8> initial_state{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};

constexpr std::size_t schedule_words = 64U;
constexpr std::size_t length_bytes = 8U; // the bit length closes the final block
constexpr std::uint8_t padding_marker = 0x80U;
constexpr unsigned bits_per_byte = 8U;
constexpr std::size_t file_read_bytes = std::size_t{1} << 16U; // a file is digested in pieces this size

[[nodiscard]] std::uint32_t word_at(std::span<const std::uint8_t, Sha256::block_bytes> block, std::size_t index) noexcept
{
    const auto first = block.subspan(4U * index, 4U);
    return (static_cast<std::uint32_t>(first[0]) << 24U) | (static_cast<std::uint32_t>(first[1]) << 16U) | (static_cast<std::uint32_t>(first[2]) << 8U) | static_cast<std::uint32_t>(first[3]);
}

} // namespace

void Sha256::reset() noexcept
{
    mState = initial_state;
    mBuffer.fill(0U);
    mBuffered = 0U;
    mLength = 0U;
}

void Sha256::compress(std::span<const std::uint8_t, block_bytes> block) noexcept
{
    std::array<std::uint32_t, schedule_words> w{};
    for (std::size_t i = 0U; i < 16U; ++i)
    {
        w[i] = word_at(block, i);
    }
    for (std::size_t i = 16U; i < schedule_words; ++i)
    {
        const auto s0 = std::rotr(w[i - 15U], 7) ^ std::rotr(w[i - 15U], 18) ^ (w[i - 15U] >> 3U);
        const auto s1 = std::rotr(w[i - 2U], 17) ^ std::rotr(w[i - 2U], 19) ^ (w[i - 2U] >> 10U);
        w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = mState;
    for (std::size_t i = 0U; i < schedule_words; ++i)
    {
        const auto big_s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
        const auto choose = (e & f) ^ (~e & g);
        const auto temp1 = h + big_s1 + choose + round_constants[i] + w[i];
        const auto big_s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
        const auto majority = (a & b) ^ (a & c) ^ (b & c);
        const auto temp2 = big_s0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }
    mState[0] += a;
    mState[1] += b;
    mState[2] += c;
    mState[3] += d;
    mState[4] += e;
    mState[5] += f;
    mState[6] += g;
    mState[7] += h;
}

void Sha256::update(std::span<const std::uint8_t> bytes) noexcept
{
    mLength += bytes.size();
    while (!bytes.empty())
    {
        const auto take = std::min(bytes.size(), block_bytes - mBuffered);
        std::ranges::copy(bytes.first(take), std::span{mBuffer}.subspan(mBuffered).begin());
        mBuffered += take;
        bytes = bytes.subspan(take);
        if (mBuffered == block_bytes)
        {
            compress(mBuffer);
            mBuffered = 0U;
        }
    }
}

void Sha256::update(std::span<const std::byte> bytes) noexcept
{
    mLength += bytes.size();
    while (!bytes.empty())
    {
        const auto take = std::min(bytes.size(), block_bytes - mBuffered);
        std::ranges::transform(bytes.first(take), std::span{mBuffer}.subspan(mBuffered).begin(), [](std::byte value) { return std::to_integer<std::uint8_t>(value); });
        mBuffered += take;
        bytes = bytes.subspan(take);
        if (mBuffered == block_bytes)
        {
            compress(mBuffer);
            mBuffered = 0U;
        }
    }
}

std::string Sha256::finish_hex()
{
    // The tail: the buffered bytes, one 0x80, zeros, and the bit length in eight bytes, in
    // one or two blocks.
    const auto bit_length = mLength * bits_per_byte;
    std::array<std::uint8_t, 2U * block_bytes> tail{};
    std::ranges::copy(std::span{mBuffer}.first(mBuffered), tail.begin());
    tail[mBuffered] = padding_marker;
    const std::size_t tail_blocks = mBuffered + 1U + length_bytes <= block_bytes ? 1U : 2U;
    for (std::size_t i = 0U; i < length_bytes; ++i)
    {
        tail[tail_blocks * block_bytes - 1U - i] = static_cast<std::uint8_t>(bit_length >> (bits_per_byte * i));
    }
    for (std::size_t block = 0U; block < tail_blocks; ++block)
    {
        compress(std::span{tail}.subspan(block * block_bytes).first<block_bytes>());
    }
    constexpr std::string_view digits = "0123456789abcdef";
    std::string hex;
    hex.reserve(2U * digest_bytes);
    for (const auto word : mState)
    {
        for (int shift = 28; shift >= 0; shift -= 4)
        {
            hex.push_back(digits[(word >> static_cast<unsigned>(shift)) & 0xFU]);
        }
    }
    reset();
    return hex;
}

std::string sha256_hex(std::span<const std::byte> bytes)
{
    Sha256 digest;
    digest.update(bytes);
    return digest.finish_hex();
}

std::string sha256_hex(std::span<const std::uint8_t> bytes)
{
    Sha256 digest;
    digest.update(bytes);
    return digest.finish_hex();
}

std::optional<std::string> sha256_hex_of_file(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        return std::nullopt;
    }
    Sha256 digest;
    std::array<char, file_read_bytes> buffer{};
    while (file.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || file.gcount() > 0)
    {
        digest.update(std::as_bytes(std::span{buffer}.first(static_cast<std::size_t>(file.gcount()))));
    }
    return digest.finish_hex();
}

} // namespace campaign_tools
