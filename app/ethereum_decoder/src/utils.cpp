#include "../include/utils.h"
#include <algorithm>
#include <sstream>
#include <iomanip>
#include <cctype>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace ethereum_decoder {

namespace {
inline int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
}  // namespace


std::vector<uint8_t> Utils::hexToBytes(const std::string& hex) {
    size_t start = (hex.size() >= 2 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) ? 2 : 0;
    size_t len = hex.size() - start;
    std::vector<uint8_t> bytes;
    bytes.reserve((len + 1) / 2);

    size_t i = start;
    if (len % 2 != 0) {  // odd length: implicit leading 0
        int v = nibble(hex[i++]);
        if (v < 0) throw std::invalid_argument("hexToBytes: invalid hex character");
        bytes.push_back(static_cast<uint8_t>(v));
    }
    for (; i + 1 < hex.size(); i += 2) {
        int hi = nibble(hex[i]), lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) throw std::invalid_argument("hexToBytes: invalid hex character");
        bytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return bytes;
}

std::string Utils::bytesToHex(const std::vector<uint8_t>& bytes) {
    std::stringstream ss;
    ss << std::hex << std::setfill('0');
    
    for (uint8_t byte : bytes) {
        ss << std::setw(2) << static_cast<int>(byte);
    }
    
    return ss.str();
}

std::string Utils::removeHexPrefix(const std::string& hex) {
    if (hex.size() >= 2 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) {
        return hex.substr(2);
    }
    return hex;
}

std::string Utils::addHexPrefix(const std::string& hex) {
    if (hex.size() >= 2 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) {
        return hex;
    }
    return "0x" + hex;
}

std::string Utils::padLeft(const std::string& hex, size_t length) {
    std::string cleanHex = removeHexPrefix(hex);
    size_t targetLength = length * 2;  // length is in bytes, hex is 2 chars per byte
    
    if (cleanHex.length() >= targetLength) {
        return cleanHex;
    }
    
    return std::string(targetLength - cleanHex.length(), '0') + cleanHex;
}

std::string Utils::padRight(const std::string& hex, size_t length) {
    std::string cleanHex = removeHexPrefix(hex);
    size_t targetLength = length * 2;
    
    if (cleanHex.length() >= targetLength) {
        return cleanHex;
    }
    
    return cleanHex + std::string(targetLength - cleanHex.length(), '0');
}


std::string Utils::hexToDecimal(const std::string& hex) {
    // Big-endian hex of any length -> base-2^32 limbs (little-endian), then repeated division by 10^9.
    size_t start = (hex.size() >= 2 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) ? 2 : 0;
    while (start < hex.size() && hex[start] == '0') ++start;
    if (start == hex.size()) return "0";

    std::vector<uint32_t> limbs((hex.size() - start + 7) / 8, 0);
    size_t bit = 0;
    for (size_t i = hex.size(); i-- > start;) {
        int v = nibble(hex[i]);
        if (v < 0) v = 0;  // same leniency as before: non-hex characters count as 0
        limbs[bit / 32] |= static_cast<uint32_t>(v) << (bit % 32);
        bit += 4;
    }
    while (limbs.size() > 1 && limbs.back() == 0) limbs.pop_back();

    std::vector<uint32_t> chunks;  // base 10^9, least significant first
    while (!(limbs.size() == 1 && limbs[0] == 0)) {
        uint64_t rem = 0;
        for (size_t k = limbs.size(); k-- > 0;) {
            uint64_t cur = (rem << 32) | limbs[k];
            limbs[k] = static_cast<uint32_t>(cur / 1000000000u);
            rem = cur % 1000000000u;
        }
        chunks.push_back(static_cast<uint32_t>(rem));
        while (limbs.size() > 1 && limbs.back() == 0) limbs.pop_back();
    }

    std::string out = std::to_string(chunks.back());
    char buf[16];
    for (size_t k = chunks.size() - 1; k-- > 0;) {
        std::snprintf(buf, sizeof buf, "%09u", chunks[k]);
        out += buf;
    }
    return out;
}

bool Utils::isValidHex(const std::string& hex) {
    std::string cleanHex = removeHexPrefix(hex);
    
    if (cleanHex.empty()) {
        return false;
    }
    
    return std::all_of(cleanHex.begin(), cleanHex.end(), [](char c) {
        return (c >= '0' && c <= '9') ||
               (c >= 'a' && c <= 'f') ||
               (c >= 'A' && c <= 'F');
    });
}

} // namespace ethereum_decoder